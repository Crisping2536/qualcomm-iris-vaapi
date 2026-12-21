// SPDX-License-Identifier: MIT

#include "prime.h"

#include "error.h"

extern "C" {
#include <libdrm/drm_fourcc.h>
}

namespace iris {

namespace {

struct Shape {
    uint32_t composed; // one layer carrying both planes (DRM_PRIME_2)
    uint32_t luma; // separate-plane layers (DRM_PRIME_2)
    uint32_t chroma;
    unsigned bytes_per_sample;
    unsigned pitch_alignment;
    bool single_plane;
};

Shape shape(uint32_t fourcc)
{
    if (fourcc == VA_FOURCC_NV12)
        return { DRM_FORMAT_NV12, DRM_FORMAT_R8, DRM_FORMAT_GR88, 1, 128, false };
    if (fourcc == VA_FOURCC_P010)
        return { DRM_FORMAT_P010, DRM_FORMAT_R16, DRM_FORMAT_GR1616, 2, 256, false };
    // Packed BGRA/RGBA surfaces: the video processor's overlay sources. VA's
    // FourCC names the bytes in memory order, DRM's names the little-endian
    // word, so BGRA is ARGB8888 and RGBA is ABGR8888.
    if (fourcc == VA_FOURCC_BGRA)
        return { DRM_FORMAT_ARGB8888, DRM_FORMAT_ARGB8888, 0, 4, 128, true };
    if (fourcc == VA_FOURCC_RGBA)
        return { DRM_FORMAT_ABGR8888, DRM_FORMAT_ABGR8888, 0, 4, 128, true };
    require(false, "surfaces are NV12, P010, BGRA or RGBA", VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    return {};
}

void check_size(uint64_t min_size, uint64_t claimed, uint64_t allocation)
{
    require(min_size <= 0xffffffffu && claimed <= 0xffffffffu, "imported surface is too large",
        VA_STATUS_ERROR_INVALID_PARAMETER);
    require(claimed >= min_size, "the imported descriptor is smaller than its planes",
        VA_STATUS_ERROR_INVALID_PARAMETER);
    require(!allocation || (allocation >= min_size && allocation >= claimed),
        "the imported DMA-BUF is smaller than its descriptor claims", VA_STATUS_ERROR_INVALID_PARAMETER);
}

// Validate a single-object linear NV12/P010 layout. Accepts both the exact
// Iris CAPTURE layout and general padded/page-aligned linear buffers (such as
// freedreno's 4 KiB-aligned 1080p GBM NV12, where chroma sits off the row
// grid). Import decode and direct encode still check exact CAPTURE alignment
// before handing the fd to the VPU.
PlaneLayout validate_linear_yuv(const Shape& s, unsigned width, unsigned height, const unsigned (&pitches)[2],
    const unsigned (&offsets)[2], uint64_t claimed, uint64_t allocation)
{
    const uint64_t row_bytes = static_cast<uint64_t>((width + 1) & ~1u) * s.bytes_per_sample;
    require(pitches[0] > 0 && pitches[0] == pitches[1] && pitches[0] >= row_bytes
            && pitches[0] % s.bytes_per_sample == 0,
        "imported luma and chroma planes must share a valid sample-aligned pitch",
        VA_STATUS_ERROR_INVALID_PARAMETER);
    require(offsets[0] % s.bytes_per_sample == 0 && offsets[1] % (s.bytes_per_sample * 2u) == 0,
        "imported plane offsets must be sample-aligned", VA_STATUS_ERROR_INVALID_PARAMETER);
    const uint64_t luma_end = static_cast<uint64_t>(offsets[0]) + static_cast<uint64_t>(pitches[0]) * height;
    require(offsets[1] >= luma_end, "imported chroma plane overlaps the luma plane",
        VA_STATUS_ERROR_INVALID_PARAMETER);
    const uint64_t luma_span = static_cast<uint64_t>(offsets[1]) - offsets[0];
    const uint64_t storage_height = luma_span / pitches[0];
    const uint64_t chroma_rows = (height + 1) / 2;
    const uint64_t min_size = static_cast<uint64_t>(offsets[1]) + chroma_rows * pitches[0];
    require(storage_height <= 0xffffffffu, "imported surface is too large", VA_STATUS_ERROR_INVALID_PARAMETER);
    check_size(min_size, claimed, allocation);

    PlaneLayout layout;
    layout.modifier = DRM_FORMAT_MOD_LINEAR;
    layout.data_offset = offsets[0];
    layout.stride = pitches[0];
    layout.storage_height = static_cast<unsigned>(storage_height);
    layout.chroma_skew = static_cast<unsigned>(luma_span % pitches[0]);
    layout.chroma_offset = offsets[1];
    layout.size = static_cast<unsigned>(claimed);
    return layout;
}

PlaneLayout validate_linear_packed(const Shape& s, unsigned width, unsigned height, unsigned pitch, unsigned offset,
    uint64_t claimed, uint64_t allocation)
{
    const uint64_t row_bytes = static_cast<uint64_t>(width) * s.bytes_per_sample;
    require(pitch >= row_bytes && pitch % s.bytes_per_sample == 0 && offset % s.bytes_per_sample == 0,
        "imported packed layer must use a valid pixel-aligned pitch and offset",
        VA_STATUS_ERROR_INVALID_PARAMETER);
    const uint64_t min_size = static_cast<uint64_t>(offset) + static_cast<uint64_t>(pitch) * height;
    check_size(min_size, claimed, allocation);

    PlaneLayout layout;
    layout.modifier = DRM_FORMAT_MOD_LINEAR;
    layout.data_offset = offset;
    layout.stride = pitch;
    layout.storage_height = height;
    layout.chroma_offset = static_cast<unsigned>(min_size);
    layout.size = static_cast<unsigned>(claimed);
    return layout;
}

unsigned align_up(unsigned value, unsigned alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

unsigned div_round_up(unsigned value, unsigned divisor)
{
    return (value + divisor - 1) / divisor;
}

} // namespace

PlaneLayout ubwc_layout(unsigned width, unsigned height)
{
    // iris_yuv_buffer_size_qc08c(), byte for byte: Y meta, Y, UV meta, UV,
    // each rounded to 4 KiB.
    require(width && height, "surface geometry", VA_STATUS_ERROR_INVALID_PARAMETER);
    PlaneLayout layout;
    layout.modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;
    layout.plane_count = 4;
    const unsigned y_meta_pitch = align_up(div_round_up(width, 32), 64);
    const unsigned y_meta_rows = align_up(div_round_up(height, 8), 16);
    const unsigned y_meta = align_up(y_meta_pitch * y_meta_rows, 4096);
    const unsigned y_pitch = align_up(width, 128);
    const unsigned y_rows = align_up(height, 32);
    const unsigned y_plane = align_up(y_pitch * y_rows, 4096);
    const unsigned uv_meta_pitch = align_up(div_round_up(width / 2, 16), 64);
    const unsigned uv_meta_rows = align_up(div_round_up(height / 2, 8), 16);
    const unsigned uv_meta = align_up(uv_meta_pitch * uv_meta_rows, 4096);
    const unsigned uv_pitch = align_up(width, 128);
    const unsigned uv_rows = align_up(height / 2, 32);
    const unsigned uv_plane = align_up(uv_pitch * uv_rows, 4096);
    layout.planes[0] = { 0, y_meta_pitch, y_meta_rows };
    layout.planes[1] = { y_meta, y_pitch, y_rows };
    layout.planes[2] = { y_meta + y_plane, uv_meta_pitch, uv_meta_rows };
    layout.planes[3] = { y_meta + y_plane + uv_meta, uv_pitch, uv_rows };
    const uint64_t total = static_cast<uint64_t>(y_meta) + y_plane + uv_meta + uv_plane;
    const uint64_t rounded = (total + 4095) & ~static_cast<uint64_t>(4095);
    require(rounded <= 0xffffffffu, "surface geometry", VA_STATUS_ERROR_INVALID_PARAMETER);
    layout.size = static_cast<unsigned>(rounded);
    return layout;
}

PlaneLayout plane_layout(uint32_t fourcc, unsigned width, unsigned height)
{
    // The Iris CAPTURE layout (iris_buffer.c, iris_yuv_buffer_size_nv12 /
    // _p010): luma pitch aligned to 128 (256 for P010), luma scanlines to
    // 32, chroma pitch equal to luma, chroma scanlines to 16, chroma
    // directly after the luma plane.
    const Shape s = shape(fourcc);
    PlaneLayout layout;
    layout.stride = (width * s.bytes_per_sample + s.pitch_alignment - 1) & ~(s.pitch_alignment - 1);
    layout.storage_height = (height + 31) & ~31u;
    layout.chroma_offset = layout.stride * layout.storage_height;
    uint64_t total = static_cast<uint64_t>(layout.chroma_offset);
    if (!s.single_plane) {
        const unsigned chroma_rows = (((height + 1) / 2) + 15) & ~15u;
        total += static_cast<uint64_t>(layout.stride) * chroma_rows;
    }
    require(width && height && total <= 0xffffffffu, "surface geometry", VA_STATUS_ERROR_INVALID_PARAMETER);
    layout.size = static_cast<unsigned>(total);
    return layout;
}

PlaneLayout validate_prime2(const VADRMPRIMESurfaceDescriptor& descriptor, unsigned width, unsigned height,
    uint32_t fourcc, uint64_t allocation)
{
    const Shape s = shape(fourcc);
    require(descriptor.fourcc == fourcc && descriptor.width == width && descriptor.height == height,
        "the imported descriptor does not match the requested format and size", VA_STATUS_ERROR_INVALID_PARAMETER);
    require(descriptor.num_objects == 1 && descriptor.objects[0].fd >= 0,
        "import requires exactly one DMA-BUF object", VA_STATUS_ERROR_INVALID_PARAMETER);
    require(descriptor.objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR
            || descriptor.objects[0].drm_format_modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED,
        "import requires a linear or QCOM-compressed DMA-BUF", VA_STATUS_ERROR_INVALID_PARAMETER);
    if (descriptor.objects[0].drm_format_modifier == DRM_FORMAT_MOD_QCOM_COMPRESSED) {
        // The four Q08C planes in the kernel's order, one layer each. Any
        // other layout would hand the firmware the wrong memory.
        require(fourcc == VA_FOURCC_NV12, "only NV12 has a UBWC layout", VA_STATUS_ERROR_INVALID_PARAMETER);
        const PlaneLayout layout = ubwc_layout(width, height);
        require(descriptor.num_layers == 4, "a UBWC surface has four planes",
            VA_STATUS_ERROR_INVALID_PARAMETER);
        for (unsigned i = 0; i < 4; ++i) {
            const auto& layer = descriptor.layers[i];
            require(layer.drm_format == DRM_FORMAT_R8 && layer.num_planes == 1
                    && layer.object_index[0] == 0 && layer.pitch[0] == layout.planes[i].pitch
                    && layer.offset[0] == layout.planes[i].offset,
                "the UBWC layers must be the Q08C meta/luma planes at the kernel offsets",
                VA_STATUS_ERROR_INVALID_PARAMETER);
        }
        check_size(layout.size, descriptor.objects[0].size, allocation);
        return layout;
    }

    unsigned pitches[2] = {};
    unsigned offsets[2] = {};
    if (s.single_plane) {
        // One packed layer, one plane, nothing to place after it.
        require(descriptor.num_layers == 1 && descriptor.layers[0].drm_format == s.composed
                && descriptor.layers[0].num_planes == 1 && !descriptor.layers[0].object_index[0],
            "the imported layer must be one packed BGRA/RGBA plane", VA_STATUS_ERROR_INVALID_PARAMETER);
        return validate_linear_packed(s, width, height, descriptor.layers[0].pitch[0], descriptor.layers[0].offset[0],
            descriptor.objects[0].size, allocation);
    }
    if (descriptor.num_layers == 1) {
        const auto& layer = descriptor.layers[0];
        require(layer.drm_format == s.composed && layer.num_planes == 2 && !layer.object_index[0]
                && !layer.object_index[1],
            "the imported layer must carry both planes of one NV12/P010 object", VA_STATUS_ERROR_INVALID_PARAMETER);
        for (unsigned i = 0; i < 2; ++i) {
            pitches[i] = layer.pitch[i];
            offsets[i] = layer.offset[i];
        }
    } else {
        require(descriptor.num_layers == 2 && descriptor.layers[0].drm_format == s.luma
                && descriptor.layers[1].drm_format == s.chroma,
            "the imported layers must be the luma and chroma planes of one object",
            VA_STATUS_ERROR_INVALID_PARAMETER);
        for (unsigned i = 0; i < 2; ++i) {
            require(descriptor.layers[i].num_planes == 1 && descriptor.layers[i].object_index[0] == 0,
                "each imported layer must name the single object", VA_STATUS_ERROR_INVALID_PARAMETER);
            pitches[i] = descriptor.layers[i].pitch[0];
            offsets[i] = descriptor.layers[i].offset[0];
        }
    }

    return validate_linear_yuv(s, width, height, pitches, offsets, descriptor.objects[0].size, allocation);
}

PlaneLayout validate_prime1(const VASurfaceAttribExternalBuffers& buffers, unsigned width, unsigned height,
    uint32_t fourcc, uint64_t allocation)
{
    const Shape s = shape(fourcc);
    require(buffers.pixel_format == fourcc && buffers.width == width && buffers.height == height,
        "the imported descriptor does not match the requested format and size", VA_STATUS_ERROR_INVALID_PARAMETER);
    require(buffers.num_buffers == 1 && buffers.buffers && buffers.buffers[0],
        "import requires exactly one DMA-BUF", VA_STATUS_ERROR_INVALID_PARAMETER);
    require(!(buffers.flags & VA_SURFACE_EXTBUF_DESC_ENABLE_TILING),
        "import requires a linear DMA-BUF", VA_STATUS_ERROR_INVALID_PARAMETER);
    if (s.single_plane) {
        return validate_linear_packed(
            s, width, height, buffers.pitches[0], buffers.offsets[0], buffers.data_size, allocation);
    }
    unsigned pitches[2] = {
        buffers.pitches[0],
        buffers.num_planes >= 2 && buffers.pitches[1] ? buffers.pitches[1] : buffers.pitches[0],
    };
    unsigned offsets[2] = { buffers.offsets[0], 0 };
    if (buffers.num_planes >= 2) {
        offsets[1] = buffers.offsets[1];
    } else {
        const uint64_t aligned_rows = (height + 31u) & ~31u;
        const uint64_t default_chroma = static_cast<uint64_t>(offsets[0]) + aligned_rows * pitches[0];
        require(default_chroma <= 0xffffffffu, "imported surface is too large", VA_STATUS_ERROR_INVALID_PARAMETER);
        offsets[1] = static_cast<unsigned>(default_chroma);
    }
    return validate_linear_yuv(s, width, height, pitches, offsets, buffers.data_size, allocation);
}

} // namespace iris
