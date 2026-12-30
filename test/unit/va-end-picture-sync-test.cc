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

#include <algorithm>
#include <cstring>
#include <iostream>
#include <memory>
#include <vector>

extern "C" {
#include <sys/mman.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_drmcommon.h>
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
    void forget(uint64_t id) override { forgotten.push_back(id); }
    unsigned copies = 0;
    std::vector<uint64_t> forgotten;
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

void test_copy_scratch_reuses_and_trims_transient_fallback_buffers()
{
    Harness h(/*decode_order=*/true, /*persistent_export=*/false, iris::PublishOverride::Auto);
    auto ctx = h.d.contexts.at(h.ctx_id);

    // Pre-seed surface 10 (non-persistent) with a memfd-backed StableBuffer as
    // if it previously fell back to Copy. Reusing it for a Direct picture must
    // reclaim that buffer into Context::copy_scratch rather than leaving it
    // pinned on the surface.
    auto scratch = make_memfd_stable(1920, 1080);
    const uint64_t scratch_id = scratch->id();
    h.surface->stable = std::move(scratch);

    check(h.submit_idr(h.surf_id) == VA_STATUS_SUCCESS, "Direct picture reclaims transient stable buffer");
    check(va::syncSurface(&h.ctx, h.surf_id) == VA_STATUS_SUCCESS, "sync reclaimed surface");
    check(h.surface->stable == nullptr && h.surface->target->frame != nullptr,
        "surface returned to Direct has no pinned StableBuffer");
    check(ctx->copy_scratch.size() == 1 && ctx->copy_scratch[0]->id() == scratch_id,
        "reclaimed StableBuffer is parked in Context::copy_scratch");

    // Pool is 8 + 4 = 12 with firmware_min = 4 -> live Direct cap is 8 slots.
    // Surface 10 already holds 1 Direct slot; pin 7 more so live headroom hits
    // the reserve floor and the next surface spills to Copy.
    std::vector<VASurfaceID> pinned = { h.surf_id };
    for (unsigned i = 0; i < 7; ++i) {
        const VASurfaceID id = 20 + i;
        h.add_surface(id, /*persistent_export=*/false);
        check(h.submit_idr(id) == VA_STATUS_SUCCESS, "pin Direct slot");
        check(va::syncSurface(&h.ctx, id) == VA_STATUS_SUCCESS, "sync pinned Direct slot");
        pinned.push_back(id);
    }
    check(!ctx->session->can_publish_direct(), "live Direct headroom is exhausted at 8/12 slots");

    // A fresh non-persistent surface spilling to Copy borrows the exact parked
    // buffer from copy_scratch without allocating a new one.
    auto spill = h.add_surface(30, /*persistent_export=*/false);
    check(h.submit_idr(30) == VA_STATUS_SUCCESS, "Copy fallback picture succeeds");
    check(va::syncSurface(&h.ctx, 30) == VA_STATUS_SUCCESS, "sync Copy fallback picture");
    check(spill->stable != nullptr && spill->stable->id() == scratch_id,
        "Copy fallback reused the parked StableBuffer from copy_scratch");
    check(ctx->copy_scratch.empty(), "copy_scratch is empty while borrowed");
    check(h.copier->copies == 1, "Copy engine published the spilled picture");

    // A surface with an active derived image must NOT have its StableBuffer
    // reclaimed on beginPicture (the derived image aliases its mapping).
    spill->derived_images = 1;
    check(va::beginPicture(&h.ctx, h.ctx_id, 30) == VA_STATUS_SUCCESS, "beginPicture with derived image");
    check(spill->stable != nullptr && spill->stable->id() == scratch_id,
        "derived_images > 0 protects StableBuffer from reclamation");
    check(ctx->copy_scratch.empty(), "protected StableBuffer not moved to copy_scratch");
    // Cancel the started picture cleanly by finishing it as Copy, then clear
    // derived_images so reclamation works once the view is destroyed.
    ctx->current = VA_INVALID_ID;
    spill->derived_images = 0;

    // A persistent_export surface's StableBuffer is never reclaimed either.
    auto persistent = h.add_surface(31, /*persistent_export=*/true);
    const uint64_t persistent_id = persistent->stable->id();
    check(va::beginPicture(&h.ctx, h.ctx_id, 31) == VA_STATUS_SUCCESS, "beginPicture on persistent surface");
    check(persistent->stable != nullptr && persistent->stable->id() == persistent_id,
        "persistent_export StableBuffer is never reclaimed");
    ctx->current = VA_INVALID_ID;

    // Release one pinned Direct surface so headroom resumes, then reuse `spill`
    // for sustained Direct pictures: its buffer returns to copy_scratch and is
    // trimmed (with copier->forget) once idle for 32 consecutive Direct frames.
    ctx->session->release(h.d.surfaces.at(pinned.back())->target);
    h.d.surfaces.at(pinned.back())->target->frame.reset();
    check(ctx->session->can_publish_direct(), "releasing a Direct surface restores headroom");

    for (unsigned i = 0; i < 32; ++i) {
        check(h.submit_idr(30) == VA_STATUS_SUCCESS, "sustained Direct picture after spill");
        check(va::syncSurface(&h.ctx, 30) == VA_STATUS_SUCCESS, "sync sustained Direct picture");
    }
    check(spill->stable == nullptr, "reused surface stays on Direct without StableBuffer");
    check(ctx->copy_scratch.empty(), "idle copy_scratch is trimmed after 32 consecutive Direct pictures");
    const bool forgot_scratch = std::find(h.copier->forgotten.begin(), h.copier->forgotten.end(), scratch_id)
        != h.copier->forgotten.end();
    check(forgot_scratch, "trimmed scratch buffer was forgotten by CopyEngine");
}

void test_composed_export_uses_import_and_fences_without_reclaiming()
{
    // A separate-layers format probe (mpv --vo=gpu / gpu-next, FFmpeg, Kodi)
    // must NOT flip composed_export; decode stays Direct and asynchronous.
    {
        Harness h(/*decode_order=*/true, /*persistent_export=*/false, iris::PublishOverride::Auto,
            /*capture_fence=*/true);
        auto probe = h.add_surface(5, /*persistent_export=*/false);
        probe->width = 128;
        probe->height = 128;
        probe->stable = make_memfd_stable(128, 128);
        VADRMPRIMESurfaceDescriptor desc = {};
        check(va::exportSurfaceHandle(&h.ctx, 5, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &desc)
                == VA_STATUS_SUCCESS,
            "separate-layers probe export succeeds");
        for (uint32_t i = 0; i < desc.num_objects; ++i)
            close(desc.objects[i].fd);
        check(!h.d.composed_export.load(), "separate-layers probe does not enable composed_export");

        check(h.submit_idr(h.surf_id) == VA_STATUS_SUCCESS, "Direct bring-up after separate-layers probe");
        check(h.d.contexts.at(h.ctx_id)->session->capture_memory() == iris::CaptureMemory::Mmap,
            "separate-layers client stays on MMAP Direct");
    }

    // A composed-layers format probe (mpv --vo=dmabuf-wayland) sets
    // composed_export so non-persistent decode surfaces automatically pick
    // Import, keep their own StableBuffer across reuse, and run
    // ensure_fenced_or_wait() on vaEndPicture.
    {
        Harness h(/*decode_order=*/true, /*persistent_export=*/false, iris::PublishOverride::Auto,
            /*capture_fence=*/true);
        auto ctx = h.d.contexts.at(h.ctx_id);

        auto probe = h.add_surface(5, /*persistent_export=*/false);
        probe->width = 128;
        probe->height = 128;
        probe->stable = make_memfd_stable(128, 128);
        VADRMPRIMESurfaceDescriptor probe_desc = {};
        check(va::exportSurfaceHandle(&h.ctx, 5, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &probe_desc)
                == VA_STATUS_SUCCESS,
            "composed-layers probe export succeeds");
        for (uint32_t i = 0; i < probe_desc.num_objects; ++i)
            close(probe_desc.objects[i].fd);
        check(h.d.composed_export.load(), "composed-layers probe enables composed_export");

        // Decode surface has persistent_export=false initially (post-decode
        // export like mpv), pre-seeded with a memfd StableBuffer for host tests.
        h.surface->stable = make_memfd_stable(1920, 1080);
        const uint64_t stable_id = h.surface->stable->id();

        check(h.submit_idr(h.surf_id) == VA_STATUS_SUCCESS, "composed-layers bring-up vaEndPicture succeeds");
        check(ctx->session->capture_memory() == iris::CaptureMemory::Import,
            "composed-layers client opens CAPTURE in Import memory");
        h.fake->tick(1);
        ctx->session->service();
        check(!h.surface->target->pending && h.surface->target->completed, "composed-layers frame 1 completed");

        // Post-decode export hands out the surface's StableBuffer and binds
        // persistent_export=true.
        VADRMPRIMESurfaceDescriptor frame_desc = {};
        check(va::exportSurfaceHandle(&h.ctx, h.surf_id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &frame_desc)
                == VA_STATUS_SUCCESS,
            "post-decode composed-layers export succeeds");
        for (uint32_t i = 0; i < frame_desc.num_objects; ++i)
            close(frame_desc.objects[i].fd);
        check(h.surface->persistent_export, "post-decode composed-layers export marks surface persistent");

        // Reusing the surface must keep the exact same StableBuffer (never
        // reclaimed into copy_scratch) and fence it before vaEndPicture returns.
        h.fake->stall(true);
        check(h.submit_idr(h.surf_id) == VA_STATUS_SUCCESS, "composed-layers frame 2 fenced on vaEndPicture");
        check(h.surface->stable != nullptr && h.surface->stable->id() == stable_id,
            "composed-layers surface keeps the exact same StableBuffer on reuse");
        check(ctx->copy_scratch.empty(), "composed-layers StableBuffer is never reclaimed into copy_scratch");
        check(h.fake->capture_queued() == 1, "composed-layers frame 2 DMA-BUF is QBUF'd and fenced");
        check(h.copier->copies == 0, "composed-layers Import performed zero copies");
        h.fake->stall(false);
    }

    // Explicit PublishOverride::Direct still overrides composed_export.
    {
        Harness h(/*decode_order=*/true, /*persistent_export=*/false, iris::PublishOverride::Direct,
            /*capture_fence=*/true);
        h.d.composed_export.store(true);
        check(h.submit_idr(h.surf_id) == VA_STATUS_SUCCESS, "explicit Direct overrides composed_export");
        check(h.d.contexts.at(h.ctx_id)->session->capture_memory() == iris::CaptureMemory::Mmap,
            "explicit Direct keeps MMAP CAPTURE pool");
    }

    // Explicit PublishOverride::Copy never reclaims a surface's StableBuffer
    // into copy_scratch even before the surface is marked persistent.
    {
        Harness h(/*decode_order=*/true, /*persistent_export=*/false, iris::PublishOverride::Copy);
        auto ctx = h.d.contexts.at(h.ctx_id);
        h.surface->stable = make_memfd_stable(1920, 1080);
        const uint64_t stable_id = h.surface->stable->id();
        check(va::beginPicture(&h.ctx, h.ctx_id, h.surf_id) == VA_STATUS_SUCCESS,
            "explicit Copy beginPicture keeps StableBuffer");
        check(h.surface->stable != nullptr && h.surface->stable->id() == stable_id,
            "explicit Copy StableBuffer is not reclaimed");
        check(ctx->copy_scratch.empty(), "explicit Copy does not populate copy_scratch");
        ctx->current = VA_INVALID_ID;
    }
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
    test_copy_scratch_reuses_and_trims_transient_fallback_buffers();
    test_composed_export_uses_import_and_fences_without_reclaiming();
    if (failures) {
        std::cerr << failures << " va-end-picture-sync check(s) failed\n";
        return 1;
    }
    std::cout << "PASS va endPicture persistent-export sync contract\n";
    return 0;
}
