// SPDX-License-Identifier: MIT
//
// HEVC encode parameters. Main profile only: the encoder's raw port accepts
// NV12 and QC08C, never P010, so there is no 10-bit path to advertise.

#include "annexb.h"
#include "encode.h"

#include "../util/error.h"

namespace iris::codec {

namespace {

struct Level {
    unsigned idc; // general_level_idc = 30 * level
    int menu;
};

constexpr Level kLevels[] = {
    { 30, V4L2_MPEG_VIDEO_HEVC_LEVEL_1 },
    { 60, V4L2_MPEG_VIDEO_HEVC_LEVEL_2 },
    { 63, V4L2_MPEG_VIDEO_HEVC_LEVEL_2_1 },
    { 90, V4L2_MPEG_VIDEO_HEVC_LEVEL_3 },
    { 93, V4L2_MPEG_VIDEO_HEVC_LEVEL_3_1 },
    { 120, V4L2_MPEG_VIDEO_HEVC_LEVEL_4 },
    { 123, V4L2_MPEG_VIDEO_HEVC_LEVEL_4_1 },
    { 150, V4L2_MPEG_VIDEO_HEVC_LEVEL_5 },
    { 153, V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1 },
    { 156, V4L2_MPEG_VIDEO_HEVC_LEVEL_5_2 },
    { 180, V4L2_MPEG_VIDEO_HEVC_LEVEL_6 },
    { 183, V4L2_MPEG_VIDEO_HEVC_LEVEL_6_1 },
    { 186, V4L2_MPEG_VIDEO_HEVC_LEVEL_6_2 },
};

int level_menu(uint8_t idc)
{
    if (idc == 0)
        return -1;
    int menu = -1;
    for (const Level& level : kLevels)
        if (level.idc <= idc)
            menu = level.menu;
    return menu;
}

// HEVC slice types: 0 is B, 1 is P, 2 is I. The firmware writes one slice per
// picture and owns the picture type, so the only thing worth reading is
// whether the client asked for an intra picture without an IDR: that request
// is the one the driver has to promote, because Iris' FORCE_KEY_FRAME emits
// an IDR and an HEVC CRA has no control behind it.
bool intra_slice(uint8_t slice_type)
{
    return slice_type == 2;
}

class HevcEncoder final : public Encoder {
public:
    HevcEncoder(VAProfile profile, RateMode rate_mode)
        : profile_(profile)
        , rate_mode_(rate_mode)
    {
    }

    std::vector<uint8_t> prepend_parameter_sets(const std::vector<uint8_t>& access_unit,
        std::vector<NalUnit>& last) override
    {
        return codec::prepend_parameter_sets(access_unit, last, Codec::Hevc);
    }

    uint32_t v4l2_pixelformat() const override { return V4L2_PIX_FMT_HEVC; }

    VABufferID coded_buf(const EncodePicture& picture) const override
    {
        const auto* params = static_cast<const VAEncPictureParameterBufferHEVC*>(picture.picture);
        return params ? params->coded_buf : VA_INVALID_ID;
    }

