// SPDX-License-Identifier: MIT
//
// VA-layer tests for AV1Dpb Path A2 (adaptive lazy 1-frame defer + zero-wait
// on-demand flush fallback to pending_). Drives real va::beginPicture,
// va::renderPicture, va::endPicture, va::syncSurface, va::querySurfaceStatus,
// va::exportSurfaceHandle, va::destroySurfaces, and va::destroyContext against
// FakeDevice.

#include "../../src/codec/av1_dpb.h"
#include "../../src/iris/alloc.h"
#include "../../src/iris/publish.h"
#include "../../src/iris/session.h"
#include "../../src/va/driver.h"
#include "fake_device.h"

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

constexpr unsigned kSlots = 8;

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
    const int fd = memfd_create("va-av1-defer-stable", MFD_CLOEXEC);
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

VADecPictureParameterBufferAV1 av1_params(VASurfaceID surface, bool key, unsigned hint)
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
    for (unsigned i = 0; i < kSlots; ++i)
        p.ref_frame_map[i] = VA_INVALID_SURFACE;
    return p;
}

struct Av1Harness {
    va::DriverData d;
    VADriverContext ctx;
    iris::test::FakeDevice* fake = nullptr;
    CountingCopy* copier = nullptr;
    VAContextID ctx_id = 1;
    std::shared_ptr<va::Context> c;

    Av1Harness(bool persistent_export = false, bool composed_export = false, bool force_shown = false)
    {
        std::memset(&ctx, 0, sizeof(ctx));
        ctx.pDriverData = &d;
        d.next_id = 500;
        d.options.publish = iris::PublishOverride::Auto;
        d.options.sync_timeout_ms = 500;
        d.options.cold_start_timeout_ms = 500;
        d.options.sync_timeout_overridden = true;
        d.options.av1_force_shown = force_shown;
        d.composed_export.store(composed_export, std::memory_order_release);

        auto copy = std::make_unique<CountingCopy>();
        copier = copy.get();
        d.copier = std::move(copy);

        iris::test::FakeConfig fc;
        fc.decode_order_control = true;
        fc.coded_width = 64;
        fc.coded_height = 64;
        fc.visible_width = 64;
        fc.visible_height = 64;
        fc.stride = 64;
        auto dev = std::make_unique<iris::test::FakeDevice>(fc);
        fake = dev.get();

        iris::SessionConfig sc;
        sc.codec_pixelformat = V4L2_PIX_FMT_AV1;
        sc.capture_fourcc = VA_FOURCC_NV12;
        sc.width = 64;
        sc.height = 64;
        sc.surface_count = 16;
        sc.import_allowed = true;

        c = std::make_shared<va::Context>();
        c->profile = VAProfileAV1Profile0;
        c->entrypoint = VAEntrypointVLD;
        c->width = 64;
        c->height = 64;
        c->translator = iris::codec::make_av1_dpb(VAProfileAV1Profile0, false, force_shown);
        c->session = std::make_shared<iris::Session>(std::move(dev), sc, d.options, d.copier.get(), d.trace);
        d.contexts[ctx_id] = c;

        for (VASurfaceID id = 100; id < 120; ++id)
            add_surface(id, persistent_export);
    }

    std::shared_ptr<va::Surface> add_surface(VASurfaceID id, bool persistent_export)
    {
        auto s = std::make_shared<va::Surface>();
        s->width = 64;
        s->height = 64;
        s->fourcc = VA_FOURCC_NV12;
        s->owner = ctx_id;
        s->persistent_export = persistent_export;
        if (persistent_export)
            s->stable = make_memfd_stable(64, 64);
        d.surfaces[id] = s;
        return s;
    }

    ~Av1Harness()
    {
        if (auto it = d.contexts.find(ctx_id); it != d.contexts.end() && it->second->session)
            it->second->session->finish();
    }

    size_t output_qbufs() const
    {
        size_t n = 0;
        for (const auto& entry : fake->log()) {
            if (entry.rfind("QBUF OUTPUT ", 0) == 0)
                ++n;
        }
        return n;
    }

