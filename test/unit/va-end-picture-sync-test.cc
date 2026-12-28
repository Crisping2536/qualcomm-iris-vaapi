// SPDX-License-Identifier: MIT
//
// Regression test for issue #28: pre-exporting clients (Chrome's
// VaapiVideoDecoder) hand a surface's cached DMA-BUF to the compositor right
// after vaEndPicture without calling vaSyncSurface.
//
// In decode-order mode, vaEndPicture calls Session::ensure_fenced_or_wait() on
// a persistent_export surface:
//   * Without kernel capture_fence (or under Copy publish), vaEndPicture waits
//     until the picture has completed so seek boundaries and EOS never show
//     stale pixels.
//   * With kernel capture_fence=Y and Import publish, vaEndPicture returns as
//     soon as the picture's DMA-BUF has been QBUF'd into CAPTURE (attaching
//     the kernel's implicit write fence), overlapping VPU decode with the next
//     picture while keeping the 1-in-flight Import invariant.
// Direct surfaces stay asynchronous, and display-order sessions stay
// asynchronous so the firmware's reorder window does not stall every picture.

#include "../../src/iris/alloc.h"
#include "../../src/iris/publish.h"
#include "../../src/iris/session.h"
#include "../../src/va/driver.h"
#include "fake_device.h"

#include <cstring>
#include <iostream>
#include <memory>

extern "C" {
#include <sys/mman.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_backend.h>
}

