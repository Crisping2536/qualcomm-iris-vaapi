// SPDX-License-Identifier: MIT
//
// AV1 translator with an internal eight-slot DPB and adaptive 1-frame defer.
// VA-API does not carry refresh_frame_flags. When at least one internal DPB
// slot is free (or the frame resets all eight slots), the driver assigns the
// refresh slot itself and emits the picture immediately.
//
// When all eight slots are still referenced by the current picture (and film
// grain is not active), emitting immediately with refresh=0 would force the
// next picture to replay it as a hidden NOSHOW install frame (doubling VPU
// decode work across steady-state 8-slot streams). Instead, this translator
// holds that one picture in `held_`:
//
//   - Fast path (pipelined client submits successor t+1 first): translate(t+1)
//     reads params_{t+1}.ref_frame_map to determine whether `held_` is
//     referenced and which slot k was evicted, emits `held_` once with exact
//     refresh = (1 << k) (or 0) in a single-completion AU (0 replays), and
//     either holds t+1 (if t+1 also has all 8 slots live) or queues t+1 via
//     take_followup() so vaEndPicture submits both in order.
//   - Zero-wait on-demand flush fallback (synchronous client syncs/exports/
//     reads/queries/reuses/destroys the held surface before t+1 arrives):
//     flush() emits `held_` immediately with refresh=0 and transfers it to
//     `pending_`, so when t+1 later arrives it seamlessly falls back to the
//     2-completion hidden NOSHOW install replay path without waiting.

#include "av1_dpb.h"

#include "../util/error.h"
#include "av1_obu.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