    EncodeParams translate(const EncodePicture& picture) override
    {
        const auto* sequence = static_cast<const VAEncSequenceParameterBufferHEVC*>(picture.sequence);
        const auto* params = static_cast<const VAEncPictureParameterBufferHEVC*>(picture.picture);
        require(sequence != nullptr, "HEVC encode picture has no sequence parameters",
            VA_STATUS_ERROR_INVALID_PARAMETER);
        require(params != nullptr, "HEVC encode picture has no picture parameters",
            VA_STATUS_ERROR_INVALID_PARAMETER);
        const bool main10 = profile_ == VAProfileHEVCMain10;
        require(main10 || profile_ == VAProfileHEVCMain, "only HEVC Main encode is supported",
            VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
        // 0 is unset in some clients, and a Main 10 sequence may also leave
        // the idc at 1, so the depth check below decides.
        require(sequence->general_profile_idc == 0 || sequence->general_profile_idc == 1
                || (main10 && sequence->general_profile_idc == 2),
            "only HEVC Main encode is supported", VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
        // One raw format per context, one sequence header per stream.
        const unsigned bit_depth = sequence->seq_fields.bits.bit_depth_luma_minus8;
        require(sequence->seq_fields.bits.bit_depth_chroma_minus8 == bit_depth
                && ((main10 && bit_depth == 2) || (!main10 && bit_depth == 0)),
            main10 ? "Main 10 encode needs a 10-bit sequence" : "only 8-bit encode is supported",
            VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
        require(sequence->seq_fields.bits.chroma_format_idc == 1, "4:2:0 encode is required",
            VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
        // VA counts ip_period as the distance between two references, so one
        // B picture per P is ip_period 2. The encoder node takes at most one
        // B picture (V4L2_CID_MPEG_VIDEO_B_FRAMES max), and it schedules the
        // GOP itself from that single number.
        const unsigned b_frames = sequence->ip_period > 1 ? sequence->ip_period - 1 : 0;
        require(b_frames <= 1, "more than one B picture per P is not supported",
            VA_STATUS_ERROR_UNIMPLEMENTED);
        require(sequence->pic_width_in_luma_samples > 0 && sequence->pic_height_in_luma_samples > 0,
            "HEVC coded size is not set", VA_STATUS_ERROR_INVALID_PARAMETER);
        // The firmware codes at the surface size rounded to 32. A client may
        // declare that aligned size (FFmpeg passes its 1920x1088 context for
        // a 1920x1080 frame), but not a larger picture than we can feed.
        const unsigned coded_width = (picture.surface_width + 31) & ~31u;
        const unsigned coded_height = (picture.surface_height + 31) & ~31u;
        require(sequence->pic_width_in_luma_samples <= coded_width
                && sequence->pic_height_in_luma_samples <= coded_height,
            "HEVC coded size exceeds the input surface", VA_STATUS_ERROR_INVALID_PARAMETER);

        EncodeParams out;
        out.keyframe = params->pic_fields.bits.idr_pic_flag != 0;
        out.b_frames = b_frames;
        out.reconstruction = params->decoded_curr_pic.picture_id;
        // The firmware consumes pictures in display order; the client submits
        // them in coding order. HEVC names the display position in the
        // picture order count, which VA carries on the current picture.
        out.display_order = params->decoded_curr_pic.pic_order_cnt;
        out.profile = main10 ? V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN_10 : V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN;
        out.bit_depth = 8 + bit_depth;
        out.level = level_menu(sequence->general_level_idc);
        out.rate_mode = rate_mode_;
        out.bitrate = sequence->bits_per_second;
        out.gop_size = sequence->intra_period;
        out.cabac = true;

        if (const auto* rate = static_cast<const VAEncMiscParameterRateControl*>(
                find_misc(picture.misc, VAEncMiscParameterTypeRateControl))) {
            if (rate->bits_per_second) {
                // The field is the rate controller's maximum; the target is
                // target_percentage of it (va.h), so a client that asks for
                // VBR without a maximum — 2x at 50 %, which is what FFmpeg
                // sends without -maxrate — is not run at twice its rate.
                const uint32_t percentage = rate->target_percentage ? rate->target_percentage : 100;
                out.bitrate = static_cast<uint32_t>(
                    static_cast<uint64_t>(rate->bits_per_second) * percentage / 100);
                // A maximum above the target is the client's VBR ceiling.
                if (rate->bits_per_second > out.bitrate)
                    out.peak_bitrate = rate->bits_per_second;
                bitrate_ = out.bitrate;
                peak_bitrate_ = out.peak_bitrate;
            }
            if (rate->min_qp)
                out.min_qp = rate->min_qp;
            if (rate->max_qp)
                out.max_qp = rate->max_qp;
        } else if (bitrate_) {
            // No rate control in this picture: keep what the client last
            // configured instead of the sequence field, which is a rate and
            // not the target the client asked for.
            out.bitrate = bitrate_;
            out.peak_bitrate = peak_bitrate_;
        }
        if (const auto* frame = static_cast<const VAEncMiscParameterFrameRate*>(
                find_misc(picture.misc, VAEncMiscParameterTypeFrameRate))) {
            const unsigned num = frame->framerate & 0xffff;
            const unsigned den = frame->framerate >> 16;
            if (num && den) {
                out.frame_rate_num = num;
                out.frame_rate_den = den;
                out.frame_rate_set = true;
                frame_rate_num_ = num;
                frame_rate_den_ = den;
            }
        } else if (frame_rate_num_) {
            out.frame_rate_num = frame_rate_num_;
            out.frame_rate_den = frame_rate_den_;
        }
        const VAEncSliceParameterBufferHEVC* slice = picture.slices.empty()
            ? nullptr
            : static_cast<const VAEncSliceParameterBufferHEVC*>(picture.slices.front());
        // Deblocking lives in the slice header in VA and in a per-context
        // control in V4L2, so only the first slice can be forwarded. The
        // kernel's HEVC menu numbers the modes differently from H.264, so
        // the request is normalised to H.264's numbering here.
        if (slice != nullptr) {
            const uint32_t disabled = slice->slice_fields.bits.slice_deblocking_filter_disabled_flag;
            require(disabled <= 1, "invalid deblocking request", VA_STATUS_ERROR_INVALID_PARAMETER);
            // Filtering across slice boundaries is what mode 2 turns off,
            // and with one slice per picture it selects the same stream as
            // mode 0.
            out.deblock_mode = disabled ? 1
                                        : (slice->slice_fields.bits.slice_loop_filter_across_slices_enabled_flag
                                                  ? 0
                                                  : 2);
            out.deblock_alpha = disabled ? 0 : slice->slice_tc_offset_div2;
            out.deblock_beta = disabled ? 0 : slice->slice_beta_offset_div2;
            require(out.deblock_alpha >= -6 && out.deblock_alpha <= 6 && out.deblock_beta >= -6
                    && out.deblock_beta <= 6,
                "encode deblocking offsets are out of range", VA_STATUS_ERROR_INVALID_PARAMETER);
        }
        // Everything else the client can put in these buffers changes the
        // coded picture and has no control behind it: the firmware writes the
        // sequence headers, owns the reference structure and chooses the
        // quantisation offsets. Returning a stream that ignored the request
        // is worse than failing, which is also what the reference driver
        // (an upstream libva-v4l2 backend) does.
        require(!params->pic_fields.bits.tiles_enabled_flag && !params->num_tile_columns_minus1
                && !params->num_tile_rows_minus1 && !params->pic_fields.bits.entropy_coding_sync_enabled_flag,
            "tiles and wavefront coding are not supported", VA_STATUS_ERROR_UNIMPLEMENTED);
        require(!params->pic_fields.bits.dependent_slice_segments_enabled_flag
                && !params->pic_fields.bits.weighted_pred_flag
                && !params->pic_fields.bits.weighted_bipred_flag
                && !params->pic_fields.bits.transquant_bypass_enabled_flag
                && !params->pic_fields.bits.scaling_list_data_present_flag,
            "unsupported HEVC picture features", VA_STATUS_ERROR_UNIMPLEMENTED);
        require(params->pps_cb_qp_offset == 0 && params->pps_cr_qp_offset == 0,
            "chroma QP offsets are not supported", VA_STATUS_ERROR_UNIMPLEMENTED);
        require(params->num_ref_idx_l0_default_active_minus1 == 0 && !params->ctu_max_bitsize_allowed,
            "reference indexes and CTU bit limits are not supported", VA_STATUS_ERROR_UNIMPLEMENTED);
        if (slice != nullptr) {
            require(slice->slice_cb_qp_offset == 0 && slice->slice_cr_qp_offset == 0,
                "chroma QP offsets are not supported", VA_STATUS_ERROR_UNIMPLEMENTED);
            require(slice->num_ref_idx_l0_active_minus1 == 0
                    && !slice->slice_fields.bits.dependent_slice_segment_flag
                    && !slice->slice_fields.bits.colour_plane_id,
                "unsupported HEVC slice features", VA_STATUS_ERROR_UNIMPLEMENTED);
            // The count only has to be non-zero. It is deliberately not
            // compared with the CTU grid: clients send a nominal value here
            // (test/unit/encode-params-test.cc records the shape FFmpeg renders)
            // and the firmware decides the slice layout from the picture
            // parameters. Zero describes no slice at all, so it is refused.
            require(slice->slice_segment_address == 0 && slice->num_ctu_in_slice != 0,
                "invalid slice geometry", VA_STATUS_ERROR_INVALID_PARAMETER);
            // Picture type, deblocking and QP are per-context controls, so
            // slices that disagreed could not be expressed.
            for (const void* raw : picture.slices) {
                const auto* other = static_cast<const VAEncSliceParameterBufferHEVC*>(raw);
                require(other->slice_type == slice->slice_type
                        && other->slice_qp_delta == slice->slice_qp_delta
                        && other->slice_fields.bits.slice_deblocking_filter_disabled_flag
                            == slice->slice_fields.bits.slice_deblocking_filter_disabled_flag
                        && other->slice_fields.bits.slice_loop_filter_across_slices_enabled_flag
                            == slice->slice_fields.bits.slice_loop_filter_across_slices_enabled_flag
                        && other->slice_tc_offset_div2 == slice->slice_tc_offset_div2
                        && other->slice_beta_offset_div2 == slice->slice_beta_offset_div2,
                    "slices of one picture disagree", VA_STATUS_ERROR_INVALID_PARAMETER);
                require(other->num_ctu_in_slice != 0, "a slice covers no CTUs",
                    VA_STATUS_ERROR_INVALID_PARAMETER);
            }
            const unsigned slices = static_cast<unsigned>(picture.slices.size());
            require(slices <= 128, "more than 128 slices in a picture", VA_STATUS_ERROR_UNIMPLEMENTED);
            out.slices = slices;
            if (slices > 1) {
                // The firmware's budget is counted in 16x16 macroblocks, so
                // round the coded picture to the MB grid before dividing.
                const unsigned total_mb = ((coded_width + 15) / 16) * ((coded_height + 15) / 16);
                out.slice_mb = (total_mb + slices - 1) / slices;
            }
            // HEVC slice types are B = 0, P = 1, I = 2.
            const bool b_slice = slice->slice_type == 0;
            require(slice->slice_type <= 2, "only I, P and B slices are supported",
                VA_STATUS_ERROR_UNIMPLEMENTED);
            require(!b_slice || b_frames != 0, "a B slice needs ip_period > 1",
                VA_STATUS_ERROR_INVALID_PARAMETER);
            require(!params->pic_fields.bits.idr_pic_flag || intra_slice(slice->slice_type),
                "an IDR needs an I slice", VA_STATUS_ERROR_INVALID_PARAMETER);
            out.intra = intra_slice(slice->slice_type);
            out.b_picture = b_slice;
            if (!out.intra) {
                const VAPictureHEVC& ref = slice->ref_pic_list0[0];
                const bool valid = ref.picture_id != VA_INVALID_SURFACE
                    && !(ref.flags & (VA_PICTURE_HEVC_INVALID | VA_PICTURE_HEVC_LONG_TERM_REFERENCE));
                require(valid, "an inter picture needs a short-term reference",
                    VA_STATUS_ERROR_INVALID_PARAMETER);
                out.reference = ref.picture_id;
                if (b_slice) {
                    const VAPictureHEVC& future = slice->ref_pic_list1[0];
                    // No VA surface is 0, so a zero here is an entry the
                    // client never filled in.
                    require(future.picture_id != VA_INVALID_SURFACE && future.picture_id != 0
                            && !(future.flags
                                & (VA_PICTURE_HEVC_INVALID | VA_PICTURE_HEVC_LONG_TERM_REFERENCE)),
                        "a B picture needs a future short-term reference",
                        VA_STATUS_ERROR_INVALID_PARAMETER);
                }
            }
            // A non-IDR intra picture (FFmpeg sends an HEVC CRA for its I
            // pictures) has no control behind it. Promote it to an IDR the
            // same way the reference driver does; ignoring the request would
            // let the firmware code it as a P.
            if (out.intra) {
                out.promoted = !out.keyframe;
                out.keyframe = true;
            }
        } else {
            require(!params->pic_fields.bits.idr_pic_flag, "an IDR needs an I slice",
                VA_STATUS_ERROR_INVALID_PARAMETER);
        }
        if (const auto* rir = static_cast<const VAEncMiscParameterRIR*>(
                find_misc(picture.misc, VAEncMiscParameterTypeRIR))) {
            // Same mapping as H.264. VA counts the window in MB rows (16
            // lines at 4:2:0); the node takes a picture count.
            require(rir->rir_flags.bits.enable_rir_row && !rir->rir_flags.bits.enable_rir_column,
                "only a rolling row intra refresh is supported", VA_STATUS_ERROR_UNIMPLEMENTED);
            const unsigned rows = rir->intra_insert_size;
            require(rows > 0, "intra refresh needs an insertion size",
                VA_STATUS_ERROR_INVALID_PARAMETER);
            const unsigned mb_rows = (coded_height + 15) / 16;
            intra_refresh_period_ = mb_rows > rows ? (mb_rows + rows - 1) / rows : 1;
        }
        // Both are per-context controls the client may send once, so every
        // picture repeats the last value; reading a later picture as "none"
        // would fail the change check in apply_dynamic().
        temporal_layers_ = temporal_layers_of(picture.misc, temporal_layers_);
        out.temporal_layers = temporal_layers_;
        out.intra_refresh_period = intra_refresh_period_;
        // With one B per P nothing predicts from that B, so a client marks it
        // non-reference. The firmware owns the structure and the flag does not
        // reach it; a non-reference P picture would still promise a stream the
        // firmware does not code, so only the B case is accepted.
        require(params->pic_fields.bits.reference_pic_flag != 0 || out.b_picture,
            "non-reference pictures are not supported", VA_STATUS_ERROR_UNIMPLEMENTED);
        // The client's coding_type must agree with the slice it wrote: the
        // firmware derives the picture type from the slice, and a mismatch
        // means the two buffers describe different pictures. VA numbers the
        // HEVC picture types I = 1, P = 2, B = 3.
        require(params->pic_fields.bits.coding_type
                == (out.intra ? 1u : (out.b_picture ? 3u : 2u)),
            "coding_type does not match the slice type", VA_STATUS_ERROR_INVALID_PARAMETER);
        // CBR names its target as the peak. VBR keeps the client's ceiling
        // when it gave one above the target; CQP has no rate control at all.
        if (out.rate_mode == RateMode::Cbr)
            out.peak_bitrate = out.bitrate;
        else if (out.rate_mode == RateMode::Cqp)
            out.peak_bitrate = 0;
        require(out.rate_mode != RateMode::Cbr || out.bitrate > 0, "CBR needs a bitrate",
            VA_STATUS_ERROR_INVALID_PARAMETER);
        if (out.rate_mode == RateMode::Cqp) {
            int qp = params->pic_init_qp;
            if (slice != nullptr)
                qp += slice->slice_qp_delta;
            require(qp >= 1 && qp <= 51, "encode QP is out of range", VA_STATUS_ERROR_INVALID_PARAMETER);
            out.qp = qp;
        }
        out.prefix_nals = picture.packed_headers;
        // The encoder node's ROI map is one delta per 32x32 coding unit.
        out.roi_map = roi_map_of(picture, 32);
        out.roi_regions = static_cast<unsigned>(picture.roi.size());
        return out;
    }

private:
    VAProfile profile_;
    RateMode rate_mode_;
    // The rate the client configured most recently. FFmpeg renders the
    // rate-control misc buffer once, with the first picture, so every later
    // picture arrives without it; falling back to the sequence field there
    // would reprogram the controller on each picture with a value that is a
    // rate rather than the client's target.
    uint32_t bitrate_ = 0;
    uint32_t peak_bitrate_ = 0;
    unsigned frame_rate_num_ = 0;
    unsigned frame_rate_den_ = 0;
    unsigned intra_refresh_period_ = 0;
    unsigned temporal_layers_ = 0;
};

} // namespace

std::unique_ptr<Encoder> make_hevc_encoder(VAProfile profile, RateMode rate_mode)
{
    return std::make_unique<HevcEncoder>(profile, rate_mode);
}

} // namespace iris::codec
