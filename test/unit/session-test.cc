// SPDX-License-Identifier: MIT
//
// Scripted sequences against the FakeDevice. Every case asserts an
// invariant from docs/architecture.md §10 or an ordering fact from §4.

#include "fake_device.h"

#include "../../src/iris/session.h"
#include "../../src/util/error.h"
#include "../../src/util/prime.h"

#include <cstdio>
#include <cstring>

extern "C" {
#include <sys/stat.h>
}
#include <string>
#include <vector>

using namespace iris;
using iris::test::FakeConfig;
using iris::test::FakeDevice;

namespace {

int failures = 0;

#define CHECK(condition)                                                                                       \
    do {                                                                                                       \
        if (!(condition)) {                                                                                    \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);                      \
            ++failures;                                                                                        \
        }                                                                                                      \
    } while (0)

#define CHECK_THROWS(expression, expected_status)                                                             \
    do {                                                                                                       \
        bool threw = false;                                                                                    \
        try {                                                                                                  \
            expression;                                                                                        \
        } catch (const Error& error) {                                                                         \
            threw = true;                                                                                      \
            if (error.status != (expected_status)) {                                                           \
                std::fprintf(stderr, "  FAIL %s:%d: wrong status %d (%s)\n", __FILE__, __LINE__,             \
                    error.status, error.what());                                                               \
                ++failures;                                                                                    \
            }                                                                                                  \
        }                                                                                                      \
        if (!threw) {                                                                                          \
            std::fprintf(stderr, "  FAIL %s:%d: expected throw\n", __FILE__, __LINE__);                      \
            ++failures;                                                                                        \
        }                                                                                                      \
    } while (0)

TargetPtr make_target() { return std::make_shared<Target>(); }

Options fast_options()
{
    Options options;
    options.sync_timeout_ms = 60;
    options.sync_timeout_overridden = true; // no 30 s cold start in tests
    options.trace = std::getenv("V4L2_VA_TRACE") != nullptr;
    return options;
}

SessionConfig config(unsigned surfaces = 16)
{
    SessionConfig c;
    c.codec_pixelformat = V4L2_PIX_FMT_H264;
    c.capture_fourcc = VA_FOURCC_NV12;
    c.width = 1920;
    c.height = 1080;
    c.surface_count = surfaces;
    // The VA layer sets this from the capability table; the scripted cases
    // exercise the session's own rules.
    c.import_allowed = true;
    return c;
}

struct Harness {
    FakeDevice* fake;
    std::unique_ptr<Session> session;
    std::unique_ptr<CopyEngine> copier;
    std::vector<uint8_t> au = std::vector<uint8_t>(4096, 0x42);

    explicit Harness(FakeConfig fc = {}, Options options = fast_options(), SessionConfig sc = config())
    {
        auto device = std::make_unique<FakeDevice>(fc);
        fake = device.get();
        copier = make_cpu_copy();
        session = std::make_unique<Session>(std::move(device), sc, options, copier.get(), Trace(options.trace));
    }
    void submit(const TargetPtr& target) { session->submit(au.data(), au.size(), target); }
};

bool log_has(const FakeDevice& fake, const char* needle)
{
    return fake.joined_log().find(needle) != std::string::npos;
}

size_t log_index(const FakeDevice& fake, const char* needle)
{
    const auto& log = fake.log();
    for (size_t i = 0; i < log.size(); ++i)
        if (log[i].find(needle) != std::string::npos)
            return i;
    return static_cast<size_t>(-1);
}

// --- bring-up ------------------------------------------------------------

void test_open_sequence()
{
    Harness h;
    const auto& fake = *h.fake;
    // §4: OUTPUT S_FMT, display-delay controls, REQBUFS, STREAMON before any
    // CAPTURE call; CAPTURE only after SOURCE_CHANGE.
    CHECK(log_index(fake, "S_FMT OUTPUT") < log_index(fake, "S_CTRL DISPLAY_DELAY"));
    CHECK(log_index(fake, "S_CTRL DISPLAY_DELAY_ENABLE") < log_index(fake, "STREAMON OUTPUT"));
    CHECK(!log_has(fake, "S_FMT CAPTURE"));
    CHECK(h.session->mode() == SessionMode::DecodeOrder);
    CHECK(h.session->state() == SessionState::Configured);

    auto t = make_target();
    h.submit(t);
    CHECK(log_index(fake, "QBUF OUTPUT 0") < log_index(fake, "EVENT SOURCE_CHANGE"));
    CHECK(log_index(fake, "EVENT SOURCE_CHANGE") < log_index(fake, "G_FMT CAPTURE"));
    CHECK(log_index(fake, "G_FMT CAPTURE") < log_index(fake, "REQBUFS CAPTURE"));
    CHECK(log_index(fake, "REQBUFS CAPTURE") < log_index(fake, "STREAMON CAPTURE"));
    // The driver's own format is the one the firmware will decode at; the
    // session must not second-guess it with an S_FMT when it already matches
    // (docs/architecture.md §4: the DRC resume publishes the geometry the
    // driver derived from the bitstream).
    CHECK(!log_has(fake, "S_FMT CAPTURE"));
    CHECK(h.session->state() == SessionState::Streaming);
    // Pool: 16 surfaces + 4 headroom, above the firmware minimum plus the
    // Direct headroom (4 + 8).
    CHECK(fake.capture_allocated() == 20);
    CHECK(h.session->visible().width == 1920 && h.session->visible().height == 1080);
}

void test_display_order_fallback()
{
    FakeConfig fc;
    fc.decode_order_control = false;
    Harness h(fc);
    CHECK(h.session->mode() == SessionMode::DisplayOrder);
    CHECK(!log_has(*h.fake, "S_CTRL"));
}

void test_pool_sizing_respects_kernel_max()
{
    FakeConfig fc;
    fc.capture_max = 32;
    Harness h(fc, fast_options(), config(40)); // wants 44
    auto t = make_target();
    h.submit(t);
    CHECK(h.fake->capture_allocated() == 32);
    CHECK(h.session->state() == SessionState::Streaming);
}

void test_pool_sizing_respects_memory_budget()
{
    // 7680x4320 NV12: 49766400 bytes per CAPTURE frame. A fixed 32-frame pool
    // would ask the device for 1.5 GiB and STREAMON fails with ENOMEM; the
    // 384 MiB budget grants eight frames, which is what the target decodes.
    FakeConfig fc;
    fc.coded_width = 7680;
    fc.coded_height = 4320;
    fc.visible_width = 7680;
    fc.visible_height = 4320;
    fc.stride = 7680;
    fc.firmware_min_capture = 7;
    Harness h(fc, fast_options(), config(16)); // wants 32
    auto t = make_target();
    h.submit(t);
    CHECK(h.fake->capture_allocated() == 8);
    CHECK(h.session->state() == SessionState::Streaming);
}

void test_direct_publish_needs_headroom_over_the_firmware_minimum()
{
    // Direct pins one CAPTURE frame per decoded picture the client holds. The
    // 8K budget pool is the firmware minimum plus one, so a client whose
    // consumer lags can pin every slot while AUs are still queued; the policy
    // must fall back to Copy there.
    FakeConfig fc;
    fc.coded_width = 7680;
    fc.coded_height = 4320;
    fc.visible_width = 7680;
    fc.visible_height = 4320;
    fc.stride = 7680;
    fc.firmware_min_capture = 7;
    Harness h(fc, fast_options(), config(16));
    // No pool yet: the policy has no size to judge and Direct is offered.
    CHECK(h.session->can_publish_direct());
    auto t = make_target();
    h.submit(t);
    CHECK(h.fake->capture_allocated() == 8);
    CHECK(!h.session->can_publish_direct());
}