    VAStatus submit_av1(const VADecPictureParameterBufferAV1& p)
    {
        const uint8_t tile[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
        VASliceParameterBufferAV1 slice = {};
        slice.slice_data_size = sizeof(tile);

        VABufferID bufs[3] = { VA_INVALID_ID, VA_INVALID_ID, VA_INVALID_ID };
        check(va::createBuffer(&ctx, ctx_id, VAPictureParameterBufferType, sizeof(p), 1,
                  const_cast<VADecPictureParameterBufferAV1*>(&p), &bufs[0])
                == VA_STATUS_SUCCESS,
            "create av1 pic param");
        check(va::createBuffer(&ctx, ctx_id, VASliceParameterBufferType, sizeof(slice), 1, &slice, &bufs[1])
                == VA_STATUS_SUCCESS,
            "create av1 slice param");
        check(
            va::createBuffer(&ctx, ctx_id, VASliceDataBufferType, sizeof(tile), 1, const_cast<uint8_t*>(tile), &bufs[2])
                == VA_STATUS_SUCCESS,
            "create av1 slice data");

        check(va::beginPicture(&ctx, ctx_id, p.current_frame) == VA_STATUS_SUCCESS, "beginPicture");
        check(va::renderPicture(&ctx, ctx_id, bufs, 3) == VA_STATUS_SUCCESS, "renderPicture");
        const VAStatus st = va::endPicture(&ctx, ctx_id);
        for (VABufferID b : bufs)
            va::destroyBuffer(&ctx, b);
        return st;
    }

    void fill_eight_slots()
    {
        auto key = av1_params(100, true, 0);
        check(submit_av1(key) == VA_STATUS_SUCCESS, "key frame submit");
        for (unsigned frame = 2; frame <= 8; ++frame) {
            auto p = av1_params(100 + frame - 1, false, frame - 1);
            for (unsigned i = 0; i < frame - 1; ++i)
                p.ref_frame_map[i] = 100 + i;
            for (unsigned i = 0; i < 7; ++i)
                p.ref_frame_idx[i] = 0;
            check(submit_av1(p) == VA_STATUS_SUCCESS, "fill slot submit");
        }
    }

    VADecPictureParameterBufferAV1 full_ninth(VASurfaceID sid = 108)
    {
        auto p = av1_params(sid, false, 8);
        for (unsigned i = 0; i < kSlots; ++i)
            p.ref_frame_map[i] = 100 + i;
        for (unsigned i = 0; i < 7; ++i)
            p.ref_frame_idx[i] = 0;
        return p;
    }
};

void test_fast_path_zero_replays()
{
    Av1Harness h;
    h.fill_eight_slots();
    const size_t after_eight = h.output_qbufs();
    check(after_eight == 8, "first 8 frames submit 8 AUs");

    check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "9th full-DPB frame succeeds");
    check(h.c->held_surface_id.load() == 108, "9th frame is held");
    check(h.output_qbufs() == 8, "9th frame not submitted yet");

    // 10th frame drops slot 1 and references 108: releases 108 AND submits 109 (no replay).
    auto p10 = av1_params(109, false, 9);
    for (unsigned i = 0; i < kSlots; ++i)
        p10.ref_frame_map[i] = 100 + i;
    p10.ref_frame_map[1] = VA_INVALID_SURFACE;
    p10.ref_frame_map[7] = 108;
    for (unsigned i = 0; i < 7; ++i)
        p10.ref_frame_idx[i] = 7;
    check(h.submit_av1(p10) == VA_STATUS_SUCCESS, "10th frame succeeds");
    check(h.c->held_surface_id.load() == VA_INVALID_ID, "10th frame clears held");
    check(h.output_qbufs() == 10, "both 108 and 109 submitted as single AUs");
    check(va::syncSurface(&h.ctx, 108) == VA_STATUS_SUCCESS, "sync 108 succeeds");
    check(va::syncSurface(&h.ctx, 109) == VA_STATUS_SUCCESS, "sync 109 succeeds");
}

void test_sync_surface_flushes_immediately()
{
    Av1Harness h;
    h.fill_eight_slots();
    check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "9th frame deferred");
    check(h.c->held_surface_id.load() == 108, "108 is held");

    check(va::syncSurface(&h.ctx, 108) == VA_STATUS_SUCCESS, "syncSurface on held 108 succeeds immediately");
    check(h.c->held_surface_id.load() == VA_INVALID_ID, "syncSurface clears held");
    check(h.output_qbufs() == 9, "syncSurface flushed 108 to VPU");

    // Successor referencing 108 seamlessly falls back to 2-completion install.
    auto p10 = av1_params(109, false, 9);
    for (unsigned i = 0; i < kSlots; ++i)
        p10.ref_frame_map[i] = 100 + i;
    p10.ref_frame_map[1] = VA_INVALID_SURFACE;
    p10.ref_frame_map[7] = 108;
    for (unsigned i = 0; i < 7; ++i)
        p10.ref_frame_idx[i] = 7;
    check(h.submit_av1(p10) == VA_STATUS_SUCCESS, "10th frame after flush succeeds");
    check(va::syncSurface(&h.ctx, 109) == VA_STATUS_SUCCESS, "sync 109 after install succeeds");
}

void test_query_surface_status_flushes_no_deadlock()
{
    Av1Harness h;
    h.fill_eight_slots();
    check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "9th frame deferred");
    check(h.c->held_surface_id.load() == 108, "108 is held");

    VASurfaceStatus st = VASurfaceSkipped;
    check(va::querySurfaceStatus(&h.ctx, 108, &st) == VA_STATUS_SUCCESS, "querySurfaceStatus succeeds");
    check(h.c->held_surface_id.load() == VA_INVALID_ID, "querySurfaceStatus flushes held surface");
    check(st == VASurfaceRendering || st == VASurfaceReady, "flushed held surface is in-flight or ready");
    // Advance FakeDevice and sync: confirms polling/sync progresses without deadlock.
    check(va::syncSurface(&h.ctx, 108) == VA_STATUS_SUCCESS, "sync after querySurfaceStatus flush succeeds");
    check(va::querySurfaceStatus(&h.ctx, 108, &st) == VA_STATUS_SUCCESS && st == VASurfaceReady,
        "flushed held surface transitions to VASurfaceReady without deadlock");
}

