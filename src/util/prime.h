// SPDX-License-Identifier: MIT
//
// Client-supplied surface memory: a DRM_PRIME_2 descriptor or a PRIME_1
// buffer table. Device-free, so the rules can be tested without a node
// (docs/architecture.md §3.3).
//
// UBWC surfaces must match the kernel's four-plane Q08C layout exactly.
// Linear NV12/P010/BGRA/RGBA surfaces may carry any valid single-object pitch
// and plane offsets — including a chroma plane offset off the row grid
// (Mesa's freedreno places 1080p NV12 chroma on the next 4 KiB page boundary).
// Buffers matching the CAPTURE layout take zero-copy Import/encode; others
// publish via Copy on decode and stage on encode.

#pragma once

#include <cstdint>

extern "C" {
#include <libdrm/drm_fourcc.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
}

namespace iris {

// Byte geometry of one linear NV12/P010/RGB or compressed Q08C buffer.
struct PlaneLayout {
    // QCOM_COMPRESSED for the four-plane QC08C layout.
    uint64_t modifier = 0;
    unsigned data_offset = 0; // luma (or packed RGB) plane start in bytes
    unsigned stride = 0; // bytes per row, both planes (linear)
    unsigned storage_height = 0; // whole luma rows before the chroma plane (linear)
    unsigned chroma_skew = 0; // bytes between the last whole row slot and chroma (linear)
    unsigned chroma_offset = 0; // data_offset + stride * storage_height + chroma_skew (linear)
    unsigned size = 0; // whole allocation
    // Y meta, Y, UV meta, UV.
    struct Plane {
        unsigned offset = 0;
        unsigned pitch = 0;
        unsigned rows = 0;
    };
    Plane planes[4];
    unsigned plane_count = 0; // 0 for a linear layout
    bool compressed() const { return plane_count != 0; }
};

// The Q08C geometry for `width` x `height`.
PlaneLayout ubwc_layout(unsigned width, unsigned height);

// The CAPTURE layout for `fourcc` at `width` x `height`; the one definition
// of it (`iris_yuv_buffer_size_nv12`/`_p010`). Throws
// VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT for any other fourcc.
PlaneLayout plane_layout(uint32_t fourcc, unsigned width, unsigned height);

// Both return the layout the client's memory must have, or throw
// VA_STATUS_ERROR_INVALID_PARAMETER. `allocation` is the DMA-BUF's real
// length from lseek, or 0 when the kernel does not report one.
PlaneLayout validate_prime2(const VADRMPRIMESurfaceDescriptor& descriptor, unsigned width, unsigned height,
    uint32_t fourcc, uint64_t allocation);
PlaneLayout validate_prime1(const VASurfaceAttribExternalBuffers& buffers, unsigned width, unsigned height,
    uint32_t fourcc, uint64_t allocation);

} // namespace iris