void test_direct_publish_falls_back_when_live_headroom_is_exhausted()
{
    // A 1080p undeclared pool (21 slots, firmware_min=4) passes the static
    // headroom check, but once the client pins 17 Direct frames only the four
    // firmware-minimum slots remain. Direct must pause so the next picture
    // falls back to Copy and keeps the CAPTURE queue above firmware_min, then
    // resume as soon as a pinned frame is released.
    FakeConfig fc;
    fc.firmware_min_capture = 4;
    Harness h(fc, fast_options(), config(0));

    std::vector<TargetPtr> pinned;
    for (unsigned i = 0; i < 17; ++i) {
        CHECK(h.session->can_publish_direct());
        auto t = make_target();
        h.submit(t);
        h.session->wait(t);
        CHECK(t->completed && t->frame);
        pinned.push_back(t);
    }
    CHECK(h.fake->capture_allocated() == 21);
    CHECK(h.session->capture_held() == 17);
    CHECK(!h.session->can_publish_direct());

    // Publishing the next picture as Copy completes without consuming the
    // reserved firmware-minimum CAPTURE slots, and finish() drains cleanly.
    Layout layout = stable_layout(VA_FOURCC_NV12, 1920, 1080);
    const int fd = memfd_create("stable-fallback", 0);
    CHECK(fd >= 0 && ftruncate(fd, layout.size) == 0);
    StableBuffer stable(fd, layout.size, MemoryOrigin::DmaHeap, layout);
    auto copy_target = make_target();
    copy_target->publish = Publish::Copy;
    copy_target->destination = &stable;
    h.submit(copy_target);
    h.session->wait(copy_target);
    CHECK(copy_target->completed && !copy_target->frame);
    h.session->service();
    CHECK(h.session->capture_queued() >= 4);

    // Releasing one pinned surface restores live headroom for Direct.
    pinned.pop_back();
    CHECK(h.session->can_publish_direct());

    // Re-pin the 17th slot so finish() drains at the exact reserve floor
    // (held=17, queued=4, !can_publish_direct()).
    auto repinned = make_target();
    h.submit(repinned);
    h.session->wait(repinned);
    CHECK(repinned->completed && repinned->frame);
    pinned.push_back(repinned);
    CHECK(h.session->capture_held() == 17);
    CHECK(!h.session->can_publish_direct());

    h.session->finish();
    CHECK(h.session->state() == SessionState::Finished);
    CHECK(h.session->stats().drains == 1);
}

void test_direct_publish_counts_pending_direct_targets()
{
    // Pending Direct pictures have not completed yet, but each will pin a
    // CAPTURE slot on completion; a burst of rapid submits must not overcommit
    // past the firmware-minimum reserve.
    FakeConfig fc;
    fc.firmware_min_capture = 4;
    Harness h(fc, fast_options(), config(0));

    // Pin 16 completed Direct frames (pool=21, reserve=4 -> 1 slot left).
    std::vector<TargetPtr> pinned;
    for (unsigned i = 0; i < 16; ++i) {
        CHECK(h.session->can_publish_direct());
        auto t = make_target();
        h.submit(t);
        h.session->wait(t);
        pinned.push_back(t);
    }
    CHECK(h.fake->capture_allocated() == 21);
    CHECK(h.session->capture_held() == 16);
    CHECK(h.session->can_publish_direct());

    // An in-flight Copy picture releases its slot at completion and must not
    // count against live Direct headroom.
    Layout layout = stable_layout(VA_FOURCC_NV12, 1920, 1080);
    const int fd = memfd_create("stable-inflight-copy", 0);
    CHECK(fd >= 0 && ftruncate(fd, layout.size) == 0);
    StableBuffer stable(fd, layout.size, MemoryOrigin::DmaHeap, layout);
    auto pending_copy = make_target();
    pending_copy->publish = Publish::Copy;
    pending_copy->destination = &stable;
    h.submit(pending_copy);
    CHECK(pending_copy->pending);
    CHECK(h.session->can_publish_direct());
    h.session->wait(pending_copy);
    CHECK(pending_copy->completed && !pending_copy->frame);

    // Submitting one more Direct picture leaves it pending in flight (not yet
    // waited); committed = 16 held + 1 pending = 17, so the next picture must
    // fall back to Copy immediately.
    auto pending_direct = make_target();
    h.submit(pending_direct);
    CHECK(pending_direct->pending);
    CHECK(!h.session->can_publish_direct());

    // Releasing the pending Direct target before completion restores headroom.
    h.session->release(pending_direct);
    CHECK(h.session->can_publish_direct());

    // Re-submitting and waiting pins the 17th slot and pauses Direct again.
    auto pinned_last = make_target();
    h.submit(pinned_last);
    h.session->wait(pinned_last);
    pinned.push_back(pinned_last);
    CHECK(!h.session->can_publish_direct());
}

void test_direct_publish_reserves_one_slot_when_firmware_min_is_absent()
{
    // When V4L2_CID_MIN_BUFFERS_FOR_CAPTURE is absent (0), reserve floors at 1
    // so STOP still has a CAPTURE slot for LAST.
    FakeConfig fc;
    fc.firmware_min_capture = 0;
    Harness h(fc, fast_options(), config(8));
    CHECK(h.session->can_publish_direct()); // count == 0 before configure
    std::vector<TargetPtr> pinned;
    for (unsigned i = 0; i < 11; ++i) {
        CHECK(h.session->can_publish_direct());
        auto t = make_target();
        h.submit(t);
        h.session->wait(t);
        pinned.push_back(t);
    }
    CHECK(h.fake->capture_allocated() == 12);
    CHECK(!h.session->can_publish_direct());
}

void test_pool_sizing_keeps_small_geometry_at_the_client_count()
{
    // 1920x1088 NV12 is 3 MiB per frame, so the 384 MiB budget is far above
    // any count this geometry asks for; the pool follows the client's 16
    // surfaces plus 4 headroom rather than a fixed floor.
    Harness h({}, fast_options(), config(16));
    auto t = make_target();
    h.submit(t);
    CHECK(h.fake->capture_allocated() == 20);
    CHECK(h.session->state() == SessionState::Streaming);
}

void test_pool_sizing_reserves_firmware_minimum_above_client_surfaces()
{
    // When firmware_min exceeds the 4-slot default margin (e.g. H.264/HEVC on
    // Iris with firmware_min=10..15), pool sizing adds max(4, firmware_min)
    // above the client's surfaces so Direct stays zero-copy while still
    // reserving firmware_min slots for the decoder and STOP/LAST.
    FakeConfig fc;
    fc.firmware_min_capture = 10;
    Harness h(fc, fast_options(), config(0)); // undeclared -> 17 + 10 = 27
    std::vector<TargetPtr> pinned;
    for (unsigned i = 0; i < 17; ++i) {
        CHECK(h.session->can_publish_direct());
        auto t = make_target();
        h.submit(t);
        h.session->wait(t);
        CHECK(t->completed && t->frame);
        pinned.push_back(t);
    }
    CHECK(h.fake->capture_allocated() == 27);
    CHECK(h.session->capture_held() == 17);
    CHECK(h.session->capture_queued() == 10);
    CHECK(!h.session->can_publish_direct());
    h.session->finish();
    CHECK(h.session->state() == SessionState::Finished);
    CHECK(h.session->stats().drains == 1);
}

void test_pool_sizing_floors_at_the_firmware_minimum_plus_headroom()
{
    // A client that declares fewer surfaces than the firmware needs still
    // gets a pool a Direct target can live in: the firmware minimum plus the
    // eight-picture headroom.
    FakeConfig fc;
    fc.firmware_min_capture = 9;
    Harness h(fc, fast_options(), config(1)); // wants 5
    auto t = make_target();
    h.submit(t);
    CHECK(h.fake->capture_allocated() == 17);
    CHECK(h.session->can_publish_direct());
    CHECK(h.session->state() == SessionState::Streaming);
}

// --- ownership -----------------------------------------------------------

