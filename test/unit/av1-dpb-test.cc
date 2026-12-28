// Host-only tests for the default internal-DPB AV1 translator. make_av1()
// remains available as a one-line rollback path and has its own tests.
#include "../../src/codec/av1_dpb.h"
#include "../../src/codec/translator.h"
#include "../../src/util/error.h"
#include "../../src/util/options.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

constexpr unsigned kSlots = 8;

int failures = 0;
void check(bool ok, const char* what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

template <typename F> VAStatus status_of(F&& f)
{
    try {
        f();
    } catch (const iris::Error& error) {
        return error.status;
    }
    return VA_STATUS_SUCCESS;
}

VADecPictureParameterBufferAV1 params(unsigned surface, bool key, unsigned hint)
{
    VADecPictureParameterBufferAV1 p = {};
    p.profile = 0;
    auto& seq = p.seq_info_fields.fields;
    seq.enable_order_hint = 0;
    seq.subsampling_x = 1;
    seq.subsampling_y = 1;
    p.order_hint_bits_minus_1 = 0;
    p.frame_width_minus1 = 63;
    p.frame_height_minus1 = 63;
    auto& pic = p.pic_info_fields.bits;
    pic.frame_type = key ? 0 : 1;
    pic.show_frame = 1;
    pic.error_resilient_mode = 1;
    pic.disable_cdf_update = 1;
    pic.uniform_tile_spacing_flag = 1;
    p.tile_cols = 1;
    p.tile_rows = 1;
    p.base_qindex = 54;
    p.mode_control_fields.bits.tx_mode = 2;
    p.order_hint = hint;
    p.primary_ref_frame = 7;
    p.current_frame = surface;
    return p;
}

struct Obu {
    unsigned type;
    size_t size;
    std::vector<uint8_t> payload;
};

std::vector<Obu> obus(const std::vector<uint8_t>& data)
{
    std::vector<Obu> out;
    size_t i = 0;
    while (i < data.size()) {
        const uint8_t h = data[i];
        const unsigned type = (h >> 3) & 0xf;
        const bool ext = (h >> 2) & 1;
        const bool has_size = (h >> 1) & 1;
        if (!has_size)
            throw std::runtime_error("OBU without size field");
        size_t c = i + 1 + (ext ? 1 : 0);
        size_t size = 0;
        unsigned shift = 0;
        while (true) {
            if (c >= data.size())
                throw std::runtime_error("truncated OBU size");
            const uint8_t b = data[c++];
            size |= static_cast<size_t>(b & 0x7f) << shift;
            shift += 7;
            if (!(b & 0x80))
                break;
        }
        if (c + size > data.size())
            throw std::runtime_error("truncated OBU payload");
        out.push_back({ type, size, { data.begin() + static_cast<long>(c),
                                     data.begin() + static_cast<long>(c + size) } });
        i = c + size;
    }
    return out;
}

// MSB-first bit reader over the frame header. The tests below only read the
// fixed-position fields before any variable-length syntax.
class Bits {
public:
    explicit Bits(const std::vector<uint8_t>& data)
        : data_(data)
    {
    }
    unsigned get(unsigned count)
    {
        unsigned value = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (pos_ >= data_.size() * 8)
                throw std::runtime_error("frame header ended early");
            value = (value << 1) | ((data_[pos_ / 8] >> (7 - (pos_ % 8))) & 1u);
            ++pos_;
        }
        return value;
    }
    void skip(unsigned count) { get(count); }

private:
    const std::vector<uint8_t>& data_;
    size_t pos_ = 0;
};

// show_existing_frame(1), frame_type(2), show_frame(1), showable(1 when
// hidden), error_resilient(1 unless forced), disable_cdf(1),
// allow_screen_content(1), force_integer_mv(1 when allowed), frame_size_
// override(1), then refresh_frame_flags(8) for a non-reset inter frame.
struct FrameHeader {
    unsigned frame_type;
    bool show_frame;
    bool showable_frame;
    bool error_resilient;
    unsigned order_hint;
    unsigned primary_ref_frame;
    uint8_t refresh;
    unsigned ref_order_hints[kSlots];
};