namespace iris::codec {

namespace {

constexpr unsigned kSlots = 8;

struct Slot {
    VASurfaceID surface = VA_INVALID_SURFACE;
};

struct Pending {
    VADecPictureParameterBufferAV1 params {};
    std::vector<uint8_t> tile_data;
    std::vector<AV1TileEntry> tiles;
    uint32_t surface_id = 0;
    bool valid = false;
};

class AV1Dpb final : public Translator {
public:
    AV1Dpb(VAProfile profile, bool hardware_grain, bool force_shown)
        : hardware_grain_(hardware_grain)
        , force_shown_(force_shown)
    {
        require(profile == VAProfileAV1Profile0, "AV1 profile not supported", VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    }
    uint32_t v4l2_pixelformat() const override { return v4l2_fourcc('A', 'V', '0', '1'); }

    void translate(const Picture& picture, AccessUnit& out) override
    {
        require(picture.parameters, "AV1 picture without parameters", VA_STATUS_ERROR_INVALID_PARAMETER);
        const auto& params = *static_cast<const VADecPictureParameterBufferAV1*>(picture.parameters);

        std::vector<uint8_t> tile_data;
        std::vector<AV1TileEntry> tiles;
        collect_tiles(picture, tile_data, tiles);

        followup_.reset();

        const bool starts_sequence = !seen_sequence_
            || params.pic_info_fields.bits.frame_type == 0; // KEY_FRAME

        // Fast path: a previous full-8-slot frame is held. Resolve its exact
        // refresh slot from this successor's ref_frame_map (or refresh=0 on a
        // sequence restart), commit on tentative state copies so an invalid
        // successor leaves held_ and DPB untouched, and either defer `picture`
        // or queue `picture` in followup_ for immediate back-to-back submit.
        if (held_.valid) {
            AV1SequenceState next_seq = sequence_;
            AV1ReferenceState next_refs = references_;
            Slot next_slots[kSlots];
            std::copy(std::begin(slots_), std::end(slots_), std::begin(next_slots));
            bool next_emit_seq = emit_sequence_header_;

            uint8_t held_refresh = 0;
            if (!starts_sequence && referenced(params, held_.surface_id)) {
                const int install_slot = free_slot_in(next_slots, params);
                require(install_slot >= 0, "AV1 reference map exceeds eight frames",
                    VA_STATUS_ERROR_INVALID_PARAMETER);
                held_refresh = static_cast<uint8_t>(1u << install_slot);
            }

            AccessUnit held_au;
            held_au.deferred = false;
            held_au.sequence_start = false;
            held_au.hidden = !force_shown_ && held_.params.pic_info_fields.bits.show_frame == 0;
            held_au.released_surface = held_.surface_id;
            held_au.completions = 1;

            VADecPictureParameterBufferAV1 held_remapped = held_.params;
            promote_shown(held_remapped);
            remap_references_in(next_slots, held_remapped);

            const char* reject = nullptr;
            const bool held_built = av1_build_temporal_unit(held_au.bytes, held_remapped, next_seq, next_refs,
                next_emit_seq, held_refresh, held_.tile_data.data(), held_.tiles, &reject);
            require(held_built, reject ? reject : "AV1 held temporal unit rejected",
                VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
            next_emit_seq = false;

            remember_in(next_slots, next_refs, held_.surface_id, held_refresh, held_.params);
            av1_update_reference_gm(next_refs, held_remapped, held_refresh);

            if (starts_sequence) {
                next_seq = av1_sequence_state(params);
                next_seq.hardware_grain = hardware_grain_;
                next_refs = {};
                for (Slot& slot : next_slots)
                    slot.surface = VA_INVALID_SURFACE;
                next_emit_seq = true;
            }

            VADecPictureParameterBufferAV1 cur_remapped = params;
            promote_shown(cur_remapped);
            remap_references_in(next_slots, cur_remapped);
            const bool effective_resets = av1_refreshes_all_slots(cur_remapped);
            const int cur_slot = free_slot_in(next_slots, params);
            const bool defer_cur = !starts_sequence && !effective_resets && cur_slot < 0
                && !has_active_grain(params);

            if (defer_cur) {
                sequence_ = next_seq;
                references_ = next_refs;
                std::copy(std::begin(next_slots), std::end(next_slots), std::begin(slots_));
                emit_sequence_header_ = next_emit_seq;
                seen_sequence_ = true;
                pending_ = {};
                held_ = Pending { params, std::move(tile_data), std::move(tiles), picture.surface_id, true };
                out = std::move(held_au);
                return;
            }

            const uint8_t cur_refresh = effective_resets ? 0xff
                : cur_slot >= 0 ? static_cast<uint8_t>(1u << cur_slot) : 0;

            AccessUnit cur_au;
            cur_au.deferred = false;
            cur_au.sequence_start = starts_sequence;
            cur_au.hidden = !force_shown_ && params.pic_info_fields.bits.show_frame == 0;
            cur_au.released_surface = VA_INVALID_ID;
            cur_au.completions = 1;

            reject = nullptr;
            const bool cur_built = av1_build_temporal_unit(cur_au.bytes, cur_remapped, next_seq, next_refs,
                next_emit_seq, cur_refresh, tile_data.data(), tiles, &reject);
            require(cur_built, reject ? reject : "AV1 temporal unit rejected",
                VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
            next_emit_seq = false;

            remember_in(next_slots, next_refs, picture.surface_id, cur_refresh, params);
            av1_update_reference_gm(next_refs, cur_remapped, cur_refresh);

            sequence_ = next_seq;
            references_ = next_refs;
            std::copy(std::begin(next_slots), std::end(next_slots), std::begin(slots_));
            emit_sequence_header_ = next_emit_seq;
            seen_sequence_ = true;
            held_ = {};
            pending_ = cur_refresh ? Pending {}
                : Pending { params, std::move(tile_data), std::move(tiles), picture.surface_id, true };
            followup_ = std::move(cur_au);
            out = std::move(held_au);
            return;
        }

        if (starts_sequence) {
            sequence_ = av1_sequence_state(params);
            sequence_.hardware_grain = hardware_grain_;
            references_ = {};
            for (Slot& slot : slots_)
                slot.surface = VA_INVALID_SURFACE;
            pending_ = {};
            seen_sequence_ = true;
            emit_sequence_header_ = true;
        }

        const bool resets = av1_refreshes_all_slots(params);
        out.bytes.clear();
        out.deferred = false;
        out.sequence_start = starts_sequence;
        // Without force_shown_, a client show_frame=0 picture is marked hidden.
        // For two-completion install units, session_publish.cc consumes the
        // first half as invisible via (completions - invisible) > 1 (requiring
        // timestamp-preserving error completions 0004/0009). With force_shown_,
        // the client target is promoted to show_frame=1 and marked non-hidden
        // while any internal install replay frame stays hidden.
        out.hidden = !force_shown_ && params.pic_info_fields.bits.show_frame == 0;
        out.released_surface = VA_INVALID_ID;
        out.completions = 1;

        const char* reject = nullptr;
        // A pending picture refreshed no slot (from an on-demand flush or a
        // film-grain frame with all eight slots live). If this picture still
        // names it and has dropped one reference, install it as a hidden NOSHOW
        // frame first. The install must be registered in the DPB before the
        // shown frame's ref_frame_idx[] is resolved, otherwise a reference to
        // the pending surface has no slot to point at.
        const bool need_install = pending_.valid && !resets && pending_referenced(params);
        if (need_install) {
            const int install_slot = free_slot_in(slots_, params);
            require(install_slot >= 0, "AV1 reference map exceeds eight frames",
                VA_STATUS_ERROR_INVALID_PARAMETER);

            VADecPictureParameterBufferAV1 hidden = pending_.params;
            hidden.pic_info_fields.bits.show_frame = 0;
            hidden.pic_info_fields.bits.showable_frame = 0;
            // A hidden key frame must not take the implicit all-slot refresh
            // of a shown key frame, so it is written as INTRA_ONLY; an
            // INTER_FRAME pending picture keeps its own type and its own
            // references.
            if (hidden.pic_info_fields.bits.frame_type == 0) // KEY_FRAME
                hidden.pic_info_fields.bits.frame_type = 2; // INTRA_ONLY_FRAME
            remap_references_in(slots_, hidden);

            const uint8_t hidden_refresh = static_cast<uint8_t>(1u << install_slot);
            // The hidden frame is decoded against the DPB as it stood before
            // the install; the shown frame against the DPB after it.
            const AV1ReferenceState hidden_references = references_;
            remember_in(slots_, references_, pending_.surface_id, hidden_refresh, pending_.params);
            av1_update_reference_gm(references_, hidden, hidden_refresh);

            VADecPictureParameterBufferAV1 shown = params;
            promote_shown(shown);
            remap_references_in(slots_, shown);
            const int shown_slot = free_slot_in(slots_, params);
            const uint8_t shown_refresh = resets ? 0xff
                : shown_slot >= 0 ? static_cast<uint8_t>(1u << shown_slot) : 0;

            const bool built = av1_build_install_temporal_unit(out.bytes,
                hidden, sequence_, hidden_references, hidden_refresh,
                pending_.tile_data.data(), pending_.tiles,
                shown, sequence_, references_, shown_refresh,
                tile_data.data(), tiles,
                emit_sequence_header_, &reject);
            require(built, reject ? reject : "AV1 install temporal unit rejected",
                VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
            out.completions = 2;
            remember_in(slots_, references_, picture.surface_id, shown_refresh, params);
            av1_update_reference_gm(references_, shown, shown_refresh);
            pending_ = shown_refresh ? Pending {}
                : Pending { params, std::move(tile_data), std::move(tiles), picture.surface_id, true };
        } else {
            VADecPictureParameterBufferAV1 remapped = params;
            promote_shown(remapped);
            remap_references_in(slots_, remapped);
            // Re-evaluate after promote_shown(): a promoted hidden KEY_FRAME
            // remains KEY_FRAME (AV1 7.5) and therefore refreshes all slots
            // implicitly.
            const bool effective_resets = av1_refreshes_all_slots(remapped);
            const int slot = free_slot_in(slots_, params);
            if (!starts_sequence && !effective_resets && slot < 0 && !has_active_grain(params)) {
                out.deferred = true;
                pending_ = {};
                held_ = Pending { params, std::move(tile_data), std::move(tiles), picture.surface_id, true };
                return;
            }
            const uint8_t refresh = effective_resets ? 0xff
                : slot >= 0 ? static_cast<uint8_t>(1u << slot) : 0;
            const bool built = av1_build_temporal_unit(out.bytes, remapped, sequence_, references_,
                emit_sequence_header_, refresh, tile_data.data(), tiles, &reject);
            require(built, reject ? reject : "AV1 temporal unit rejected",
                VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
            remember_in(slots_, references_, picture.surface_id, refresh, params);
            av1_update_reference_gm(references_, remapped, refresh);
            pending_ = refresh ? Pending {}
                : Pending { params, std::move(tile_data), std::move(tiles), picture.surface_id, true };
        }
        emit_sequence_header_ = false;
    }

    bool take_followup(AccessUnit& out) override
    {
        if (!followup_)
            return false;
        out = std::move(*followup_);
        followup_.reset();
        return true;
    }

    bool flush(AccessUnit& out) override
    {
        followup_.reset();
        if (!held_.valid)
            return false;

        VADecPictureParameterBufferAV1 remapped = held_.params;
        promote_shown(remapped);
        remap_references_in(slots_, remapped);

        out.bytes.clear();
        out.deferred = false;
        out.sequence_start = false;
        out.hidden = !force_shown_ && held_.params.pic_info_fields.bits.show_frame == 0;
        out.released_surface = held_.surface_id;
        out.completions = 1;

        const char* reject = nullptr;
        const bool built = av1_build_temporal_unit(out.bytes, remapped, sequence_, references_,
            emit_sequence_header_, /*refresh=*/0, held_.tile_data.data(), held_.tiles, &reject);
        require(built, reject ? reject : "AV1 held temporal unit rejected",
            VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);

        emit_sequence_header_ = false;
        // Transfer to pending_ (refresh=0) so a later successor referencing
        // this surface falls back cleanly to the 2-completion install path.
        pending_ = std::move(held_);
        held_ = {};
        return true;
    }

    uint32_t held_surface() const override { return held_.valid ? held_.surface_id : VA_INVALID_ID; }

private:
    static bool has_active_grain(const VADecPictureParameterBufferAV1& params)
    {
        return (params.pic_info_fields.bits.show_frame != 0
                   || params.pic_info_fields.bits.showable_frame != 0)
            && params.film_grain_info.film_grain_info_fields.bits.apply_grain != 0;
    }

    static void collect_tiles(const Picture& picture, std::vector<uint8_t>& data,
        std::vector<AV1TileEntry>& tiles)
    {
        // VASliceDataBufferType may arrive as one contiguous buffer while
        // VASliceParameterBufferType carries one entry per tile. The OBU
        // writer checks tiles.size() against tile_cols * tile_rows, so the
        // slice parameters, not the data buffers, define tile boundaries.
        for (const auto& [raw, size] : picture.slice_data)
            data.insert(data.end(), raw, raw + size);
        for (const void* raw : picture.slice_parameters) {
            const auto* slice = static_cast<const VASliceParameterBufferAV1*>(raw);
            tiles.push_back({ slice->slice_data_offset, slice->slice_data_size });
        }
        if (tiles.empty())
            tiles.push_back({ 0, static_cast<uint32_t>(data.size()) });
        const char* reject = nullptr;
        // Sequence the check before reading the reason: as arguments of one
        // call their order is unspecified, and a compiler that reads
        // `reject` first hands require a null message.
        const bool fit = av1_tiles_fit(data.size(), tiles, &reject);
        require(fit, reject ? reject : "AV1 tile payload does not fit the slice data",
            VA_STATUS_ERROR_INVALID_BUFFER);
    }

    void promote_shown(VADecPictureParameterBufferAV1& frame) const
    {
        if (!force_shown_ || frame.pic_info_fields.bits.show_frame != 0)
            return;
        const bool was_showable = frame.pic_info_fields.bits.showable_frame != 0;
        frame.pic_info_fields.bits.show_frame = 1;
        frame.pic_info_fields.bits.showable_frame = 0;
        // Per AV1 5.9.30, film grain params are absent when both show_frame
        // and showable_frame are 0, so a client may leave stale apply_grain=1.
        if (!was_showable)
            frame.film_grain_info.film_grain_info_fields.bits.apply_grain = 0;
    }

    bool pending_referenced(const VADecPictureParameterBufferAV1& params) const
    {
        return std::find(std::begin(params.ref_frame_map), std::end(params.ref_frame_map),
            pending_.surface_id) != std::end(params.ref_frame_map);
    }

    static bool referenced(const VADecPictureParameterBufferAV1& params, VASurfaceID surface)
    {
        return surface != VA_INVALID_SURFACE
            && std::find(std::begin(params.ref_frame_map), std::end(params.ref_frame_map), surface)
                != std::end(params.ref_frame_map);
    }

    static int free_slot_in(const Slot (&slots)[kSlots], const VADecPictureParameterBufferAV1& params)
    {
        for (unsigned s = 0; s < kSlots; ++s)
            if (!referenced(params, slots[s].surface))
                return static_cast<int>(s);
        return -1;
    }

    // libva's ref_frame_idx[] names entries in ref_frame_map[8]. The AV1 bit
    // stream instead codes the eight DPB slot numbers directly (3 bits each),
    // and av1_obu.cc uses the same numbers to index AV1ReferenceState. Resolve
    // each VA surface to the internal slot that currently holds it.
    static void remap_references_in(const Slot (&slots)[kSlots], VADecPictureParameterBufferAV1& remapped)
    {
        const bool intra = remapped.pic_info_fields.bits.frame_type == 0
            || remapped.pic_info_fields.bits.frame_type == 2;
        if (intra)
            return;
        for (unsigned i = 0; i < 7; ++i) {
            // The index is a client uint8_t; ref_frame_map holds eight.
            require(remapped.ref_frame_idx[i] < kSlots, "AV1 ref_frame_idx outside the eight reference slots",
                VA_STATUS_ERROR_INVALID_PARAMETER);
            const VASurfaceID id = remapped.ref_frame_map[remapped.ref_frame_idx[i]];
            require(id != VA_INVALID_SURFACE, "AV1 reference slot is empty",
                VA_STATUS_ERROR_INVALID_PARAMETER);
            int slot = -1;
            for (unsigned s = 0; s < kSlots; ++s)
                if (slots[s].surface == id) {
                    slot = static_cast<int>(s);
                    break;
                }
            require(slot >= 0, "AV1 reference is outside the internal DPB",
                VA_STATUS_ERROR_INVALID_PARAMETER);
            remapped.ref_frame_idx[i] = static_cast<uint8_t>(slot);
        }
    }

    static void remember_in(Slot (&slots)[kSlots], AV1ReferenceState& references, VASurfaceID surface,
        uint8_t refresh, const VADecPictureParameterBufferAV1& params)
    {
        if (!refresh)
            return;
        // Retire every old occurrence of this surface first. Doing this in the
        // same pass as the assignment below clears a slot we just wrote, which
        // leaves the DPB oscillating between two slots instead of filling.
        for (unsigned s = 0; s < kSlots; ++s)
            if (slots[s].surface == surface)
                slots[s].surface = VA_INVALID_SURFACE;
        bool assigned = false;
        for (unsigned s = 0; s < kSlots; ++s) {
            if (refresh & (1u << s)) {
                // A frame that refreshes every slot (a shown key frame) still
                // needs only one canonical slot for its surface identity.
                slots[s].surface = assigned ? VA_INVALID_SURFACE : surface;
                references.order_hint[s] = params.order_hint;
                assigned = true;
            }
        }
    }

    AV1SequenceState sequence_;
    AV1ReferenceState references_;
    Slot slots_[kSlots];
    Pending pending_;
    Pending held_;
    std::optional<AccessUnit> followup_;
    bool seen_sequence_ = false;
    bool emit_sequence_header_ = false;
    bool hardware_grain_ = false;
    bool force_shown_ = false;
};

} // namespace

std::unique_ptr<Translator> make_av1_dpb(VAProfile profile, bool hardware_grain, bool force_shown)
{
    return std::make_unique<AV1Dpb>(profile, hardware_grain, force_shown);
}

} // namespace iris::codec