void test_direct_publish_holds_slot_until_release()
{
    Harness h;
    auto t = make_target();
    h.submit(t);
    h.session->wait(t);
    CHECK(t->completed && !t->error && !t->pending);
    CHECK(t->frame != nullptr);
    // Invariant 2: a held slot is never queued. 20 slots, one held.
    CHECK(h.session->capture_held() == 1);
    CHECK(h.session->capture_queued() + h.session->capture_held() == 20);
    h.session->release(t);
    h.session->service();
    CHECK(h.session->capture_held() == 0);
    CHECK(h.session->capture_queued() == 20);
}

void test_copy_publish_releases_slot_immediately()
{
    Harness h;
    Layout layout = stable_layout(VA_FOURCC_NV12, 1920, 1080);
    // The CPU engine needs a real DMA-BUF-like fd; a memfd stands in.
    const int fd = memfd_create("stable", 0);
    CHECK(fd >= 0 && ftruncate(fd, layout.size) == 0);
    StableBuffer stable(fd, layout.size, MemoryOrigin::DmaHeap, layout);
    auto t = make_target();
    t->publish = Publish::Copy;
    t->destination = &stable;
    h.submit(t);
    h.session->wait(t);
    CHECK(t->completed && !t->frame);
    CHECK(h.session->capture_held() == 0);
    h.session->service();
    // Copy frees its slot at the completion.
    CHECK(h.session->capture_queued() == 20);
}

void test_late_completion_after_release_is_dropped()
{
    // Invariant 1: a released target's token must never be published.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target(), b = make_target();
    h.submit(a);
    // Bring-up consumed the first AU; b is queued and not yet completed.
    h.fake->tick(1); // completes a
    h.session->service();
    h.submit(b);
    h.session->release(b); // client moved on before completion
    h.fake->tick(1); // firmware still completes b's token
    h.session->service();
    CHECK(!b->completed && !b->pending && b->frame == nullptr);
    CHECK(h.session->stats().drops == 1);
    CHECK(h.session->capture_held() == 1); // only a
}

void test_reuse_pending_target_invalidates_old_token()
{
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    auto t = make_target();
    h.submit(t); // token 2, pending
    h.submit(t); // reused before completion: token 3
    CHECK(t->pending && t->token == 3);
    h.fake->tick(2);
    h.session->service();
    CHECK(t->completed && t->frame != nullptr);
    CHECK(h.session->stats().drops == 1); // token 2 dropped
}

// --- error paths ---------------------------------------------------------

void test_firmware_error_marker_is_never_published()
{
    // Invariant 8.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    h.fake->inject_error_markers(1);
    auto b = make_target();
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(b->completed && !b->error);
    CHECK(h.session->stats().errors == 1);
    CHECK(h.session->stats().completed == 2);
    h.session->service();
    // The marker's slot went back to the firmware, less the reserved one.
    CHECK(h.session->capture_queued() + h.session->capture_held() == 20);
}

void test_output_error_fails_target()
{
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    h.fake->inject_output_errors(1);
    auto b = make_target();
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(!b->pending && b->error);
    CHECK_THROWS(h.session->wait(b), VA_STATUS_ERROR_DECODING_ERROR);
}