// Parse OBU_FRAME header fields emitted by av1_obu.cc.
FrameHeader frame_header_full(const Obu& frame,
    bool enable_order_hint = false, unsigned order_hint_bits = 0)
{
    Bits b(frame.payload);
    b.get(1); // show_existing_frame
    const unsigned type = b.get(2);
    const bool show = b.get(1) != 0;
    const bool showable = show ? false : (b.get(1) != 0);
    const bool implicit_refresh = type == 3 || (type == 0 && show);
    const bool er = implicit_refresh ? true : (b.get(1) != 0);
    b.get(1); // disable_cdf_update
    const bool sct = b.get(1) != 0; // allow_screen_content_tools (always present)
    if (sct)
        b.get(1); // force_integer_mv
    if (type != 3)
        b.get(1); // frame_size_override_flag
    const unsigned oh = (enable_order_hint && order_hint_bits > 0)
        ? static_cast<unsigned>(b.get(order_hint_bits)) : 0u;
    const bool frame_is_intra = type == 0 || type == 2;
    const unsigned pref = (!frame_is_intra && !er)
        ? static_cast<unsigned>(b.get(3)) : 7u;
    const uint8_t refresh = implicit_refresh ? 0xffu : static_cast<uint8_t>(b.get(8));
    FrameHeader out = { type, show, showable, er, oh, pref, refresh, {} };
    if ((!frame_is_intra || refresh != 0xffu) && er && enable_order_hint && order_hint_bits > 0) {
        for (unsigned i = 0; i < kSlots; ++i)
            out.ref_order_hints[i] = static_cast<unsigned>(b.get(order_hint_bits));
    }
    return out;
}

FrameHeader frame_header(const Obu& frame, bool, bool)
{
    return frame_header_full(frame);
}

