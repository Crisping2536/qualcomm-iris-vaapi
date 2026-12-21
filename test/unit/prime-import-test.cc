// SPDX-License-Identifier: MIT
//
// The client-memory import rules (docs/architecture.md §3.3): a DRM_PRIME_2
// descriptor or a PRIME_1 buffer table is accepted only when it describes
// the CAPTURE layout the firmware writes, and the layout it produces is the
// same one stable buffers allocate. No hardware and no libva display: the
// validator is device-free on purpose.

#include "../../src/iris/alloc.h"
#include "../../src/iris/publish.h"
#include "../../src/util/error.h"
#include "../../src/util/prime.h"

#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

extern "C" {
#include <libdrm/drm_fourcc.h>
#include <sys/mman.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
}

namespace {

int failures = 0;

void check(bool condition, const std::string& what)
{
    if (!condition) {
        std::printf("FAIL %s\n", what.c_str());
        ++failures;
    }
}

// The VA status a validator throws, or -1 for "accepted".
template <typename Validate> VAStatus status_of(Validate&& validate)
{
    try {
        validate();
        return static_cast<VAStatus>(-1);
    } catch (const iris::Error& error) {
        return error.status;
    }
}

constexpr unsigned width = 1920;
constexpr unsigned height = 1080;

uintptr_t prime1_fd = 5;

VADRMPRIMESurfaceDescriptor prime2(uint32_t fourcc)
{
    const iris::PlaneLayout planes = iris::plane_layout(fourcc, width, height);
    VADRMPRIMESurfaceDescriptor descriptor = {};
    descriptor.fourcc = fourcc;
    descriptor.width = width;
    descriptor.height = height;
    descriptor.num_objects = 1;
    descriptor.objects[0].fd = 3;
    descriptor.objects[0].size = planes.size;
    descriptor.objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
    descriptor.num_layers = 1;
    const bool p010 = fourcc == VA_FOURCC_P010;
    descriptor.layers[0].drm_format = p010 ? DRM_FORMAT_P010 : DRM_FORMAT_NV12;
    descriptor.layers[0].num_planes = 2;
    descriptor.layers[0].object_index[0] = 0;
    descriptor.layers[0].object_index[1] = 0;
    for (unsigned i = 0; i < 2; ++i) {
        descriptor.layers[0].pitch[i] = planes.stride;
        descriptor.layers[0].offset[i] = i ? planes.chroma_offset : 0;
    }
    return descriptor;
}

// The two-layer form a compositor emits: luma plane and chroma plane named
// separately, both in the same object.
VADRMPRIMESurfaceDescriptor split_layers(const VADRMPRIMESurfaceDescriptor& composed)
{
    VADRMPRIMESurfaceDescriptor descriptor = composed;
    const bool p010 = composed.fourcc == VA_FOURCC_P010;
    descriptor.num_layers = 2;
    std::memset(descriptor.layers, 0, sizeof(descriptor.layers));
    descriptor.layers[0].drm_format = p010 ? DRM_FORMAT_R16 : DRM_FORMAT_R8;
    descriptor.layers[1].drm_format = p010 ? DRM_FORMAT_GR1616 : DRM_FORMAT_GR88;
    for (unsigned i = 0; i < 2; ++i) {
        descriptor.layers[i].num_planes = 1;
        descriptor.layers[i].object_index[0] = 0;
        descriptor.layers[i].pitch[0] = composed.layers[0].pitch[i];
        descriptor.layers[i].offset[0] = composed.layers[0].offset[i];
    }
    return descriptor;
}

VASurfaceAttribExternalBuffers prime1(uint32_t fourcc)
{
    const iris::PlaneLayout planes = iris::plane_layout(fourcc, width, height);
    VASurfaceAttribExternalBuffers buffers = {};
    buffers.pixel_format = fourcc;
    buffers.width = width;
    buffers.height = height;
    buffers.data_size = planes.size;
    buffers.num_planes = 2;
    buffers.pitches[0] = planes.stride;
    buffers.pitches[1] = planes.stride;
    buffers.offsets[1] = planes.chroma_offset;
    buffers.num_buffers = 1;
    buffers.buffers = &prime1_fd;
    return buffers;
}

void test_layout_is_shared()
{
    // One definition of the CAPTURE layout: what an import accepts is what a
    // stable buffer (Chrome's allocation) already has.
    for (uint32_t fourcc : { VA_FOURCC_NV12, VA_FOURCC_P010 }) {
        for (const auto& size : { std::pair<unsigned, unsigned> { 1280, 720 },
                 std::pair<unsigned, unsigned> { 1920, 1080 }, std::pair<unsigned, unsigned> { 3840, 2176 } }) {
            const iris::PlaneLayout planes = iris::plane_layout(fourcc, size.first, size.second);
            const iris::Layout stable = iris::stable_layout(fourcc, size.first, size.second);
            check(planes.stride == stable.stride && planes.chroma_offset == stable.chroma_offset(),
                "plane_layout and stable_layout disagree");
            check(planes.size <= stable.size && stable.size - planes.size < 4096,
                "the stable buffer must be the plane bytes rounded up to 4 KiB");
            check(stable.size % 4096 == 0 && planes.stride % (fourcc == VA_FOURCC_P010 ? 256u : 128u) == 0,
                "alignment");
        }
    }
    check(status_of([] { return iris::plane_layout(VA_FOURCC_YV12, 16, 16); })
            == VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT,
        "an unsupported fourcc is refused");
}

void test_prime2_accepts_the_capture_layout()
{
    for (uint32_t fourcc : { VA_FOURCC_NV12, VA_FOURCC_P010 }) {
        const iris::PlaneLayout expected = iris::plane_layout(fourcc, width, height);
        const VADRMPRIMESurfaceDescriptor composed = prime2(fourcc);
        const std::optional<iris::PlaneLayout> given = [&]() -> std::optional<iris::PlaneLayout> {
            try {
                return iris::validate_prime2(composed, width, height, fourcc, composed.objects[0].size);
            } catch (const iris::Error&) {
                return std::nullopt;
            }
        }();
        check(given && given->stride == expected.stride && given->chroma_offset == expected.chroma_offset,
            "a composed-layer descriptor in the CAPTURE layout is accepted");

        const VADRMPRIMESurfaceDescriptor split = split_layers(composed);
        check(status_of([&] { return iris::validate_prime2(split, width, height, fourcc, split.objects[0].size); })
                == -1,
            "a two-layer descriptor in the CAPTURE layout is accepted");
        // An allocation larger than the planes (a driver-allocated buffer
        // rounded to 4 KiB, or our own export round trip) is fine.
        check(status_of([&] {
                  return iris::validate_prime2(composed, width, height, fourcc, iris::stable_layout(fourcc, width, height).size);
              })
                == -1,
            "a larger allocation than the planes is accepted");
    }
}

void test_prime2_rejections()
{
    const uint32_t fourcc = VA_FOURCC_NV12;
    const unsigned invalid = VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto status = [](VADRMPRIMESurfaceDescriptor descriptor, unsigned width_in = width,
                            unsigned height_in = height, uint64_t allocation = 0) {
        if (!allocation)
            allocation = descriptor.objects[0].size;
        return status_of([&] { return iris::validate_prime2(descriptor, width_in, height_in, fourcc, allocation); });
    };

    check(status(prime2(VA_FOURCC_P010)) == invalid, "a descriptor for another fourcc is refused");

    VADRMPRIMESurfaceDescriptor descriptor = prime2(fourcc);
    descriptor.width = 1920 - 16;
    check(status(descriptor) == invalid, "a descriptor for another width is refused");
    descriptor = prime2(fourcc);
    descriptor.num_objects = 2;
    check(status(descriptor) == invalid, "two objects are refused");
    descriptor = prime2(fourcc);
    descriptor.objects[0].fd = -1;
    check(status(descriptor) == invalid, "a descriptor without an fd is refused");
    descriptor = prime2(fourcc);
    descriptor.objects[0].drm_format_modifier = 0x1000000000000001ull; // tiled
    check(status(descriptor) == invalid, "a tiled modifier is refused");
    descriptor = prime2(fourcc);
    descriptor.num_layers = 0;
    check(status(descriptor) == invalid, "no layers is refused");
    descriptor = split_layers(prime2(fourcc));
    std::swap(descriptor.layers[0].drm_format, descriptor.layers[1].drm_format);
    check(status(descriptor) == invalid, "luma and chroma layers in the wrong order are refused");
    descriptor = prime2(fourcc);
    descriptor.layers[0].pitch[0] = width - 16;
    descriptor.layers[0].pitch[1] = width - 16;
    check(status(descriptor) == invalid, "a pitch narrower than the picture width is refused");
    descriptor = prime2(fourcc);
    descriptor.layers[0].pitch[1] = 2048;
    check(status(descriptor) == invalid, "a chroma pitch that differs from luma is refused");
    descriptor = prime2(fourcc);
    descriptor.layers[0].offset[1] = width * (height - 16);
    check(status(descriptor) == invalid, "chroma overlapping the luma plane is refused");
    descriptor = prime2(fourcc);
    descriptor.layers[0].offset[1] += 1;
    check(status(descriptor) == invalid, "unaligned chroma offset is refused");
    descriptor = prime2(fourcc);
    descriptor.objects[0].size = descriptor.layers[0].offset[1] + width * (height / 2) - 4096;
    check(status(descriptor) == invalid, "a descriptor smaller than its planes is refused");
    descriptor = prime2(fourcc);
    check(status(descriptor, width, height, descriptor.objects[0].size - 1) == invalid,
        "an allocation smaller than the descriptor claims is refused");
}

// Mesa's freedreno places a linear 1080p NV12 chroma plane on the next 4 KiB
// page boundary after luma (offset 2076672 = 1081.6 rows, chroma_skew = 1152).
// Accept it (along with padded pitches and non-zero luma offsets) so Copy,
// VPP and staged encoding work without rejecting Chromium's GBM surfaces.
void test_linear_skewed_and_padded_imports()
{
    VADRMPRIMESurfaceDescriptor freedreno = prime2(VA_FOURCC_NV12);
    freedreno.layers[0].pitch[0] = 1920;
    freedreno.layers[0].pitch[1] = 1920;
    freedreno.layers[0].offset[0] = 0;
    freedreno.layers[0].offset[1] = 2076672; // align_up(1920 * 1080, 4096)
    freedreno.objects[0].size = 3117056; // align_up(2076672 + 1920 * 540, 4096)
    const iris::PlaneLayout skewed
        = iris::validate_prime2(freedreno, width, height, VA_FOURCC_NV12, freedreno.objects[0].size);
    check(skewed.data_offset == 0 && skewed.stride == 1920 && skewed.storage_height == 1081
            && skewed.chroma_skew == 1152 && skewed.chroma_offset == 2076672 && skewed.size == 3117056,
        "freedreno 1080p page-aligned NV12 imports with exact chroma_skew");
    check(status_of([&] {
              return iris::validate_prime2(split_layers(freedreno), width, height, VA_FOURCC_NV12,
                  freedreno.objects[0].size);
          }) == -1,
        "split-layer freedreno 1080p page-aligned NV12 imports");

    VADRMPRIMESurfaceDescriptor padded = prime2(VA_FOURCC_NV12);
    padded.layers[0].pitch[0] = 2048;
    padded.layers[0].pitch[1] = 2048;
    padded.layers[0].offset[0] = 4096;
    padded.layers[0].offset[1] = 4096 + 2048 * 1080 + 64;
    padded.objects[0].size = padded.layers[0].offset[1] + 2048 * 540;
    const iris::PlaneLayout pl
        = iris::validate_prime2(padded, width, height, VA_FOURCC_NV12, padded.objects[0].size);
    check(pl.data_offset == 4096 && pl.stride == 2048 && pl.storage_height == 1080 && pl.chroma_skew == 64
            && pl.chroma_offset == padded.layers[0].offset[1],
        "padded pitch and non-zero luma offset import cleanly");

    // Adreno GPU copy 64-byte alignment rule.
    iris::Layout aligned = iris::stable_layout(VA_FOURCC_NV12, 1920, 1080);
    check(iris::gpu_copy_aligned(aligned), "standard CAPTURE layout is 64-byte aligned for GPU copy");
    iris::Layout bad_pitch = aligned;
    bad_pitch.stride = 1924;
    check(!iris::gpu_copy_aligned(bad_pitch), "non-64-byte pitch falls back to CPU copy");
    iris::Layout bad_y = aligned;
    bad_y.data_offset = 16;
    check(!iris::gpu_copy_aligned(bad_y), "non-64-byte luma offset falls back to CPU copy");
    iris::Layout bad_uv = aligned;
    bad_uv.chroma_skew = 16;
    check(!iris::gpu_copy_aligned(bad_uv), "non-64-byte chroma offset falls back to CPU copy");
    iris::Layout ok_skew = aligned;
    ok_skew.storage_height = 1081;
    ok_skew.chroma_skew = 1152; // 2076672 % 64 == 0
    check(iris::gpu_copy_aligned(ok_skew), "page-aligned freedreno chroma offset stays 64-byte aligned");

    // End-to-end staging copy from a skewed linear buffer into a CAPTURE layout.
    const unsigned w = 64, h = 36;
    iris::Layout src_layout;
    src_layout.fourcc = VA_FOURCC_NV12;
    src_layout.width = w;
    src_layout.height = h;
    src_layout.stride = 68; // intentionally not 64-byte aligned
    src_layout.data_offset = 16;
    src_layout.storage_height = 36;
    src_layout.chroma_skew = 24;
    src_layout.size = src_layout.chroma_offset() + src_layout.stride * (h / 2);

    const int src_fd = memfd_create("skew-src", MFD_CLOEXEC);
    const int dst_fd = memfd_create("skew-dst", MFD_CLOEXEC);
    check(src_fd >= 0 && dst_fd >= 0, "memfd allocation for staging copy test");
    if (src_fd >= 0 && dst_fd >= 0) {
        const iris::Layout dst_layout = iris::stable_layout(VA_FOURCC_NV12, w, h);
        check(ftruncate(src_fd, src_layout.size) == 0 && ftruncate(dst_fd, dst_layout.size) == 0,
            "ftruncate staging test buffers");
        auto* src_mem = static_cast<uint8_t*>(
            mmap(nullptr, src_layout.size, PROT_READ | PROT_WRITE, MAP_SHARED, src_fd, 0));
        check(src_mem != MAP_FAILED, "mmap staging source");
        if (src_mem != MAP_FAILED) {
            std::memset(src_mem, 0xEE, src_layout.size);
            for (unsigned y = 0; y < h; ++y)
                for (unsigned x = 0; x < w; ++x)
                    src_mem[src_layout.data_offset + y * src_layout.stride + x] = static_cast<uint8_t>((y * 7 + x) & 0xff);
            for (unsigned y = 0; y < h / 2; ++y)
                for (unsigned x = 0; x < w; ++x)
                    src_mem[src_layout.chroma_offset() + y * src_layout.stride + x]
                        = static_cast<uint8_t>((0x80 + y * 5 + x) & 0xff);
            munmap(src_mem, src_layout.size);

            iris::StableBuffer dst(dst_fd, dst_layout.size, iris::MemoryOrigin::DmaHeap, dst_layout);
            iris::copy_linear_dmabuf(src_fd, src_layout, src_layout.size, dst);
            uint8_t* dst_mem = dst.map();
            bool ok = true;
            for (unsigned y = 0; y < h && ok; ++y)
                for (unsigned x = 0; x < w && ok; ++x)
                    ok = dst_mem[y * dst_layout.stride + x] == static_cast<uint8_t>((y * 7 + x) & 0xff);
            for (unsigned y = 0; y < h / 2 && ok; ++y)
                for (unsigned x = 0; x < w && ok; ++x)
                    ok = dst_mem[dst_layout.chroma_offset() + y * dst_layout.stride + x]
                        == static_cast<uint8_t>((0x80 + y * 5 + x) & 0xff);
            check(ok, "copy_linear_dmabuf reproduces every Y and UV byte from a skewed buffer");
        } else {
            close(dst_fd);
        }
        close(src_fd);
    }
}

// The kernel's QC08C layout (iris_yuv_buffer_size_qc08c): four 4 KiB-aligned
// planes — Y meta, Y, UV meta, UV — and the export side hands them out as
// four R8 layers. The numbers below are the kernel's formula, not ours.
void test_ubwc_layout()
{
    struct Case {
        unsigned width, height, size;
        unsigned plane_pitch[4];
        unsigned plane_offset[4];
    };
    const Case cases[] = {
        { 1920, 1080, 3153920, { 64, 1920, 64, 1920 }, { 0, 12288, 2101248, 2109440 } },
        { 1280, 720, 1445888, { 64, 1280, 64, 1280 }, { 0, 8192, 950272, 954368 } },
        { 3840, 2160, 12591104, { 128, 3840, 128, 3840 }, { 0, 36864, 8392704, 8413184 } },
    };
    for (const Case& c : cases) {
        const iris::PlaneLayout layout = iris::ubwc_layout(c.width, c.height);
        check(layout.modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED && layout.plane_count == 4,
            "UBWC reports four planes under the QCOM_COMPRESSED modifier");
        check(layout.size == c.size, "the UBWC total matches the kernel's sizeimage");
        for (unsigned i = 0; i < 4; ++i) {
            check(layout.planes[i].pitch == c.plane_pitch[i] && layout.planes[i].offset == c.plane_offset[i],
                "a UBWC plane is at the kernel's offset and pitch");
            check(layout.planes[i].offset % 4096 == 0, "every UBWC plane starts on a page");
        }
    }
}

void test_ubwc_import()
{
    const auto compressed = [](unsigned width_in = width, unsigned height_in = height) {
        const iris::PlaneLayout planes = iris::ubwc_layout(width_in, height_in);
        VADRMPRIMESurfaceDescriptor descriptor = {};
        descriptor.fourcc = VA_FOURCC_NV12;
        descriptor.width = width_in;
        descriptor.height = height_in;
        descriptor.num_objects = 1;
        descriptor.objects[0].fd = 3;
        descriptor.objects[0].size = planes.size;
        descriptor.objects[0].drm_format_modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;
        descriptor.num_layers = 4;
        for (unsigned i = 0; i < 4; ++i) {
            descriptor.layers[i].drm_format = DRM_FORMAT_R8;
            descriptor.layers[i].num_planes = 1;
            descriptor.layers[i].object_index[0] = 0;
            descriptor.layers[i].pitch[0] = planes.planes[i].pitch;
            descriptor.layers[i].offset[0] = planes.planes[i].offset;
        }
        return descriptor;
    };
    const unsigned invalid = VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto status = [](VADRMPRIMESurfaceDescriptor descriptor, uint32_t fourcc_in = VA_FOURCC_NV12,
                            uint64_t allocation = 0) {
        if (!allocation)
            allocation = descriptor.objects[0].size;
        return status_of(
            [&] { return iris::validate_prime2(descriptor, width, height, fourcc_in, allocation); });
    };

    check(status(compressed()) == -1, "a Q08C descriptor in the kernel layout is accepted");
    VADRMPRIMESurfaceDescriptor descriptor = compressed();
    descriptor.num_layers = 2;
    check(status(descriptor) == invalid, "a UBWC descriptor with two layers is refused");
    descriptor = compressed();
    descriptor.layers[2].offset[0] += 4096;
    check(status(descriptor) == invalid, "a UBWC plane at the wrong offset is refused");
    descriptor = compressed();
    descriptor.layers[3].pitch[0] = 1920 + 128;
    check(status(descriptor) == invalid, "a UBWC plane at the wrong pitch is refused");
    descriptor = compressed();
    descriptor.layers[0].drm_format = DRM_FORMAT_GR88;
    check(status(descriptor) == invalid, "a UBWC meta plane named as chroma is refused");
    descriptor = compressed();
    descriptor.objects[0].size -= 4096;
    check(status(descriptor) == invalid, "a UBWC object smaller than its planes is refused");
    check(status(compressed(), VA_FOURCC_P010) == invalid, "UBWC is NV12 only (P010 has no compressed format)");
    // A four-layer descriptor under the linear modifier is not an NV12
    // layout: the linear branch accepts one composed or two split layers.
    descriptor = compressed();
    descriptor.objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
    check(status(descriptor) == invalid, "four layers under the linear modifier are refused");
}

void test_prime1()
{
    const uint32_t fourcc = VA_FOURCC_NV12;
    const unsigned invalid = VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto status = [](VASurfaceAttribExternalBuffers buffers, uint64_t allocation = 0) {
        if (!allocation)
            allocation = buffers.data_size;
        return status_of([&] { return iris::validate_prime1(buffers, width, height, fourcc, allocation); });
    };

    check(status(prime1(fourcc)) == -1, "a PRIME_1 buffer in the CAPTURE layout is accepted");
    check(status(prime1(VA_FOURCC_P010)) == invalid, "a PRIME_1 buffer for another fourcc is refused");

    VASurfaceAttribExternalBuffers buffers = prime1(fourcc);
    buffers.flags = VA_SURFACE_EXTBUF_DESC_ENABLE_TILING;
    check(status(buffers) == invalid, "a tiled PRIME_1 buffer is refused");
    buffers = prime1(fourcc);
    buffers.pitches[0] = 2048;
    buffers.pitches[1] = 2048;
    buffers.offsets[0] = 4096;
    buffers.offsets[1] = 4096 + 2048 * 1080 + 64;
    buffers.data_size = buffers.offsets[1] + 2048 * 540;
    check(status(buffers) == -1, "a PRIME_1 buffer with padded pitch and skewed chroma is accepted");
    buffers = prime1(fourcc);
    buffers.pitches[0] = width - 16;
    buffers.pitches[1] = width - 16;
    check(status(buffers) == invalid, "a PRIME_1 pitch narrower than the width is refused");
    buffers = prime1(fourcc);
    buffers.offsets[1] = width * (height - 16);
    check(status(buffers) == invalid, "PRIME_1 chroma overlapping luma is refused");
    buffers = prime1(fourcc);
    buffers.num_buffers = 2;
    check(status(buffers) == invalid, "two PRIME_1 buffers are refused");
    buffers = prime1(fourcc);
    buffers.data_size = buffers.offsets[1] + width * (height / 2) - 4096;
    check(status(buffers) == invalid, "a PRIME_1 table smaller than its planes is refused");
}

} // namespace

int main()
{
    test_layout_is_shared();
    test_prime2_accepts_the_capture_layout();
    test_prime2_rejections();
    test_linear_skewed_and_padded_imports();
    test_ubwc_layout();
    test_ubwc_import();
    test_prime1();
    if (failures) {
        std::printf("FAILED %d check(s)\n", failures);
        return 1;
    }
    std::printf("PASS prime-import\n");
    return 0;
}