void test_timestamped_corrupt_completion_fails_target_at_once()
{
    // With packaging/kernel/0004-* an error completion keeps its timestamp,
    // so the failed picture is named and its surface fails on the spot. The
    // stock behavior — no token, wait for the drain — is covered by
    // test_firmware_error_marker_is_never_published. A rejected picture
    // carries a picture-type bit (the truncated HEVC in TEST-RESULTS came
    // back as 0x4049, ERROR|KEYFRAME); that bit is what separates it from
    // the invisible half of a VP9 alt-ref superframe.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    CHECK(a->completed && !a->error);
    h.fake->inject_timestamped_errors(1, V4L2_BUF_FLAG_KEYFRAME);
    auto b = make_target();
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(!b->pending && b->error);
    CHECK(h.session->stats().errors == 1);
    // Invariant 18, the other direction: a corrupt shown picture is failed,
    // never published as a hidden one, so `completed` does not move.
    CHECK(h.session->stats().completed == 1);
    // The target is failed before any drain: a wait reports the decode error,
    // not a timeout, and no STOP was needed to get there.
    CHECK_THROWS(h.session->wait(b), VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(!log_has(*h.fake, "DECODER_CMD STOP"));
}

void test_timestamped_hidden_picture_is_published_not_failed()
{
    // An AV1 alt-ref is a decoded picture the stream never shows. It carries
    // the ERROR flag, no picture-type bit and no payload. On a kernel with
    // 0004 it also carries its timestamp, and it must still be published
    // rather than failed.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    h.fake->inject_timestamped_errors(1);
    auto b = make_target();
    b->hidden = true;
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(b->completed && !b->error);
    CHECK(h.session->stats().errors == 0);
}

void test_noshow_completion_never_lands_on_a_shown_surface()
{
    // Invariant 18, in the direction the hidden-picture case does not cover:
    // a NOSHOW completion that names a shown picture must fail that picture.
    // Its token comes from the error-timestamp patch, its shape (ERROR, no
    // picture-type bit, no payload) says alt-ref, and the target was
    // submitted with one completion and no invisible half to explain the
    // extra one. Publishing it would put a decoded-but-never-shown frame on
    // the surface the client asked to display.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    CHECK(a->completed && !a->error);
    h.fake->inject_timestamped_errors(1);
    auto b = make_target();
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(!b->completed && b->error);
    CHECK(h.session->stats().errors == 1);
    CHECK(h.session->stats().completed == 1);
    CHECK_THROWS(h.session->wait(b), VA_STATUS_ERROR_DECODING_ERROR);
}

void test_vp9_altref_superframe_is_one_picture()
{
    // A VP9 alt-ref access unit is one VA picture that the firmware decodes
    // as two: an invisible frame that completes with the ERROR flag, no
    // picture-type bit and no payload, then the visible frame under the same
    // token. On a kernel with 0004 the invisible completion carries its
    // timestamp, so it looks exactly like a named corrupt picture unless the
    // shape says otherwise. It must not fail the target: the pixels arrive
    // on the second completion, and dropping the target turns the real frame
    // into a misplaced drop.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    CHECK(a->completed && !a->error);
    h.fake->inject_altref_superframe();
    auto b = make_target();
    b->completions = 2;
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(b->completed && !b->error);
    CHECK(h.session->stats().errors == 0);
    CHECK(h.session->stats().drops == 0);
}

void test_install_hidden_frame_needs_no_extra_target()
{
    // An AV1 hidden reference-installation frame lives in the same temporal
    // unit as the shown frame and has no client surface of its own. The
    // firmware returns its NOSHOW completion first (ERROR flag, no picture
    // type, no payload, same token), then the shown frame with pixels. The
    // AccessUnit declares completions=2, so the Import window lends the same
    // client buffer twice and the session consumes the first completion as
    // "invisible" without a second Target. This is the userspace path that
    // may remove the need for kernel 0005.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    CHECK(a->completed && !a->error);

    h.fake->inject_altref_superframe(); // same two-completion shape
    auto b = make_target();
    b->completions = 2;
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(b->completed && !b->error);
    CHECK(h.session->stats().errors == 0);
    CHECK(h.session->stats().drops == 0);
    CHECK(h.session->stats().misplaced == 0);
}

void test_hidden_install_unit_publishes_its_client_half()
{
    // A client show_frame=0 picture can be the shown half of a hidden install
    // unit. The firmware returns two identical NOSHOW completions under one
    // token: the internal install frame and the client's hidden picture. Only
    // the first may be consumed as invisible; the second must complete the
    // client's target, or it waits forever. Marking the target shown makes
    // both halves invisible (the 5ad34a9 DRC regression).
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    CHECK(a->completed && !a->error);

    // The observed target shape: a hidden install unit whose client shown
    // half is itself show_frame=0, so both completions are NOSHOW.
    h.fake->inject_hidden_install_unit();
    auto b = make_target();
    b->completions = 2;
    b->hidden = true;
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(b->completed && !b->error);
    CHECK(h.session->stats().errors == 0);
    CHECK(h.session->stats().drops == 0);
    CHECK(h.session->stats().misplaced == 0);

    // A two-completion unit with a shown client half still publishes its
    // second half normally; the counter must not turn that into a hidden
    // publication.
    h.fake->inject_altref_superframe();
    auto c = make_target();
    c->completions = 2;
    h.submit(c);
    h.fake->tick(1);
    h.session->service();
    CHECK(c->completed && !c->error);
    CHECK(h.session->stats().errors == 0);
}

void test_released_install_completions_are_not_errors()
{
    // FFmpeg's null-output VA path recycles a surface before its picture has
    // completed. Releasing that target leaves two orphaned completions for a
    // hidden install unit: the invisible NOSHOW half never carried pixels or
    // failed the decode, so it is consumed as invisible; the visible half is
    // the one drop for the abandoned picture. Only a real error marker may
    // raise the error count.
    {
        Harness h;
        h.fake->set_auto_tick(false);
        auto a = make_target();
        h.submit(a);
        h.fake->tick(1);
        h.session->service();
        h.fake->inject_altref_superframe();
        auto b = make_target();
        b->completions = 2;
        h.submit(b);
        h.session->release(b);
        h.fake->tick(1);
        h.session->service();
        CHECK(h.session->stats().errors == 0);
        CHECK(h.session->stats().drops == 1); // one abandoned picture
    }
    {
        Harness h;
        h.fake->set_auto_tick(false);
        auto a = make_target();
        h.submit(a);
        h.fake->tick(1);
        h.session->service();
        h.fake->inject_altref_superframe();
        auto b = make_target();
        b->completions = 2;
        h.submit(b);
        h.fake->tick(1);
        h.session->wait(b);
        CHECK(b->completed && !b->error);
        h.session->release(b);
        CHECK(h.session->stats().errors == 0);
        CHECK(h.session->stats().drops == 0);
    }
}

void test_released_hidden_install_unit_is_not_an_error()
{
    // A hidden install unit whose client half is also show_frame=0 returns two
    // identical NOSHOW completions under one token. Releasing the target before
    // either returns leaves both halves orphaned: neither is a decode failure,
    // and an Import buffer is still lent for each, so the session must consume
    // both without an error, a misplacement or a wait on a target that is gone.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    CHECK(a->completed && !a->error);

    h.fake->inject_hidden_install_unit();
    auto b = make_target();
    b->completions = 2;
    b->hidden = true;
    h.submit(b);
    h.session->release(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(h.session->stats().errors == 0);
    CHECK(h.session->stats().misplaced == 0);
    CHECK(!b->completed);
    CHECK(!b->error);
    // Both halves have the NOSHOW shape, so both take the invisible branch
    // and stats().drops stays 0. A visible payload completion would report
    // the one drop in the branch below; with two NOSHOW halves there are no
    // pixels to abandon. The load-bearing invariant here is that an
    // abandoned picture never becomes a decode error.
    CHECK(h.session->stats().drops == 0);
}

void test_eio_fails_session_and_all_pending()
{
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    auto b = make_target(), c = make_target();
    h.submit(b);
    h.submit(c);
    h.fake->inject_capture_eio();
    CHECK_THROWS(h.session->wait(b), VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(h.session->state() == SessionState::Failed);
    CHECK(b->error && c->error && !b->pending && !c->pending);
    auto d = make_target();
    CHECK_THROWS(h.submit(d), VA_STATUS_ERROR_DECODING_ERROR);
}

// --- timeouts and drains ---------------------------------------------------

void test_decode_order_timeout_is_terminal()
{
    Harness h;
    auto a = make_target();
    h.submit(a);
    h.session->wait(a);
    h.fake->stall(true);
    auto b = make_target();
    h.submit(b);
    CHECK_THROWS(h.session->wait(b), VA_STATUS_ERROR_TIMEDOUT);
    CHECK(!log_has(*h.fake, "DECODER_CMD STOP")); // no drain in decode order
    CHECK(b->error && !b->pending);
    // The token was invalidated: a late completion is dropped.
    h.fake->stall(false);
    h.fake->tick(1);
    h.session->service();
    CHECK(h.session->stats().drops == 1);
    CHECK(h.session->state() == SessionState::Streaming);
}

void test_display_order_timeout_drains_then_recovers()
{
    FakeConfig fc;
    fc.decode_order_control = false;
    fc.display_order_reorder = true;
    fc.reorder_depth = 2;
    Harness h(fc);
    auto a = make_target();
    h.submit(a);
    // With a reorder depth of 2 and no further input, a is withheld; the
    // sync timeout must STOP, see LAST, START, and a completes.
    h.session->wait(a);
    CHECK(a->completed && !a->error);
    CHECK(h.session->stats().drains == 1);
    CHECK(log_index(*h.fake, "DECODER_CMD STOP") < log_index(*h.fake, "DECODER_CMD START"));
    CHECK(h.session->state() == SessionState::Streaming);
    // Decoding continues after the restart.
    auto b = make_target(), c = make_target(), d = make_target();
    h.submit(b);
    h.submit(c);
    h.submit(d);
    h.session->wait(b);
    CHECK(b->completed);
}

void test_start_ebusy_is_retried()
{
    FakeConfig fc;
    fc.decode_order_control = false;
    fc.display_order_reorder = true;
    Harness h(fc);
    h.fake->inject_start_busy(3);
    auto a = make_target();
    h.submit(a);
    h.session->wait(a);
    CHECK(a->completed);
    CHECK(h.session->state() == SessionState::Streaming);
    int busy = 0;
    for (const auto& line : h.fake->log())
        if (line.find("START (EBUSY)") != std::string::npos)
            ++busy;
    CHECK(busy == 3);
}

void test_finish_drains_and_refuses_submit()
{
    Harness h;
    auto a = make_target(), b = make_target();
    h.submit(a);
    h.submit(b);
    h.session->finish();
    CHECK(h.session->state() == SessionState::Finished);
    CHECK(log_has(*h.fake, "DECODER_CMD STOP"));
    CHECK(!b->pending);
    auto c = make_target();
    CHECK_THROWS(h.submit(c), VA_STATUS_ERROR_OPERATION_FAILED);
}

void test_drain_survives_a_client_that_pins_every_slot()
{
    // Reproduces FFmpeg at 1080p: no declared surfaces (sized as 17),
    // firmware_min=7 -> pool=17+7=24 so Direct clients pinning up to 17
    // frames still leave firmware_min slots queued for STOP/LAST.
    FakeConfig fc;
    fc.firmware_min_capture = 7;
    Harness h(fc, fast_options(), config(0));
    h.submit(make_target());
    const unsigned pool = h.fake->capture_allocated();
    CHECK(pool == 24);

    std::vector<TargetPtr> pinned;
    for (unsigned i = 0; i + 1 < pool; ++i) {
        auto t = make_target();
        h.submit(t);
        h.session->wait(t);
        CHECK(t->completed);
        pinned.push_back(t);
        CHECK(h.session->capture_queued() >= 1);
    }
    h.session->finish();
    CHECK(h.session->state() == SessionState::Finished);
    CHECK(h.session->stats().drains == 1);
}

// --- resolution change -----------------------------------------------------

void test_resolution_change_rebuilds_capture()
{
    Harness h;
    auto a = make_target();
    h.submit(a);
    h.session->wait(a);
    h.session->release(a); // nothing held across the change
    h.fake->inject_resolution_change(1280, 720);
    auto b = make_target();
    h.submit(b);
    h.session->wait(b);
    CHECK(b->completed);
    CHECK(h.session->stats().reconfigures == 1);
    CHECK(h.session->width() == 1280 && h.session->height() == 720);
    const auto& fake = *h.fake;
    // SOURCE_CHANGE is the implicit drain, so the boundary LAST arrives with
    // the event and no decoder STOP follows: STREAMOFF CAPTURE -> REQBUFS 0 ->
    // S_FMT -> REQBUFS -> STREAMON. A STOP here would ask the firmware for a
    // second drain it never finishes, which is what stranded a real AV1
    // stream at its resolution change.
    CHECK(!log_has(fake, "DECODER_CMD STOP"));
    const size_t change = log_index(fake, "EVENT SOURCE_CHANGE");
    const size_t off = log_index(fake, "STREAMOFF CAPTURE");
    CHECK(change < off);
    CHECK(log_has(fake, "REQBUFS CAPTURE 0"));
    // OUTPUT was never stopped.
    CHECK(!log_has(fake, "STREAMOFF OUTPUT"));
    CHECK(h.session->state() == SessionState::Streaming);
}

void test_resolution_change_keeps_held_frames()
{
    // A Direct client still displaying an old-geometry frame must not lose
    // the session and must not have to release it first: the change is
    // usually triggered by that same client submitting the new-resolution
    // picture, so waiting for a release would wait on the caller. vb2 orphans
    // the old buffer, so the pool is rebuilt under the holder.
    Harness h;
    auto a = make_target();
    h.submit(a);
    h.session->wait(a); // a holds a slot
    h.fake->inject_resolution_change(1280, 720);
    auto b = make_target();
    h.submit(b);
    h.fake->tick(1); // firmware parses the new-resolution AU
    h.session->service(); // and the session sees SOURCE_CHANGE
    CHECK(h.session->state() == SessionState::Streaming);
    CHECK(b->pending); // its OUTPUT is still queued: not lost
    CHECK(a->frame != nullptr); // the held frame survived untouched
    h.session->wait(b);
    CHECK(b->completed && !b->error);
    CHECK(h.session->width() == 1280);
    h.session->release(a);
    CHECK(h.session->state() == SessionState::Streaming);
}

// --- misc ------------------------------------------------------------------

void test_au_larger_than_slot_is_rejected()
{
    Harness h;
    std::vector<uint8_t> huge(3u << 20, 0);
    auto t = make_target();
    CHECK_THROWS(h.session->submit(huge.data(), huge.size(), t), VA_STATUS_ERROR_NOT_ENOUGH_BUFFER);
}

void test_visible_rectangle_prefers_kernel_compose_when_sane()
{
    // The kernel reports the firmware crop through COMPOSE. A 1080-line
    // stream decodes into 1088 coded rows; the visible rectangle must be
    // 1080, and a nonsense compose (larger than coded) must not be trusted.
    FakeConfig fc;
    fc.coded_height = 1088;
    fc.visible_height = 1080;
    Harness h(fc);
    auto t = make_target();
    h.submit(t);
    CHECK(h.session->visible().height == 1080);
    CHECK(h.session->capture_layout().height == 1088);
    CHECK(h.session->height() == 1080);

    FakeConfig bad;
    bad.coded_height = 1088;
    bad.visible_height = 4000; // corrupt compose: exceeds coded size
    Harness g(bad, fast_options(), config());
    auto u = make_target();
    g.submit(u);
    CHECK(g.session->visible().height == 1080); // falls back to the client's geometry
}

void test_stable_layout()
{
    // iris_buffer.c: pitch to 128, luma rows to 32, chroma rows to 16,
    // total to 4 KiB. 720x405 -> 768 x 416 luma, 768 x 208 chroma.
    const Layout l = stable_layout(VA_FOURCC_NV12, 720, 405);
    CHECK(l.stride == 768);
    CHECK(l.storage_height == 416);
    CHECK(l.chroma_offset() == 768 * 416);
    CHECK(l.size == ((768 * 416 + 768 * 208 + 4095) & ~4095u));
    // 1080p: what the kernel reports as sizeimage for NV12.
    const Layout f = stable_layout(VA_FOURCC_NV12, 1920, 1080);
    CHECK(f.stride == 1920 && f.storage_height == 1088);
    CHECK(f.size == 1920 * 1088 + 1920 * 544);
    const Layout p = stable_layout(VA_FOURCC_P010, 1920, 1080);
    CHECK(p.stride == 3840);
    CHECK(p.storage_height == 1088);
}

// ---- Import publish (client-owned CAPTURE buffers) ----

// The session duplicates the client fd before queueing it, so identity is
// compared by the underlying object, not the descriptor number.
bool same_buffer(int a, int b)
{
    struct stat sa = {}, sb = {};
    return a >= 0 && b >= 0 && fstat(a, &sa) == 0 && fstat(b, &sb) == 0 && sa.st_ino == sb.st_ino;
}

struct ClientBuffer {
    int fd = -1;
    std::unique_ptr<StableBuffer> stable;
    explicit ClientBuffer(const Layout& layout)
    {
        fd = memfd_create("client", 0);
        CHECK(fd >= 0 && ftruncate(fd, layout.size) == 0);
        stable = std::make_unique<StableBuffer>(fd, layout.size, MemoryOrigin::DmaHeap, layout);
    }
};

Layout capture_layout_of(const FakeConfig& fc)
{
    Layout l = stable_layout(VA_FOURCC_NV12, fc.coded_width, fc.coded_height);
    return l;
}

void test_import_queues_client_buffer_per_picture()
{
    Harness h;
    const Layout layout = capture_layout_of({});
    ClientBuffer a(layout), b(layout);
    auto ta = make_target(), tb = make_target();
    ta->publish = tb->publish = Publish::Import;
    ta->destination = a.stable.get();
    tb->destination = b.stable.get();
    h.submit(ta);
    CHECK(h.session->capture_memory() == CaptureMemory::Import);
    CHECK(log_has(*h.fake, "REQBUFS CAPTURE 20 DMABUF"));
    CHECK(h.fake->capture_memory() == V4L2_MEMORY_DMABUF);
    // CAPTURE streams before the first picture's buffer goes in: the kernel
    // only clears the DRC boundary sub-state in iris_process_streamon_output,
    // and a CAPTURE QBUF that arrives first is completed as an empty LAST
    // instead of being handed to the firmware.
    CHECK(h.fake->joined_log().find("STREAMON CAPTURE") < h.fake->joined_log().find("QBUF CAPTURE DMABUF 0 fd="));
    h.session->wait(ta);
    CHECK(ta->completed && !ta->error && ta->frame == nullptr);
    CHECK(same_buffer(h.fake->capture_fd(0), a.fd));
    h.submit(tb);
    h.session->wait(tb);
    CHECK(tb->completed && !tb->error);
    CHECK(h.session->capture_held() == 0);
    // Only the picture in flight ever occupies a slot: nothing is
    // pre-queued and the firmware never has two buffers to choose from.
    CHECK(h.session->capture_queued() == 0);
    CHECK(h.session->stats().misplaced == 0);
    CHECK(h.session->supports_import());
    // Reusing a buffer picks the slot that already carries it.
    h.submit(ta);
    h.session->wait(ta);
    CHECK(same_buffer(h.fake->capture_fd(0), a.fd));
    CHECK(h.session->stats().misplaced == 0);
}

void test_import_released_target_completes_instead_of_dropping()
{
    // Chrome destroys a surface as soon as it has composited the frame, often
    // while the picture is still with the firmware. Under Import the client's
    // buffer is already in the firmware's hands and the backlog holds its own
    // duplicate of the fd, so the picture is delivered rather than lost: the
    // session keeps a copy of the target and publishes the completion. A
    // Chrome session read `completed=177 drops=541` because it counted these
    // as drops instead.
    Harness h;
    h.fake->set_auto_tick(false);
    const Layout layout = capture_layout_of({});
    auto t = make_target();
    t->publish = Publish::Import;
    {
        ClientBuffer a(layout);
        t->destination = a.stable.get();
        h.submit(t);
        CHECK(h.session->capture_queued() == 1);
        CHECK(same_buffer(h.fake->capture_fd(0), a.fd));
        // The client drops the surface and its buffer mid-flight. Nothing may
        // read that memory after this point: `destination` is a dangling
        // pointer from here on and the Import path must not touch it.
        h.session->release(t);
        CHECK(!t->pending);
    }
    h.fake->tick(1);
    h.session->service();
    CHECK(h.session->stats().drops == 0);
    CHECK(h.session->stats().completed == 1);
    CHECK(h.session->stats().errors == 0);
    CHECK(h.session->stats().misplaced == 0);
    CHECK(h.session->capture_queued() == 0);
    CHECK(h.session->capture_held() == 0);
    // The copy of the target dies with its token, so a second release of the
    // same (now reused) Target is a no-op rather than a second completion.
    h.session->release(t);
    CHECK(h.session->stats().completed == 1);
}

void test_import_released_superframe_completes_its_halves()
{
    // The released target may be a picture the firmware decodes as two (a
    // VP9 alt-ref superframe). Both halves were lent at submit, so the
    // retained target has to answer for both: dropping the first and
    // keeping the second, or the reverse, leaves a slot queued for a token
    // that no longer exists and stalls the next picture.
    Harness h;
    h.fake->set_auto_tick(false);
    const Layout layout = capture_layout_of({});
    auto t = make_target();
    t->publish = Publish::Import;
    t->completions = 2;
    h.fake->inject_altref_superframe();
    {
        ClientBuffer a(layout);
        t->destination = a.stable.get();
        h.submit(t);
        CHECK(h.session->capture_queued() == 2);
        CHECK(same_buffer(h.fake->capture_fd(0), a.fd));
        CHECK(same_buffer(h.fake->capture_fd(1), a.fd));
        // The surface, and with it the buffer, is gone before either half
        // returns.
        h.session->release(t);
        CHECK(!t->pending);
    }
    h.fake->tick(1);
    h.session->service();
    CHECK(h.session->stats().errors == 0);
    CHECK(h.session->stats().drops == 0);
    CHECK(h.session->stats().misplaced == 0);
    // The invisible half is consumed, not published; the client picture is
    // the second completion and the only one counted.
    CHECK(h.session->stats().completed == 1);
    CHECK(h.session->capture_queued() == 0);
    CHECK(h.session->capture_held() == 0);
}

void test_import_misplaced_completion_is_an_error()
{
    Harness h;
    h.fake->set_auto_tick(false);
    const Layout layout = capture_layout_of({});
    ClientBuffer a(layout), b(layout);
    auto ta = make_target(), tb = make_target();
    ta->publish = tb->publish = Publish::Import;
    ta->destination = a.stable.get();
    tb->destination = b.stable.get();
    h.submit(ta);
    h.submit(tb);
    // Lockstep: only the first picture's buffer is with the firmware.
    CHECK(h.session->capture_queued() == 1);
    CHECK(same_buffer(h.fake->capture_fd(0), a.fd));
    // The firmware finishes that buffer carrying the second AU's token: the
    // client's surface for b holds a's pixels. Never published.
    h.fake->inject_token_skew(1);
    h.fake->tick(1);
    CHECK_THROWS(h.session->wait(tb), VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(tb->error && !tb->pending);
    // The buffer's owner is compromised too: it holds foreign pixels.
    CHECK_THROWS(h.session->wait(ta), VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(ta->error && !ta->pending);
    CHECK(h.session->stats().misplaced == 1);
    CHECK(h.session->stats().errors == 2);
    CHECK(h.session->stats().completed == 0);
    CHECK(h.session->state() == SessionState::Streaming); // the session itself goes on
}

void test_import_rejected_on_display_order_kernel()
{
    FakeConfig fc;
    fc.decode_order_control = false;
    Harness h(fc);
    const Layout layout = capture_layout_of(fc);
    ClientBuffer a(layout);
    auto ta = make_target();
    ta->publish = Publish::Import;
    ta->destination = a.stable.get();
    CHECK(!h.session->supports_import());
    h.submit(ta);
    CHECK(h.session->capture_memory() == CaptureMemory::Mmap);
    CHECK(log_has(*h.fake, "REQBUFS CAPTURE 20") && !log_has(*h.fake, "DMABUF"));
    h.session->wait(ta);
    // Degraded to Copy: the pixels reached the client buffer anyway.
    CHECK(ta->completed && !ta->error && ta->publish == Publish::Copy && ta->frame == nullptr);
}

void test_import_rejected_for_an_unqualified_codec()
{
    Harness h;
    h.session->set_import_allowed_for_test(false);
    const Layout layout = capture_layout_of({});
    ClientBuffer a(layout);
    auto ta = make_target();
    ta->publish = Publish::Import;
    ta->destination = a.stable.get();
    CHECK(!h.session->supports_import());
    h.submit(ta);
    CHECK(h.session->capture_memory() == CaptureMemory::Mmap);
    h.session->wait(ta);
    CHECK(ta->completed && ta->publish == Publish::Copy);
}

void test_import_rejected_on_layout_mismatch()
{
    Harness h;
    Layout wrong = capture_layout_of({});
    wrong.stride += 128; // a client whose pitch the firmware cannot write
    wrong.size = wrong.stride * (wrong.storage_height + wrong.storage_height / 2);
    ClientBuffer a(wrong);
    auto ta = make_target();
    ta->publish = Publish::Import;
    ta->destination = a.stable.get();
    h.submit(ta);
    CHECK(h.session->capture_memory() == CaptureMemory::Mmap);
    CHECK(!h.session->supports_import());
    h.session->wait(ta);
    CHECK(ta->completed && ta->publish == Publish::Copy);

    // Off-row-grid chroma (freedreno 1080p page-aligned GBM) and non-zero luma
    // offset must also reject Import and fall back to Copy.
    {
        Harness h2;
        Layout skewed = capture_layout_of({});
        skewed.height = 1080;
        skewed.storage_height = 1081;
        skewed.chroma_skew = 1152;
        skewed.size = skewed.chroma_offset() + skewed.stride * 540;
        ClientBuffer b(skewed);
        auto tb = make_target();
        tb->publish = Publish::Import;
        tb->destination = b.stable.get();
        h2.submit(tb);
        CHECK(h2.session->capture_memory() == CaptureMemory::Mmap);
        CHECK(!h2.session->supports_import());
        h2.session->wait(tb);
        CHECK(tb->completed && tb->publish == Publish::Copy);
    }
    {
        Harness h3;
        Layout shifted = capture_layout_of({});
        shifted.data_offset = 4096;
        shifted.size += 4096;
        ClientBuffer c(shifted);
        auto tc = make_target();
        tc->publish = Publish::Import;
        tc->destination = c.stable.get();
        h3.submit(tc);
        CHECK(h3.session->capture_memory() == CaptureMemory::Mmap);
        CHECK(!h3.session->supports_import());
        h3.session->wait(tc);
        CHECK(tc->completed && tc->publish == Publish::Copy);
    }
}

void test_import_drain_lends_scratch_for_last()
{
    Harness h;
    const Layout layout = capture_layout_of({});
    ClientBuffer a(layout);
    auto ta = make_target();
    ta->publish = Publish::Import;
    ta->destination = a.stable.get();
    h.submit(ta);
    h.session->wait(ta);
    h.session->finish();
    CHECK(h.session->state() == SessionState::Finished);
    CHECK(log_has(*h.fake, "DECODER_CMD STOP"));
    // LAST needed a buffer; the session lent one rather than a client's.
    const int last_fd = h.fake->capture_fd(0);
    CHECK(last_fd >= 0 && last_fd != a.fd);
}

void test_import_resolution_change_rebuilds_import_pool()
{
    Harness h;
    const Layout layout = capture_layout_of({});
    ClientBuffer a(layout);
    auto ta = make_target();
    ta->publish = Publish::Import;
    ta->destination = a.stable.get();
    h.submit(ta);
    h.session->wait(ta);
    h.fake->inject_resolution_change(1280, 720);
    FakeConfig small;
    small.coded_width = 1280;
    small.coded_height = 720;
    ClientBuffer b(capture_layout_of(small));
    auto tb = make_target();
    tb->publish = Publish::Import;
    tb->destination = b.stable.get();
    h.submit(tb);
    h.session->wait(tb);
    CHECK(tb->completed && !tb->error);
    CHECK(h.session->stats().reconfigures == 1);
    CHECK(h.session->capture_memory() == CaptureMemory::Import);
    CHECK(log_has(*h.fake, "REQBUFS CAPTURE 0 DMABUF"));
}

void test_noshow_drc_last_does_not_fail_a_picture()
{
    // During a resolution change the kernel can mark the boundary with an
    // empty LAST buffer that also carries ERROR and no picture-type bit.
    // It names a token only because the borrowed CAPTURE slot did; failing
    // that target turns a normal DRC into a decode error and stops FFmpeg.
    Harness h;
    h.fake->set_auto_tick(false);
    auto a = make_target();
    h.submit(a);
    h.fake->tick(1);
    h.session->service();
    CHECK(a->completed && !a->error);

    h.fake->inject_resolution_change(1280, 720);
    h.fake->inject_noshow_drc_last();
    auto b = make_target();
    h.submit(b);
    h.fake->tick(1);
    h.session->service();
    CHECK(!b->error);
    CHECK(h.session->stats().errors == 0);
}

void test_import_altref_gets_a_buffer_per_completion()
{
    // The firmware decodes a VP9 alt-ref superframe as two pictures and does
    // not return the invisible half before it has a slot for the visible
    // one. An Import pool that lent the picture one buffer therefore stalled
    // on every alt-ref (~500 ms measured on the target). Both halves land in
    // the same client buffer, so lending it
    // twice keeps the firmware's choice empty while giving it the room it
    // needs.
    Harness h;
    h.fake->set_auto_tick(false);
    const Layout layout = capture_layout_of({});
    ClientBuffer a(layout), b(layout);
    auto ta = make_target(), tb = make_target();
    ta->publish = tb->publish = Publish::Import;
    ta->destination = a.stable.get();
    tb->destination = b.stable.get();
    h.submit(ta);
    h.fake->tick(1);
    h.session->wait(ta);
    h.fake->inject_altref_superframe();
    tb->completions = 2;
    h.submit(tb);
    // Two slots, both carrying the same client buffer, and nothing of the
    // next picture.
    CHECK(h.session->capture_queued() == 2);
    CHECK(same_buffer(h.fake->capture_fd(0), b.fd));
    CHECK(same_buffer(h.fake->capture_fd(1), b.fd));
    h.fake->tick(1);
    h.session->service();
    CHECK(tb->completed && !tb->error);
    CHECK(h.session->stats().errors == 0);
    CHECK(h.session->stats().misplaced == 0);
    CHECK(h.session->capture_queued() == 0);
}

void test_import_install_hidden_frame_lends_one_buffer_twice()
{
    // The Import variant of the hidden install frame: both completions must
    // land in the same client buffer, with no buffer from the next picture
    // queued alongside them. That is the "one client picture in flight" rule
    // applied to a two-completion access unit.
    Harness h;
    h.fake->set_auto_tick(false);
    const Layout layout = capture_layout_of({});
    ClientBuffer a(layout), b(layout);
    auto ta = make_target(), tb = make_target();
    ta->publish = tb->publish = Publish::Import;
    ta->destination = a.stable.get();
    tb->destination = b.stable.get();
    h.submit(ta);
    h.fake->tick(1);
    h.session->wait(ta);

    h.fake->inject_altref_superframe();
    tb->completions = 2;
    h.submit(tb);
    CHECK(h.session->capture_queued() == 2);
    CHECK(same_buffer(h.fake->capture_fd(0), b.fd));
    CHECK(same_buffer(h.fake->capture_fd(1), b.fd));
    h.fake->tick(1);
    h.session->service();
    CHECK(tb->completed && !tb->error);
    CHECK(h.session->stats().errors == 0);
    CHECK(h.session->stats().drops == 0);
    CHECK(h.session->stats().misplaced == 0);
    CHECK(h.session->capture_queued() == 0);
}

void test_import_altref_does_not_stall_the_next_picture()
{
    // With one buffer lent per picture, an alt-ref held the window: the next
    // picture's buffer could not be queued until the first completion came
    // back, and that completion needed the second half's slot. Nothing
    // completes, so the session times out. Two buffers for the superframe
    // and one picture at a time is what removes the deadlock.
    Harness h;
    h.fake->set_auto_tick(false);
    const Layout layout = capture_layout_of({});
    ClientBuffer a(layout), b(layout), c(layout);
    auto ta = make_target(), tb = make_target(), tc = make_target();
    ta->publish = tb->publish = tc->publish = Publish::Import;
    ta->destination = a.stable.get();
    tb->destination = b.stable.get();
    tc->destination = c.stable.get();
    h.submit(tc);
    h.fake->tick(1);
    h.session->wait(tc);
    h.fake->inject_altref_superframe();
    ta->completions = 2;
    h.submit(ta);
    h.submit(tb);
    // Still only the alt-ref's two buffers: the next picture waits its turn.
    CHECK(h.session->capture_queued() == 2);
    CHECK(same_buffer(h.fake->capture_fd(0), a.fd));
    CHECK(same_buffer(h.fake->capture_fd(1), a.fd));
    h.fake->tick(1);
    h.session->service();
    CHECK(ta->completed && !ta->error);
    // Its buffers came back, so the next picture's may go in.
    CHECK(h.session->capture_queued() == 1);
    CHECK(same_buffer(h.fake->capture_fd(0), b.fd) || same_buffer(h.fake->capture_fd(1), b.fd));
    h.fake->tick(1);
    h.session->service();
    CHECK(tb->completed && !tb->error);
    CHECK(h.session->stats().misplaced == 0);
}


// ---- UBWC (Q08C CAPTURE) ----

SessionConfig ubwc_config(unsigned surfaces = 16)
{
    SessionConfig c = config(surfaces);
    c.capture_modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;
    return c;
}

// The VA layer stamps every render target with its surface's modifier
// (src/va/picture.cc); a target without it is a different CAPTURE format.
TargetPtr make_ubwc_target(Publish publish = Publish::Direct)
{
    auto t = make_target();
    t->modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;
    t->publish = publish;
    return t;
}

Layout ubwc_client_layout(unsigned width, unsigned height)
{
    const PlaneLayout planes = ubwc_layout(width, height);
    Layout layout;
    layout.fourcc = VA_FOURCC_NV12;
    layout.width = width;
    layout.height = height;
    layout.size = planes.size;
    layout.modifier = planes.modifier;
    layout.plane_count = planes.plane_count;
    for (unsigned i = 0; i < planes.plane_count; ++i)
        layout.planes[i] = { planes.planes[i].offset, planes.planes[i].pitch, planes.planes[i].rows };
    return layout;
}

void test_ubwc_capture_uses_the_q08c_layout()
{
    FakeConfig fc;
    fc.capture_pixelformat = V4L2_PIX_FMT_QC08C;
    Harness h(fc, fast_options(), ubwc_config());
    auto t = make_ubwc_target();
    h.submit(t);
    CHECK(h.session->state() == SessionState::Streaming);
    CHECK(h.fake->capture_allocated() == 20);
    // Direct hands out the compressed slot itself.
    h.session->wait(t);
    CHECK(t->completed && !t->error && t->frame);
    CHECK(t->frame && t->frame->layout().compressed());
}

void test_ubwc_capture_layout_mismatch_is_refused()
{
    // A node that grants the format but allocates the linear sizeimage is
    // not the node the driver thinks it is; taking its buffer would put the
    // firmware's planes where the client's exports do not expect them.
    FakeConfig fc;
    fc.capture_pixelformat = V4L2_PIX_FMT_QC08C;
    fc.ubwc_sizeimage = false;
    Harness h(fc, fast_options(), ubwc_config());
    auto t = make_ubwc_target();
    CHECK_THROWS(h.submit(t), VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    CHECK(h.session->state() == SessionState::Failed);
}

void test_ubwc_import_is_zero_copy()
{
    FakeConfig fc;
    fc.capture_pixelformat = V4L2_PIX_FMT_QC08C;
    Harness h(fc, fast_options(), ubwc_config());
    ClientBuffer a(ubwc_client_layout(fc.coded_width, fc.coded_height));
    auto t = make_ubwc_target(Publish::Import);
    t->destination = a.stable.get();
    h.submit(t);
    CHECK(h.session->capture_memory() == CaptureMemory::Import);
    h.session->wait(t);
    CHECK(t->completed && !t->error && t->frame == nullptr);
    CHECK(same_buffer(h.fake->capture_fd(0), a.fd));
}

void test_ubwc_import_mismatch_fails_instead_of_copying()
{
    // A linear client buffer against a compressed capture: Import cannot be
    // honoured and Copy would write compressed slot bytes into the client's
    // buffer. The picture must fail.
    FakeConfig fc;
    fc.capture_pixelformat = V4L2_PIX_FMT_QC08C;
    Harness h(fc, fast_options(), ubwc_config());
    ClientBuffer a(stable_layout(VA_FOURCC_NV12, fc.coded_width, fc.coded_height));
    auto t = make_ubwc_target(Publish::Import);
    t->destination = a.stable.get();
    h.submit(t);
    CHECK(h.session->capture_memory() == CaptureMemory::Mmap);
    CHECK_THROWS(h.session->wait(t), VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(t->error);
}

void test_ubwc_copy_publish_is_refused()
{
    FakeConfig fc;
    fc.capture_pixelformat = V4L2_PIX_FMT_QC08C;
    Harness h(fc, fast_options(), ubwc_config());
    auto t = make_ubwc_target(Publish::Copy);
    CHECK_THROWS(h.submit(t), VA_STATUS_ERROR_UNIMPLEMENTED);
}

void test_ubwc_modifier_cannot_change_inside_a_context()
{
    FakeConfig fc;
    fc.capture_pixelformat = V4L2_PIX_FMT_QC08C;
    Harness h(fc, fast_options(), ubwc_config());
    auto t = make_ubwc_target();
    h.submit(t);
    auto second = make_target(); // a linear surface in a compressed context
    CHECK_THROWS(h.submit(second), VA_STATUS_ERROR_INVALID_PARAMETER);
}

} // namespace

int main()
{
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        { "open sequence", test_open_sequence },
        { "display-order fallback", test_display_order_fallback },
        { "pool sizing respects kernel max", test_pool_sizing_respects_kernel_max },
        { "pool sizing respects memory budget", test_pool_sizing_respects_memory_budget },
        { "pool sizing keeps small geometry at the client count",
            test_pool_sizing_keeps_small_geometry_at_the_client_count },
        { "pool sizing reserves firmware minimum above client surfaces",
            test_pool_sizing_reserves_firmware_minimum_above_client_surfaces },
        { "pool sizing floors at the firmware minimum plus headroom",
            test_pool_sizing_floors_at_the_firmware_minimum_plus_headroom },
        { "direct publish needs headroom over the firmware minimum",
            test_direct_publish_needs_headroom_over_the_firmware_minimum },
        { "direct publish falls back when live headroom is exhausted",
            test_direct_publish_falls_back_when_live_headroom_is_exhausted },
        { "direct publish counts pending direct targets",
            test_direct_publish_counts_pending_direct_targets },
        { "direct publish reserves one slot when firmware min is absent",
            test_direct_publish_reserves_one_slot_when_firmware_min_is_absent },
        { "direct publish holds slot until release", test_direct_publish_holds_slot_until_release },
        { "copy publish releases slot immediately", test_copy_publish_releases_slot_immediately },
        { "late completion after release is dropped", test_late_completion_after_release_is_dropped },
        { "reuse of pending target invalidates old token", test_reuse_pending_target_invalidates_old_token },
        { "firmware error marker is never published", test_firmware_error_marker_is_never_published },
        { "output error fails target", test_output_error_fails_target },
        { "timestamped corrupt completion fails target at once",
            test_timestamped_corrupt_completion_fails_target_at_once },
        { "timestamped hidden picture is published", test_timestamped_hidden_picture_is_published_not_failed },
        { "noshow completion never lands on a shown surface",
            test_noshow_completion_never_lands_on_a_shown_surface },
        { "VP9 alt-ref superframe is one picture", test_vp9_altref_superframe_is_one_picture },
        { "install hidden frame needs no extra target", test_install_hidden_frame_needs_no_extra_target },
        { "hidden install unit publishes its client half", test_hidden_install_unit_publishes_its_client_half },
        { "released install completions are not errors", test_released_install_completions_are_not_errors },
        { "released hidden install unit is not an error", test_released_hidden_install_unit_is_not_an_error },
        { "EIO fails session and all pending", test_eio_fails_session_and_all_pending },
        { "decode-order timeout is terminal", test_decode_order_timeout_is_terminal },
        { "display-order timeout drains then recovers", test_display_order_timeout_drains_then_recovers },
        { "START EBUSY is retried", test_start_ebusy_is_retried },
        { "finish drains and refuses submit", test_finish_drains_and_refuses_submit },
        { "drain survives a client that pins every slot", test_drain_survives_a_client_that_pins_every_slot },
        { "resolution change rebuilds capture", test_resolution_change_rebuilds_capture },
        { "resolution change keeps held frames", test_resolution_change_keeps_held_frames },
        { "AU larger than slot is rejected", test_au_larger_than_slot_is_rejected },
        { "visible rectangle prefers sane kernel compose", test_visible_rectangle_prefers_kernel_compose_when_sane },
        { "stable layout", test_stable_layout },
        { "import queues the client buffer per picture", test_import_queues_client_buffer_per_picture },
        { "import released target completes instead of dropping",
            test_import_released_target_completes_instead_of_dropping },
        { "import released superframe completes its halves",
            test_import_released_superframe_completes_its_halves },
        { "import misplaced completion is an error", test_import_misplaced_completion_is_an_error },
        { "import rejected on a display-order kernel", test_import_rejected_on_display_order_kernel },
        { "import rejected for an unqualified codec", test_import_rejected_for_an_unqualified_codec },
        { "import rejected on a layout mismatch", test_import_rejected_on_layout_mismatch },
        { "import drain lends a scratch buffer for LAST", test_import_drain_lends_scratch_for_last },
        { "import resolution change rebuilds the import pool", test_import_resolution_change_rebuilds_import_pool },
        { "NOSHOW DRC LAST does not fail a picture", test_noshow_drc_last_does_not_fail_a_picture },
        { "import alt-ref gets a buffer per completion", test_import_altref_gets_a_buffer_per_completion },
        { "import install hidden frame lends one buffer twice",
            test_import_install_hidden_frame_lends_one_buffer_twice },
        { "import alt-ref does not stall the next picture", test_import_altref_does_not_stall_the_next_picture },
        { "UBWC capture uses the Q08C layout", test_ubwc_capture_uses_the_q08c_layout },
        { "UBWC capture layout mismatch is refused", test_ubwc_capture_layout_mismatch_is_refused },
        { "UBWC import is zero copy", test_ubwc_import_is_zero_copy },
        { "UBWC import mismatch fails instead of copying", test_ubwc_import_mismatch_fails_instead_of_copying },
        { "UBWC copy publish is refused", test_ubwc_copy_publish_is_refused },
        { "UBWC modifier cannot change inside a context",
            test_ubwc_modifier_cannot_change_inside_a_context },
    };
    int ran = 0;
    for (const auto& c : cases) {
        const int before = failures;
        try {
            c.run();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "  FAIL %s: uncaught %s\n", c.name, error.what());
            ++failures;
        }
        std::printf("%s %s\n", failures == before ? "PASS" : "FAIL", c.name);
        ++ran;
    }
    std::printf("%d cases, %d failures\n", ran, failures);
    return failures == 0 ? 0 : 1;
}