void translate(const VADecPictureParameterBufferAV1& p,
    iris::codec::Translator& t, iris::codec::AccessUnit& out)
{
    const uint8_t tile[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    VASliceParameterBufferAV1 slice = {};
    slice.slice_data_size = sizeof(tile);
    iris::codec::Picture picture;
    picture.parameters = &p;
    picture.slice_parameters = { &slice };
    picture.slice_data = { { tile, sizeof(tile) } };
    picture.surface_id = p.current_frame;
    t.translate(picture, out);
}

// FFmpeg may send one contiguous VASliceDataBufferType and two
// VASliceParameterBufferType entries. The OBU writer counts tile payloads
// against tile_cols * tile_rows, so the parameters define the tile entries.
void test_split_tile_parameters()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;
    auto key = params(10, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        key.ref_frame_map[i] = VA_INVALID_SURFACE;
    key.frame_width_minus1 = 255; // two 64x64 superblock columns
    key.tile_cols = 2;
    key.tile_rows = 1;

    const uint8_t tile[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    VASliceParameterBufferAV1 first = {};
    first.slice_data_offset = 0;
    first.slice_data_size = 4;
    VASliceParameterBufferAV1 second = {};
    second.slice_data_offset = 4;
    second.slice_data_size = 4;
    iris::codec::Picture picture;
    picture.parameters = &key;
    picture.slice_parameters = { &first, &second };
    picture.slice_data = { { tile, sizeof(tile) } };
    picture.surface_id = key.current_frame;
    t->translate(picture, out);
    check(!out.bytes.empty(), "split tile parameters produce a temporal unit");
}

// Every vaEndPicture must produce a unit immediately: no hold, no deferred.
void test_no_hold()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;
    auto key = params(10, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        key.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(key, *t, out);
    check(!out.deferred, "key frame is submitted immediately");
    check(!out.bytes.empty(), "key frame produces bytes");
    check(out.completions == 1, "key frame produces one completion");
    check(t->held_surface() == VA_INVALID_ID, "DPB translator holds no surface");
    check(!t->flush(out), "DPB translator has no tail to flush");
}

// Eight inter frames each take one slot; each one emits a unit and refreshes
// exactly one slot. The ninth frame finds all eight busy.
void test_slot_exhaustion_and_install()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;

    auto key = params(100, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        key.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(key, *t, out);

    // Frame 2..8 reference every surface decoded so far, so each new frame
    // takes the next free slot and the DPB fills to eight slots.
    for (unsigned frame = 2; frame <= 8; ++frame) {
        auto p = params(100 + frame - 1, false, frame - 1);
        for (unsigned i = 0; i < kSlots; ++i)
            p.ref_frame_map[i] = i < frame - 1 ? static_cast<VASurfaceID>(100 + i)
                : VA_INVALID_SURFACE;
        for (unsigned i = 0; i < 7; ++i)
            p.ref_frame_idx[i] = 0;
        translate(p, *t, out);
        check(!out.deferred, "inter frame is submitted immediately");
        check(!out.bytes.empty(), "inter frame produces bytes");
    }

    // Frame 9 names all eight surfaces: no slot is free, so this picture is
    // decoded without refreshing anything and kept as the pending reference.
    auto full = params(108, false, 8);
    for (unsigned i = 0; i < kSlots; ++i)
        full.ref_frame_map[i] = 100 + i;
    for (unsigned i = 0; i < 7; ++i)
        full.ref_frame_idx[i] = 0;
    translate(full, *t, out);
    check(!out.deferred, "full-DPB frame is still submitted immediately");
    check(out.completions == 1, "full-DPB frame has no install replay yet");

    // Frame 10 drops its reference to slot 1 but still names the pending
    // frame's surface (108). The pending picture is replayed as a hidden
    // install frame in one two-FRAME temporal unit.
    auto p = params(109, false, 9);
    for (unsigned i = 0; i < kSlots; ++i)
        p.ref_frame_map[i] = 100 + i;
    p.ref_frame_map[1] = VA_INVALID_SURFACE;
    p.ref_frame_map[7] = 108;
    for (unsigned i = 0; i < 7; ++i)
        p.ref_frame_idx[i] = 0;
    translate(p, *t, out);
    check(!out.deferred, "full-DPB frame is submitted immediately");
    check(out.completions == 2, "install unit declares two completions");
    const auto u = obus(out.bytes);
    unsigned frames = 0;
    for (const auto& o : u)
        if (o.type == 6)
            ++frames;
    check(frames == 2, "install unit contains two FRAME OBUs");
    check(u.size() == 3 || u.size() == 4, "one TD, optional SEQ, two FRAMEs");
    std::vector<FrameHeader> headers;
    for (const auto& o : u)
        if (o.type == 6)
            headers.push_back(frame_header(o, false, true));
    check(headers.size() == 2, "two frame headers are parseable");
    check(!headers[0].show_frame, "install frame is hidden");
    check(headers[1].show_frame, "shown frame is shown");
    check(headers[0].refresh != 0, "install frame refreshes a slot");
    check(headers[0].refresh != headers[1].refresh,
        "hidden install and shown frame must not refresh the same slot");
}

// The successor must be able to name the pending picture through a real
// ref_frame_idx value. The install has to register that picture in the
// internal DPB *before* the shown frame's references are resolved.
void test_install_resolves_references_to_pending_surface()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;

    auto key = params(100, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        key.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(key, *t, out);

    for (unsigned frame = 2; frame <= 8; ++frame) {
        auto p = params(100 + frame - 1, false, frame - 1);
        for (unsigned i = 0; i < kSlots; ++i)
            p.ref_frame_map[i] = i < frame - 1 ? static_cast<VASurfaceID>(100 + i)
                : VA_INVALID_SURFACE;
        for (unsigned i = 0; i < 7; ++i)
            p.ref_frame_idx[i] = 0;
        translate(p, *t, out);
    }

    auto full = params(108, false, 8);
    for (unsigned i = 0; i < kSlots; ++i)
        full.ref_frame_map[i] = 100 + i;
    for (unsigned i = 0; i < 7; ++i)
        full.ref_frame_idx[i] = 0;
    translate(full, *t, out);

    // Slot 1 is released, but the pending surface 108 stays live in slot 7
    // and every reference name points at it.
    auto p = params(109, false, 9);
    for (unsigned i = 0; i < kSlots; ++i)
        p.ref_frame_map[i] = 100 + i;
    p.ref_frame_map[1] = VA_INVALID_SURFACE;
    p.ref_frame_map[7] = 108;
    for (unsigned i = 0; i < 7; ++i)
        p.ref_frame_idx[i] = 7;
    translate(p, *t, out);
    check(out.completions == 2, "install unit declares two completions");
    const auto u = obus(out.bytes);
    unsigned frames = 0;
    for (const auto& o : u)
        if (o.type == 6)
            ++frames;
    check(frames == 2, "install unit contains two FRAME OBUs");
}

// VA may submit a picture the stream never shows. It has no client pixels to
// return, but it still refreshes a DPB slot and its successor may name it.
void test_client_hidden_frame()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;

    auto key = params(100, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        key.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(key, *t, out);
    check(!out.hidden, "shown key frame is not hidden");

    auto hidden = params(101, false, 1);
    hidden.pic_info_fields.bits.show_frame = 0;
    hidden.pic_info_fields.bits.showable_frame = 0;
    hidden.ref_frame_map[0] = 100;
    for (unsigned i = 0; i < 7; ++i)
        hidden.ref_frame_idx[i] = 0;
    translate(hidden, *t, out);
    check(out.hidden, "client show_frame=0 picture is marked hidden");
    check(!out.deferred, "client hidden picture is submitted immediately");
    check(out.completions == 1, "client hidden picture has one completion");

    auto shown = params(102, false, 2);
    shown.ref_frame_map[0] = 100;
    shown.ref_frame_map[1] = 101;
    for (unsigned i = 0; i < 7; ++i)
        shown.ref_frame_idx[i] = 1;
    translate(shown, *t, out);
    check(!out.hidden, "successor is shown");
    check(!out.bytes.empty(), "hidden reference still permits the next frame");
}

// A client show_frame=0 picture can also be the shown half of an install
// unit. Both firmware completions are NOSHOW, so the target must stay hidden:
// the session consumes the internal install half as invisible and publishes
// this client picture on the second half (test/unit/session-test.cc).
void test_hidden_install_target_stays_hidden()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;
    auto key = params(100, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        key.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(key, *t, out);

    for (unsigned frame = 2; frame <= 8; ++frame) {
        auto p = params(100 + frame - 1, false, frame - 1);
        for (unsigned i = 0; i < kSlots; ++i)
            p.ref_frame_map[i] = i < frame - 1 ? static_cast<VASurfaceID>(100 + i)
                : VA_INVALID_SURFACE;
        for (unsigned i = 0; i < 7; ++i)
            p.ref_frame_idx[i] = 0;
        translate(p, *t, out);
    }
    auto full = params(108, false, 8);
    for (unsigned i = 0; i < kSlots; ++i)
        full.ref_frame_map[i] = 100 + i;
    translate(full, *t, out);

    auto hidden = params(109, false, 9);
    hidden.pic_info_fields.bits.show_frame = 0;
    for (unsigned i = 0; i < kSlots; ++i)
        hidden.ref_frame_map[i] = 100 + i;
    hidden.ref_frame_map[1] = VA_INVALID_SURFACE;
    hidden.ref_frame_map[7] = 108;
    for (unsigned i = 0; i < 7; ++i)
        hidden.ref_frame_idx[i] = 7;
    translate(hidden, *t, out);
    check(out.completions == 2, "hidden install unit declares two completions");
    check(out.hidden, "hidden install target stays hidden");
}

// A new sequence header must clear internal slot identities: a VA surface id
// from the old sequence is not a reference in the new one.
void test_sequence_restart_clears_slots()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;
    auto first = params(100, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        first.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(first, *t, out);
    check(out.sequence_start, "first key frame starts a sequence");

    auto restart = params(200, true, 0);
    restart.frame_width_minus1 = 127;
    restart.frame_height_minus1 = 127;
    for (unsigned i = 0; i < kSlots; ++i)
        restart.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(restart, *t, out);
    check(out.sequence_start, "a second key frame restarts the sequence");
    check(out.completions == 1, "restart has no stale install replay");
    const auto u = obus(out.bytes);
    unsigned frames = 0, headers = 0;
    for (const auto& o : u) {
        if (o.type == 6)
            ++frames;
        if (o.type == 1)
            ++headers;
    }
    check(frames == 1, "restart emits one frame");
    check(headers == 1, "restart emits its own sequence header");

    auto next = params(201, false, 1);
    next.ref_frame_map[0] = 200;
    for (unsigned i = 0; i < 7; ++i)
        next.ref_frame_idx[i] = 0;
    translate(next, *t, out);
    check(!out.bytes.empty(), "successor resolves against the new sequence");
}

// The DPB holds no picture for a successor: EOS has no tail to guess and no
// sync bound to expire.
void test_flush_has_no_tail()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;
    auto key = params(100, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        key.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(key, *t, out);
    check(!out.deferred, "key frame is already submitted");
    check(t->held_surface() == VA_INVALID_ID, "nothing is held at EOS");
    check(!t->flush(out), "flush submits no guessed tail");
    check(!out.deferred, "flush leaves no deferred unit");
    check(t->held_surface() == VA_INVALID_ID, "flush still holds nothing");
}

} // namespace

// The client owns the tile offsets and sizes in VASliceParameterBufferAV1.
// An entry that does not address the concatenated slice data must be refused
// before the OBU writer walks past the buffer, and the four-byte size prefix
// makes a zero-length tile unrepresentable.
void test_rejects_tiles_outside_the_data()
{
    const uint8_t tile[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    const auto rejects = [&](uint32_t offset, uint32_t size, const char* what) {
        auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
        iris::codec::AccessUnit out;
        auto key = params(10, true, 0);
        for (unsigned i = 0; i < kSlots; ++i)
            key.ref_frame_map[i] = VA_INVALID_SURFACE;
        key.frame_width_minus1 = 255; // two 64x64 superblock columns
        key.tile_cols = 2;
        key.tile_rows = 1;

        VASliceParameterBufferAV1 first = {};
        first.slice_data_size = 4;
        VASliceParameterBufferAV1 second = {};
        second.slice_data_offset = offset;
        second.slice_data_size = size;
        iris::codec::Picture picture;
        picture.parameters = &key;
        picture.slice_parameters = { &first, &second };
        picture.slice_data = { { tile, sizeof(tile) } };
        picture.surface_id = key.current_frame;
        check(status_of([&] { t->translate(picture, out); }) == VA_STATUS_ERROR_INVALID_BUFFER, what);
    };
    rejects(4, 8, "a tile that runs past the slice data is refused");
    rejects(100, 4, "a tile offset past the slice data is refused");
    rejects(4, 0, "an empty tile payload is refused");
}

// ref_frame_idx[] is a client uint8_t indexing an eight-entry map.
void test_rejects_reference_index_outside_the_map()
{
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0);
    iris::codec::AccessUnit out;
    auto key = params(100, true, 0);
    for (unsigned i = 0; i < kSlots; ++i)
        key.ref_frame_map[i] = VA_INVALID_SURFACE;
    translate(key, *t, out);

    auto bad = params(101, false, 1);
    for (unsigned i = 0; i < kSlots; ++i)
        bad.ref_frame_map[i] = i == 0 ? 100 : VA_INVALID_SURFACE;
    bad.ref_frame_idx[0] = 200;

    const uint8_t tile[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    VASliceParameterBufferAV1 slice = {};
    slice.slice_data_size = sizeof(tile);
    iris::codec::Picture picture;
    picture.parameters = &bad;
    picture.slice_parameters = { &slice };
    picture.slice_data = { { tile, sizeof(tile) } };
    picture.surface_id = bad.current_frame;
    check(status_of([&] { t->translate(picture, out); }) == VA_STATUS_ERROR_INVALID_PARAMETER,
        "ref_frame_idx outside the reference map is refused");
}

void test_force_shown_promotes_client_hidden_frames()
{
    iris::codec::AccessUnit out;

    // 1. Default force_shown=false keeps hidden KEY_FRAME hidden (frame_type=0, show_frame=0).
    {
        auto def = iris::codec::make_av1_dpb(VAProfileAV1Profile0, false, false);
        auto key = params(50, true, 0);
        key.pic_info_fields.bits.show_frame = 0;
        key.pic_info_fields.bits.showable_frame = 1;
        for (unsigned i = 0; i < kSlots; ++i)
            key.ref_frame_map[i] = VA_INVALID_SURFACE;
        translate(key, *def, out);
        check(out.hidden, "default force_shown=false keeps hidden key frame hidden");
        std::vector<FrameHeader> headers;
        for (const auto& o : obus(out.bytes))
            if (o.type == 6)
                headers.push_back(frame_header_full(o));
        check(headers.size() == 1 && headers[0].frame_type == 0 && !headers[0].show_frame
                && headers[0].showable_frame && headers[0].refresh == 0x01,
            "force_shown=false emits hidden KEY_FRAME with single-slot refresh");
    }

    // 2. force_shown=true keeps initial hidden KEY_FRAME as KEY_FRAME (AV1 7.5)
    //    with show_frame=1 (implicit all-slot refresh is verified on DPB state in #7).
    auto t = iris::codec::make_av1_dpb(VAProfileAV1Profile0, false, true);
    {
        auto key = params(100, true, 0);
        key.pic_info_fields.bits.show_frame = 0;
        key.pic_info_fields.bits.showable_frame = 1;
        for (unsigned i = 0; i < kSlots; ++i)
            key.ref_frame_map[i] = VA_INVALID_SURFACE;
        translate(key, *t, out);
        check(out.sequence_start, "promoted initial hidden key frame starts sequence");
        check(!out.hidden, "force_shown marks hidden key frame non-hidden");
        const auto u = obus(out.bytes);
        bool saw_seq = false;
        std::vector<FrameHeader> headers;
        for (const auto& o : u) {
            if (o.type == 1)
                saw_seq = true;
            if (o.type == 6)
                headers.push_back(frame_header_full(o));
        }
        check(saw_seq, "promoted initial hidden key frame emits sequence header");
        check(headers.size() == 1 && headers[0].frame_type == 0 && headers[0].show_frame,
            "promoted initial hidden key frame stays KEY_FRAME with show_frame=1");
    }

    // 3. Promoted hidden INTER_FRAME stays INTER_FRAME with show_frame=1 and single-slot refresh.
    {
        auto hidden_inter = params(101, false, 1);
        hidden_inter.pic_info_fields.bits.show_frame = 0;
        hidden_inter.pic_info_fields.bits.showable_frame = 1;
        hidden_inter.ref_frame_map[0] = 100;
        for (unsigned i = 0; i < 7; ++i)
            hidden_inter.ref_frame_idx[i] = 0;
        translate(hidden_inter, *t, out);
        check(!out.hidden, "force_shown marks hidden inter frame non-hidden");
        std::vector<FrameHeader> headers;
        for (const auto& o : obus(out.bytes))
            if (o.type == 6)
                headers.push_back(frame_header_full(o));
        check(headers.size() == 1 && headers[0].frame_type == 1 && headers[0].show_frame
                && headers[0].refresh == 0x02,
            "promoted hidden inter frame stays INTER with show_frame=1 and refresh=0x02");
    }

    // 4. Mid-stream hidden KEY_FRAME emits sequence header + KEY_FRAME + show_frame=1.
    {
        auto key2 = params(200, true, 0);
        key2.pic_info_fields.bits.show_frame = 0;
        key2.pic_info_fields.bits.showable_frame = 0;
        for (unsigned i = 0; i < kSlots; ++i)
            key2.ref_frame_map[i] = VA_INVALID_SURFACE;
        translate(key2, *t, out);
        check(out.sequence_start && !out.hidden, "mid-stream hidden key frame restarts sequence shown");
        bool saw_seq = false;
        std::vector<FrameHeader> headers;
        for (const auto& o : obus(out.bytes)) {
            if (o.type == 1)
                saw_seq = true;
            if (o.type == 6)
                headers.push_back(frame_header_full(o));
        }
        check(saw_seq && headers.size() == 1 && headers[0].frame_type == 0
                && headers[0].show_frame,
            "mid-stream hidden key frame emits sequence header + shown KEY_FRAME");
    }

    // 5. Hidden SWITCH_FRAME stays SWITCH_FRAME with show_frame=1.
    {
        auto sw = params(201, false, 1);
        sw.pic_info_fields.bits.frame_type = 3; // SWITCH_FRAME
        sw.pic_info_fields.bits.show_frame = 0;
        sw.pic_info_fields.bits.showable_frame = 1;
        sw.frame_width_minus1 = 62;
        sw.ref_frame_map[0] = 200;
        translate(sw, *t, out);
        check(!out.hidden, "promoted hidden SWITCH_FRAME is non-hidden");
        std::vector<FrameHeader> headers;
        for (const auto& o : obus(out.bytes))
            if (o.type == 6)
                headers.push_back(frame_header_full(o));
        check(headers.size() == 1 && headers[0].frame_type == 3 && headers[0].show_frame,
            "promoted hidden SWITCH_FRAME stays SWITCH_FRAME with show_frame=1");
    }

    // 6. Promoted non-showable hidden frame strips stale apply_grain=1 under
    //    hardware_grain=true, while a showable hidden frame preserves it.
    {
        auto tg_stale = iris::codec::make_av1_dpb(VAProfileAV1Profile0, true, true);
        auto tg_clean = iris::codec::make_av1_dpb(VAProfileAV1Profile0, true, true);
        auto tg_showable = iris::codec::make_av1_dpb(VAProfileAV1Profile0, true, true);
        auto k = params(300, true, 0);
        k.seq_info_fields.fields.film_grain_params_present = 1;
        for (unsigned i = 0; i < kSlots; ++i)
            k.ref_frame_map[i] = VA_INVALID_SURFACE;
        iris::codec::AccessUnit a, b, c;
        translate(k, *tg_stale, a);
        translate(k, *tg_clean, b);
        translate(k, *tg_showable, c);

        auto stale = params(301, false, 1);
        stale.seq_info_fields.fields.film_grain_params_present = 1;
        stale.pic_info_fields.bits.show_frame = 0;
        stale.pic_info_fields.bits.showable_frame = 0;
        stale.ref_frame_map[0] = 300;
        for (unsigned i = 0; i < 7; ++i)
            stale.ref_frame_idx[i] = 0;
        stale.film_grain_info.film_grain_info_fields.bits.apply_grain = 1;
        stale.film_grain_info.grain_seed = 0x1234;

        auto clean = stale;
        clean.film_grain_info.film_grain_info_fields.bits.apply_grain = 0;
        clean.film_grain_info.grain_seed = 0;

        auto showable = stale;
        showable.pic_info_fields.bits.showable_frame = 1;

        translate(stale, *tg_stale, a);
        translate(clean, *tg_clean, b);
        translate(showable, *tg_showable, c);
        check(a.bytes == b.bytes, "non-showable promoted frame strips stale apply_grain (hw_grain=true)");
        check(c.bytes != b.bytes, "showable promoted frame preserves apply_grain (hw_grain=true)");
    }

    // 7. Verify effective_resets updates ALL 8 reference order_hints after a
    //    promoted hidden KEY_FRAME (non-zero order_hint), and verify
    //    error_resilient_mode=0 + non-default primary_ref_frame=2.
    {
        auto toh = iris::codec::make_av1_dpb(VAProfileAV1Profile0, false, true);
        auto k = params(400, true, 5);
        k.seq_info_fields.fields.enable_order_hint = 1;
        k.order_hint_bits_minus_1 = 7;
        k.pic_info_fields.bits.show_frame = 0;
        k.pic_info_fields.bits.showable_frame = 1;
        for (unsigned i = 0; i < kSlots; ++i)
            k.ref_frame_map[i] = VA_INVALID_SURFACE;
        translate(k, *toh, out);

        auto er_follow = params(401, false, 9);
        er_follow.seq_info_fields.fields.enable_order_hint = 1;
        er_follow.order_hint_bits_minus_1 = 7;
        er_follow.pic_info_fields.bits.error_resilient_mode = 1;
        er_follow.ref_frame_map[0] = 400;
        for (unsigned i = 0; i < 7; ++i)
            er_follow.ref_frame_idx[i] = 0;
        translate(er_follow, *toh, out);
        std::vector<FrameHeader> erh;
        for (const auto& o : obus(out.bytes))
            if (o.type == 6)
                erh.push_back(frame_header_full(o, true, 8));
        bool all_five = erh.size() == 1 && erh[0].order_hint == 9;
        for (unsigned i = 0; all_five && i < kSlots; ++i)
            all_five = all_five && erh[0].ref_order_hints[i] == 5;
        check(all_five, "promoted hidden KEY_FRAME refreshes all 8 order_hint slots (effective_resets)");

        auto h = params(402, false, 12);
        h.seq_info_fields.fields.enable_order_hint = 1;
        h.order_hint_bits_minus_1 = 7;
        h.pic_info_fields.bits.show_frame = 0;
        h.pic_info_fields.bits.showable_frame = 1;
        h.pic_info_fields.bits.error_resilient_mode = 0;
        h.primary_ref_frame = 2;
        h.ref_frame_map[0] = 400;
        h.ref_frame_map[1] = 401;
        for (unsigned i = 0; i < 7; ++i)
            h.ref_frame_idx[i] = i % 2;
        translate(h, *toh, out);
        check(!out.hidden, "order_hint+non-ER hidden frame promoted non-hidden");
        std::vector<FrameHeader> headers;
        for (const auto& o : obus(out.bytes))
            if (o.type == 6)
                headers.push_back(frame_header_full(o, true, 8));
        check(headers.size() == 1 && headers[0].frame_type == 1 && headers[0].show_frame
                && !headers[0].error_resilient && headers[0].order_hint == 12
                && headers[0].primary_ref_frame == 2 && headers[0].refresh == 0x04,
            "order_hint+non-ER promoted header preserves order_hint, primary_ref_frame=2, refresh=0x04");
    }

    // 8. Fill all 8 slots, place a hidden INTER_FRAME into pending_, and verify
    //    the install replay stays hidden (show_frame=0) while the client's
    //    hidden target is promoted (show_frame=1) with distinct non-zero refreshes.
    {
        auto ti = iris::codec::make_av1_dpb(VAProfileAV1Profile0, false, true);
        auto k = params(500, true, 0);
        for (unsigned i = 0; i < kSlots; ++i)
            k.ref_frame_map[i] = VA_INVALID_SURFACE;
        translate(k, *ti, out);
        for (unsigned frame = 2; frame <= 8; ++frame) {
            auto p = params(500 + frame - 1, false, frame - 1);
            for (unsigned i = 0; i < kSlots; ++i)
                p.ref_frame_map[i] = i < frame - 1 ? static_cast<VASurfaceID>(500 + i)
                    : VA_INVALID_SURFACE;
            for (unsigned i = 0; i < 7; ++i)
                p.ref_frame_idx[i] = 0;
            translate(p, *ti, out);
        }
        auto pending_hidden = params(508, false, 8);
        pending_hidden.pic_info_fields.bits.show_frame = 0;
        pending_hidden.pic_info_fields.bits.showable_frame = 1;
        for (unsigned i = 0; i < kSlots; ++i)
            pending_hidden.ref_frame_map[i] = 500 + i;
        translate(pending_hidden, *ti, out);

        auto hidden_install = params(509, false, 9);
        hidden_install.pic_info_fields.bits.show_frame = 0;
        for (unsigned i = 0; i < kSlots; ++i)
            hidden_install.ref_frame_map[i] = 500 + i;
        hidden_install.ref_frame_map[1] = VA_INVALID_SURFACE;
        hidden_install.ref_frame_map[7] = 508;
        for (unsigned i = 0; i < 7; ++i)
            hidden_install.ref_frame_idx[i] = 7;
        translate(hidden_install, *ti, out);
        check(out.completions == 2, "force_shown install unit still declares two completions");
        check(!out.hidden, "force_shown install target is marked non-hidden");
        std::vector<FrameHeader> headers;
        for (const auto& o : obus(out.bytes))
            if (o.type == 6)
                headers.push_back(frame_header_full(o));
        check(headers.size() == 2, "force_shown install unit emits two frames");
        if (headers.size() == 2) {
            check(headers[0].frame_type == 1 && !headers[0].show_frame
                    && !headers[0].showable_frame && headers[0].refresh == 0x02,
                "internal install replay of pending hidden INTER frame stays hidden with refresh=0x02");
            check(headers[1].frame_type == 1 && headers[1].show_frame
                    && headers[1].refresh == 0x80,
                "promoted client target frame sets show_frame=1 with refresh=0x80");
        }
    }
}

void test_force_shown_env_option()
{
    const char* prev = std::getenv("V4L2_VA_AV1_FORCE_SHOWN");
    const bool had_prev = prev != nullptr;
    const std::string saved = had_prev ? prev : "";

    unsetenv("V4L2_VA_AV1_FORCE_SHOWN");
    check(!iris::Options::from_environment().av1_force_shown, "unset V4L2_VA_AV1_FORCE_SHOWN disables");

    setenv("V4L2_VA_AV1_FORCE_SHOWN", "", 1);
    check(!iris::Options::from_environment().av1_force_shown, "empty V4L2_VA_AV1_FORCE_SHOWN disables");

    setenv("V4L2_VA_AV1_FORCE_SHOWN", "0", 1);
    check(!iris::Options::from_environment().av1_force_shown, "V4L2_VA_AV1_FORCE_SHOWN=0 disables");

    setenv("V4L2_VA_AV1_FORCE_SHOWN", "1", 1);
    check(iris::Options::from_environment().av1_force_shown, "V4L2_VA_AV1_FORCE_SHOWN=1 enables");

    if (had_prev)
        setenv("V4L2_VA_AV1_FORCE_SHOWN", saved.c_str(), 1);
    else
        unsetenv("V4L2_VA_AV1_FORCE_SHOWN");
}

int main()
{
    try {
        test_split_tile_parameters();
        test_no_hold();
        test_slot_exhaustion_and_install();
        test_install_resolves_references_to_pending_surface();
        test_client_hidden_frame();
        test_hidden_install_target_stays_hidden();
        test_force_shown_promotes_client_hidden_frames();
        test_force_shown_env_option();
        test_sequence_restart_clears_slots();
        test_flush_has_no_tail();
        test_rejects_tiles_outside_the_data();
        test_rejects_reference_index_outside_the_map();
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
    if (failures) {
        std::cerr << failures << " AV1 DPB check(s) failed\n";
        return 1;
    }
    std::cout << "PASS AV1 internal-DPB translator (no hold, install, hidden, restart, EOS)\n";
    return 0;
}