void test_export_surface_handle_flushes_held()
{
    Av1Harness h;
    h.fill_eight_slots();
    check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "9th frame deferred");
    check(h.c->held_surface_id.load() == 108, "108 is held");

    VADRMPRIMESurfaceDescriptor desc = {};
    const VAStatus st = va::exportSurfaceHandle(&h.ctx, 108, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &desc);
    check(st == VA_STATUS_SUCCESS, "exportSurfaceHandle on held surface succeeds");
    check(h.c->held_surface_id.load() == VA_INVALID_ID, "exportSurfaceHandle flushes held surface");
    check(desc.num_objects == 1 && desc.objects[0].fd >= 0, "exported valid DMA-BUF fd");
    if (desc.num_objects == 1 && desc.objects[0].fd >= 0)
        close(desc.objects[0].fd);
}

void test_begin_picture_reuse_flushes_held()
{
    Av1Harness h;
    h.fill_eight_slots();
    check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "9th frame deferred");
    check(h.c->held_surface_id.load() == 108, "108 is held");

    // Client starts a new picture on the same surface 108.
    auto key2 = av1_params(108, true, 0);
    check(h.submit_av1(key2) == VA_STATUS_SUCCESS, "reuse of held surface succeeds");
    check(h.c->held_surface_id.load() == VA_INVALID_ID, "held cleared after reuse");
    check(h.output_qbufs() == 10, "old held 108 flushed before new key frame on 108");
}

void test_destroy_surfaces_and_context_flush_held()
{
    // 1. destroySurfaces on held surface flushes it first.
    {
        Av1Harness h;
        h.fill_eight_slots();
        check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "9th frame deferred");
        VASurfaceID sid = 108;
        check(va::destroySurfaces(&h.ctx, &sid, 1) == VA_STATUS_SUCCESS, "destroySurfaces on held succeeds");
        check(h.c->held_surface_id.load() == VA_INVALID_ID, "destroySurfaces flushed held surface");
        check(h.output_qbufs() == 9, "destroySurfaces submitted held surface before erasing");
    }

    // 2. destroyContext with held surface flushes it cleanly before session->finish().
    {
        Av1Harness h;
        h.fill_eight_slots();
        check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "9th frame deferred");
        check(va::destroyContext(&h.ctx, h.ctx_id) == VA_STATUS_SUCCESS, "destroyContext with held succeeds");
        check(h.c->held_surface_id.load() == VA_INVALID_ID, "destroyContext flushed held surface");
        check(h.d.surfaces[108]->target->completed, "destroyContext drained flushed held surface to completion");
    }
}

void test_pre_exported_chrome_never_deferred()
{
    // Chrome pre-export: persistent_export=true, composed_export=false.
    Av1Harness h(/*persistent_export=*/true, /*composed_export=*/false);
    h.fill_eight_slots();
    check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "pre-exported 9th frame succeeds");
    check(h.c->held_surface_id.load() == VA_INVALID_ID, "pre-exported surface is never left held");
    check(h.output_qbufs() == 9, "pre-exported 9th frame submitted immediately");
    check(h.d.surfaces[108]->target->completed, "pre-exported 9th frame settled before vaEndPicture returned");
}

void test_composed_export_mpv_defers_and_flushes_on_export()
{
    // mpv --vo=dmabuf-wayland: persistent_export=true, composed_export=true.
    Av1Harness h(/*persistent_export=*/true, /*composed_export=*/true);
    h.fill_eight_slots();
    check(h.submit_av1(h.full_ninth(108)) == VA_STATUS_SUCCESS, "composed_export 9th frame succeeds");
    check(h.c->held_surface_id.load() == 108, "composed_export surface can defer into held_");
    VADRMPRIMESurfaceDescriptor desc = {};
    const VAStatus st = va::exportSurfaceHandle(&h.ctx, 108, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &desc);
    check(st == VA_STATUS_SUCCESS, "composed exportSurfaceHandle on held surface succeeds");
    check(h.c->held_surface_id.load() == VA_INVALID_ID, "composed exportSurfaceHandle flushed held surface");
    check(h.d.surfaces[108]->target->completed, "composed export settled held surface");
    if (desc.num_objects == 1 && desc.objects[0].fd >= 0)
        close(desc.objects[0].fd);
}

} // namespace

int main()
{
    test_fast_path_zero_replays();
    test_sync_surface_flushes_immediately();
    test_query_surface_status_flushes_no_deadlock();
    test_export_surface_handle_flushes_held();
    test_begin_picture_reuse_flushes_held();
    test_destroy_surfaces_and_context_flush_held();
    test_pre_exported_chrome_never_deferred();
    test_composed_export_mpv_defers_and_flushes_on_export();
    if (failures) {
        std::cerr << failures << " VA AV1 defer check(s) failed\n";
        return 1;
    }
    std::cout << "PASS va AV1 A2 defer and zero-wait flush contract\n";
    return 0;
}