namespace {

int failures = 0;

void check(bool condition, const char* what)
{
    if (!condition) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

std::shared_ptr<iris::StableBuffer> make_memfd_stable(unsigned width, unsigned height)
{
    const iris::Layout layout = iris::stable_layout(VA_FOURCC_NV12, width, height);
    const int fd = memfd_create("va-sync-stable", MFD_CLOEXEC);
    check(fd >= 0 && ftruncate(fd, layout.size) == 0, "memfd stable buffer");
    return std::make_shared<iris::StableBuffer>(fd, layout.size, iris::MemoryOrigin::DmaHeap, layout);
}

class CountingCopy final : public iris::CopyEngine {
public:
    const char* name() const override { return "cpu"; }
    void copy(iris::StableBuffer&, iris::Frame&) override { ++copies; }
    void forget(uint64_t) override { }
    unsigned copies = 0;
};

struct Harness {
    va::DriverData d;
    VADriverContext ctx;
    iris::test::FakeDevice* fake = nullptr;
    CountingCopy* copier = nullptr;
    VAContextID ctx_id = 1;
    VASurfaceID surf_id = 10;
    std::shared_ptr<va::Surface> surface;

    Harness(bool decode_order, bool persistent_export, iris::PublishOverride publish_override,
        bool capture_fence = false)
    {
        std::memset(&ctx, 0, sizeof(ctx));
        ctx.pDriverData = &d;
        d.next_id = 100;
        d.options.publish = publish_override;
        d.options.sync_timeout_ms = 500;
        d.options.cold_start_timeout_ms = 500;
        d.options.sync_timeout_overridden = true;

        auto copy = std::make_unique<CountingCopy>();
        copier = copy.get();
        d.copier = std::move(copy);

        iris::test::FakeConfig fc;
        fc.decode_order_control = decode_order;
        fc.capture_fence_supported = capture_fence;
        fc.coded_width = 1920;
        fc.coded_height = 1088;
        fc.visible_width = 1920;
        fc.visible_height = 1080;
        fc.stride = 1920;
        auto dev = std::make_unique<iris::test::FakeDevice>(fc);
        fake = dev.get();

        iris::SessionConfig sc;
        sc.codec_pixelformat = V4L2_PIX_FMT_H264;
        sc.capture_fourcc = VA_FOURCC_NV12;
        sc.width = 1920;
        sc.height = 1080;
        sc.surface_count = 8;
        sc.import_allowed = true;

        auto c = std::make_shared<va::Context>();
        c->profile = VAProfileH264High;
        c->entrypoint = VAEntrypointVLD;
        c->width = 1920;
        c->height = 1080;
        c->translator = iris::codec::make_h264(VAProfileH264High);
        c->session = std::make_shared<iris::Session>(std::move(dev), sc, d.options, d.copier.get(), d.trace);
        d.contexts[ctx_id] = c;

        surface = add_surface(surf_id, persistent_export);
    }

    std::shared_ptr<va::Surface> add_surface(VASurfaceID id, bool persistent_export)
    {
        auto s = std::make_shared<va::Surface>();
        s->width = 1920;
        s->height = 1080;
        s->fourcc = VA_FOURCC_NV12;
        s->owner = ctx_id;
        s->persistent_export = persistent_export;
        if (persistent_export)
            s->stable = make_memfd_stable(1920, 1080);
        d.surfaces[id] = s;
        return s;
    }

    ~Harness()
    {
        if (auto it = d.contexts.find(ctx_id); it != d.contexts.end() && it->second->session)
            it->second->session->finish();
    }

    VAStatus submit_idr(VASurfaceID target_id = VA_INVALID_SURFACE)
    {
        if (target_id == VA_INVALID_SURFACE)
            target_id = surf_id;
        VAPictureParameterBufferH264 pic = {};
        pic.picture_width_in_mbs_minus1 = 1920 / 16 - 1;
        pic.picture_height_in_mbs_minus1 = 1080 / 16 - 1;
        pic.seq_fields.bits.chroma_format_idc = 1;
        pic.seq_fields.bits.frame_mbs_only_flag = 1;
        pic.seq_fields.bits.direct_8x8_inference_flag = 1;
        pic.seq_fields.bits.pic_order_cnt_type = 0;
        pic.num_ref_frames = 1;
        for (auto& ref : pic.ReferenceFrames)
            ref.flags = VA_PICTURE_H264_INVALID;

        VASliceParameterBufferH264 slice = {};
        slice.slice_data_size = 4;
        slice.slice_type = 2; // I slice
        uint8_t bytes[4] = { 0x65, 0x88, 0x84, 0x00 };

        VABufferID bufs[3] = { VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID };
        check(va::createBuffer(&ctx, ctx_id, VAPictureParameterBufferType, sizeof(pic), 1, &pic, &bufs[0])
                == VA_STATUS_SUCCESS,
            "create pic param buffer");
        check(va::createBuffer(&ctx, ctx_id, VASliceParameterBufferType, sizeof(slice), 1, &slice, &bufs[1])
                == VA_STATUS_SUCCESS,
            "create slice param buffer");
        check(va::createBuffer(&ctx, ctx_id, VASliceDataBufferType, sizeof(bytes), 1, bytes, &bufs[2])
                == VA_STATUS_SUCCESS,
            "create slice data buffer");

        check(va::beginPicture(&ctx, ctx_id, target_id) == VA_STATUS_SUCCESS, "beginPicture");
        check(va::renderPicture(&ctx, ctx_id, bufs, 3) == VA_STATUS_SUCCESS, "renderPicture");
        const VAStatus status = va::endPicture(&ctx, ctx_id);
        for (VABufferID b : bufs)
            va::destroyBuffer(&ctx, b);
        return status;
    }
};

void test_import_settles_before_end_picture_returns()
{
    Harness h(/*decode_order=*/true, /*persistent_export=*/true, iris::PublishOverride::Auto);
    check(h.submit_idr() == VA_STATUS_SUCCESS, "Import frame 1 vaEndPicture succeeds");
    check(!h.surface->target->pending && h.surface->target->completed,
        "Import frame 1 is completed when vaEndPicture returns (no vaSyncSurface)");
    // Second picture is the steady-state Streaming path (the one Chrome uses
    // after bring-up, where Session::submit() itself no longer waits for
    // SOURCE_CHANGE).
    check(h.submit_idr() == VA_STATUS_SUCCESS, "Import frame 2 vaEndPicture succeeds");
    check(!h.surface->target->pending && h.surface->target->completed,
        "Import frame 2 is completed when vaEndPicture returns");
    VASurfaceStatus status = VASurfaceRendering;
    check(va::querySurfaceStatus(&h.ctx, h.surf_id, &status) == VA_STATUS_SUCCESS && status == VASurfaceReady,
        "Import surface reports VASurfaceReady right after vaEndPicture");
    check(h.copier->copies == 0, "Import path performed zero copies");
}

void test_copy_settles_before_end_picture_returns()
{
    Harness h(/*decode_order=*/true, /*persistent_export=*/true, iris::PublishOverride::Copy);
    check(h.submit_idr() == VA_STATUS_SUCCESS, "Copy frame 1 vaEndPicture succeeds");
    check(h.submit_idr() == VA_STATUS_SUCCESS, "Copy frame 2 vaEndPicture succeeds");
    check(!h.surface->target->pending && h.surface->target->completed,
        "Copy surface is completed when vaEndPicture returns");
    check(h.copier->copies == 2, "Copy engine already published both pictures before vaEndPicture returned");
}

void test_direct_stays_asynchronous()
{
    Harness h(/*decode_order=*/true, /*persistent_export=*/false, iris::PublishOverride::Auto);
    check(h.submit_idr() == VA_STATUS_SUCCESS, "Direct bring-up vaEndPicture succeeds");
    // Stall completions before the second picture: a Direct client submits
    // asynchronously and syncs later, so vaEndPicture must return immediately.
    h.fake->stall(true);
    check(h.submit_idr() == VA_STATUS_SUCCESS, "Direct steady-state vaEndPicture returns without waiting");
    check(h.surface->target->pending, "Direct picture stays pending until the client syncs");
    h.fake->stall(false);
    check(va::syncSurface(&h.ctx, h.surf_id) == VA_STATUS_SUCCESS, "Direct picture completes on vaSyncSurface");
    check(!h.surface->target->pending && h.surface->target->completed, "Direct picture settled after sync");
}

void test_display_order_does_not_stall_in_end_picture()
{
    Harness h(/*decode_order=*/false, /*persistent_export=*/true, iris::PublishOverride::Copy);
    check(h.submit_idr() == VA_STATUS_SUCCESS, "DisplayOrder bring-up vaEndPicture succeeds");
    // Simulate firmware holding a picture in its B-frame reorder window:
    // vaEndPicture must not block (which would trigger a 2 s timeout drain on
    // every frame on a stock kernel).
    h.fake->stall(true);
    check(h.submit_idr() == VA_STATUS_SUCCESS, "DisplayOrder vaEndPicture returns without stalling on reorder");
    check(h.surface->target->pending, "DisplayOrder picture remains pending for later completion");
    h.fake->stall(false);
    check(va::syncSurface(&h.ctx, h.surf_id) == VA_STATUS_SUCCESS, "DisplayOrder picture completes once released");
}

void test_import_with_capture_fence_returns_once_qbufd()
{
    Harness h(/*decode_order=*/true, /*persistent_export=*/true, iris::PublishOverride::Auto,
        /*capture_fence=*/true);
    auto surface2 = h.add_surface(11, /*persistent_export=*/true);

    // Bring-up frame: enters Streaming, QBUFs surface1's DMA-BUF into CAPTURE,
    // and returns while the firmware is still decoding it (no auto-tick needed
    // after QBUF).
    check(h.submit_idr(h.surf_id) == VA_STATUS_SUCCESS, "fenced Import bring-up vaEndPicture succeeds");
    // Complete bring-up so we test the steady-state Streaming path cleanly.
    h.fake->tick(1);
    h.d.contexts[h.ctx_id]->session->service();
    check(!h.surface->target->pending && h.surface->target->completed, "fenced Import bring-up settled");

    // Steady-state frame 2 on surface1 while completions are stalled: QBUF
    // runs immediately (1-in-flight slot is free), so vaEndPicture returns
    // asynchronously with the DMA-BUF already in CAPTURE (kernel write fence
    // attached).
    h.fake->stall(true);
    check(h.submit_idr(h.surf_id) == VA_STATUS_SUCCESS,
        "fenced Import frame 2 returns once DMA-BUF is QBUF'd without waiting for DQBUF");
    check(h.surface->target->pending, "fenced Import frame 2 overlaps VPU decode asynchronously");
    check(h.fake->capture_queued() == 1, "fenced Import frame 2 has its DMA-BUF queued in CAPTURE");

    // Unstall before frame 3 on surface2: ensure_fenced_or_wait() waits for
    // frame 2 to finish so frame 3's DMA-BUF can be QBUF'd (1-in-flight rule),
    // then returns with frame 3 queued in CAPTURE and still pending.
    h.fake->stall(false);
    h.fake->set_auto_tick(true);
    check(h.submit_idr(11) == VA_STATUS_SUCCESS,
        "fenced Import frame 3 advances frame 2 and QBUFs frame 3");
    check(!h.surface->target->pending && h.surface->target->completed,
        "fenced Import frame 2 completed before frame 3 was QBUF'd");
    check(surface2->target->pending || surface2->target->completed,
        "fenced Import frame 3 is fenced or completed");
    if (surface2->target->pending)
        check(h.fake->capture_queued() == 1, "fenced Import frame 3 is queued in CAPTURE");
    check(h.copier->copies == 0, "fenced Import performed zero copies");
}

void test_copy_still_waits_even_with_capture_fence()
{
    Harness h(/*decode_order=*/true, /*persistent_export=*/true, iris::PublishOverride::Copy,
        /*capture_fence=*/true);
    check(h.submit_idr() == VA_STATUS_SUCCESS, "Copy frame 1 with capture_fence succeeds");
    check(h.submit_idr() == VA_STATUS_SUCCESS, "Copy frame 2 with capture_fence succeeds");
    check(!h.surface->target->pending && h.surface->target->completed,
        "Copy surface still settles synchronously even when capture_fence=Y");
    check(h.copier->copies == 2, "Copy engine published both pictures before vaEndPicture returned");
}

void test_av1_non_showable_grain_guards()
{
    va::DriverData d;
    auto decoded = std::make_shared<va::Surface>();
    decoded->width = 64;
    decoded->height = 64;
    decoded->fourcc = VA_FOURCC_NV12;
    auto display = std::make_shared<va::Surface>();
    display->width = 64;
    display->height = 64;
    display->fourcc = VA_FOURCC_NV12;
    d.surfaces[10] = decoded;
    d.surfaces[11] = display;

    va::Context c;
    c.profile = VAProfileAV1Profile0;
    c.picture.surface_id = 10;

    VADecPictureParameterBufferAV1 pic {};
    pic.current_frame = 10;
    pic.current_display_picture = 11;
    pic.pic_info_fields.bits.show_frame = 0;
    pic.pic_info_fields.bits.showable_frame = 0;
    pic.film_grain_info.film_grain_info_fields.bits.apply_grain = 1;
    c.picture.parameters = &pic;

    // Non-showable frame (show_frame=0, showable_frame=0): stale apply_grain=1
    // is ignored by both hardware-grain and software-grain entry points.
    check(va::grain_display(d, c, decoded) == nullptr,
        "grain_display ignores stale apply_grain on non-showable AV1 frame");
    check(va::queue_grain(d, c, decoded) == nullptr,
        "queue_grain ignores stale apply_grain on non-showable AV1 frame");

    // Showable hidden frame (show_frame=0, showable_frame=1): apply_grain=1 is
    // still honoured by grain_display and validated by queue_grain.
    pic.pic_info_fields.bits.showable_frame = 1;
    check(va::grain_display(d, c, decoded) == display,
        "grain_display resolves display surface on showable hidden AV1 frame");

    pic.current_display_picture = VA_INVALID_ID;
    bool rejected = false;
    try {
        (void)va::queue_grain(d, c, decoded);
    } catch (const iris::Error& err) {
        rejected = err.status == VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    check(rejected, "queue_grain still validates showable hidden AV1 frame");
}

} // namespace

int main()
{
    test_import_settles_before_end_picture_returns();
    test_copy_settles_before_end_picture_returns();
    test_direct_stays_asynchronous();
    test_display_order_does_not_stall_in_end_picture();
    test_import_with_capture_fence_returns_once_qbufd();
    test_copy_still_waits_even_with_capture_fence();
    test_av1_non_showable_grain_guards();
    if (failures) {
        std::cerr << failures << " va-end-picture-sync check(s) failed\n";
        return 1;
    }
    std::cout << "PASS va endPicture persistent-export sync contract\n";
    return 0;
}
