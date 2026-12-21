// SPDX-License-Identifier: MIT
//
// One Iris stateful decode session per VA context: the only object that
// sequences ioctls (docs/architecture.md §4). It owns the OUTPUT and
// CAPTURE pools, associates completions to callers by token, and publishes
// through the policy the caller chose per target.

#pragma once

#include "alloc.h"
#include "device.h"
#include "publish.h"
#include "slots.h"

#include "../util/options.h"
#include "../util/trace.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>

namespace iris {

enum class SessionMode { DecodeOrder, DisplayOrder };

enum class SessionState {
    Configured, // OUTPUT streaming, waiting for the first SOURCE_CHANGE
    Streaming, // both queues live
    Draining, // STOP issued, waiting for LAST
    RestartPending, // LAST seen; START not yet issued
    Reconfiguring, // resolution change: CAPTURE torn down, waiting to re-enter Streaming
    Finished, // final drain done, nothing more accepted
    Failed, // firmware or ioctl error; every pending target failed
};

// What the caller wants done with a completed frame for one target.
//   Direct: the target takes the CAPTURE slot itself (zero copies).
//   Copy:   the completion is copied into the target's StableBuffer.
//   Import: the target's StableBuffer is queued into CAPTURE for this
//           picture and the firmware decodes straight into it (zero copies
//           for a client that pre-exports, like Chrome). Needs decode-order
//           output and a pool in Import memory; the session degrades it to
//           Copy when either is missing.
enum class Publish { Direct, Copy, Import };

// A decode target: one VA surface, as far as the session is concerned.
struct Target {
    uint64_t token = 0;
    bool pending = false;
    // When the access unit reached the OUTPUT queue. The capture record's
    // latency_us is the distance to the completion, which is the number a
    // client can act on and the same shape the encoder traces.
    std::chrono::steady_clock::time_point submitted_at;
    // Filled by the session on completion.
    FrameRef frame; // Direct: the held CAPTURE slot
    bool completed = false;
    bool error = false;
    // The picture is decoded but never displayed (AV1 show_frame=0). The
    // node returns it without pixels, and that is not a decode failure.
    bool hidden = false;
    // How many CAPTURE completions this picture produces. A VP9 alt-ref
    // superframe is one VA picture the firmware decodes as two, and it wants
    // a buffer for each half before it returns the first, so an Import pool
    // queues this target's client buffer once per completion. The session
    // also uses this count to attribute the first invisible half of a
    // two-completion unit when both halves have the NOSHOW shape.
    unsigned completions = 1;
    // NOSHOW (ERROR, no picture-type bit, no payload) completions already
    // consumed as the invisible half of this picture's install unit. Only
    // the first one is invisible: the second is the client's own picture.
    unsigned invisible = 0;
    Publish publish = Publish::Direct;
    StableBuffer* destination = nullptr; // Copy / Import: where pixels go
    // The client destroyed the surface while this picture was still with the
    // firmware. Under Import the picture already has its buffer in the
    // firmware's hands, so it completes normally and the pixels stay where
    // the client put them; `destination` is never touched on that path, which
    // is what makes it safe to keep a copy of the target here after the
    // surface is gone.
    bool detached = false;
    unsigned width = 0, height = 0;
    // VA fourcc of the target surface (NV12 or P010). The first submitted
    // target fixes the session's CAPTURE format: a VA client may create its
    // config without an RT format attribute and declare 10-bit only through
    // its surfaces (FFmpeg does).
    uint32_t fourcc = 0;
    // QCOM_COMPRESSED makes the CAPTURE format Q08C.
    uint64_t modifier = 0;
};

// The session, the surface and this driver's own retained copy each hold the
// target through a shared pointer, so a completion that is still running
// past forget() cannot read a destroyed target.
using TargetPtr = std::shared_ptr<Target>;

struct SessionConfig {
    uint32_t codec_pixelformat = 0; // V4L2_PIX_FMT_H264 / HEVC / VP9 / AV1
    uint32_t capture_fourcc = 0; // VA_FOURCC_NV12 or P010
    // QCOM_COMPRESSED when the client's surfaces are UBWC.
    uint64_t capture_modifier = 0;
    unsigned width = 0, height = 0;
    unsigned surface_count = 0; // the client's pool size, for CAPTURE sizing
    unsigned output_slots = 4;
    unsigned au_capacity = 0; // bytes per OUTPUT slot; 0 = derive from geometry
    // Whether the Import publish policy is qualified for this codec
    // (data/iris-codec-capabilities.json); the VA layer sets it from the
    // driver's capability probe, the session never guesses from the fourcc.
    bool import_allowed = false;
};

struct SessionStats {
    uint64_t submitted = 0, completed = 0, errors = 0, drops = 0, timeouts = 0, drains = 0, reconfigures = 0;
    // Import: a picture completed in a slot queued for another token.
    uint64_t misplaced = 0;
};

class Session {
public:
    Session(std::unique_ptr<Device> device, const SessionConfig& config, const Options& options, CopyEngine* copier,
        const Trace& trace);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    SessionMode mode() const { return mode_; }
    SessionState state() const { return state_; }
    // Whether an Import target can still be honoured: decode-order output,
    // and the CAPTURE pool (if built) is in Import memory.
    bool supports_import() const;
    // Direct pins one CAPTURE frame per unconsumed picture, and the driver
    // cannot see that queue, so the pool needs headroom over the firmware
    // minimum. Where the memory budget leaves none, Copy releases the slot at
    // the completion instead.
    bool can_publish_direct() const
    {
        return pool_.capture_count() == 0 || pool_.capture_count() >= direct_min_pool_;
    }
    // Scripted tests only: pretend the codec is not in the capability table.
    void set_import_allowed_for_test(bool allowed)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_.import_allowed = allowed;
    }
    CaptureMemory capture_memory() const { return pool_.capture_memory(); }
    const SessionStats& stats() const { return stats_; }
    const Layout& capture_layout() const { return pool_.capture_layout(); }
    unsigned width() const { return config_.width; }
    unsigned height() const { return config_.height; }
    // Visible rectangle reported by the decoder after SOURCE_CHANGE, or the
    // configured geometry before then.
    Selection visible() const { return visible_; }

    // Submit one complete access unit for `target`. Assigns the token,
    // copies the bytes into a free OUTPUT slot and queues it. Blocks only
    // while every OUTPUT slot is busy (servicing completions meanwhile),
    // bounded by the sync timeout. Throws iris::Error.
    void submit(const uint8_t* data, size_t size, const TargetPtr& target);

    // Service completions without blocking. Safe to call from any VA entry
    // point; a no-op when nothing is ready.
    void service();

    // Block until `target` is completed or failed, within the bound. In
    // display-order mode a timeout triggers one STOP/LAST/START drain before
    // giving up. Throws Error(TIMEDOUT / DECODING_ERROR).
    void wait(const TargetPtr& target);

    // Block until `target` is safe for a pre-exporting client (Chrome) that
    // hands its cached DMA-BUF to the compositor without calling vaSyncSurface.
    // When the kernel attaches an implicit write fence on DMABUF CAPTURE QBUF
    // (capture_fence=Y) and this session uses Import memory, returns as soon as
    // `target`'s buffer has been QBUF'd into CAPTURE (so its DMA-BUF carries an
    // active write fence while the VPU finishes decoding asynchronously). On
    // Copy sessions or kernels without capture_fence, falls back to wait().
    void ensure_fenced_or_wait(const TargetPtr& target);

    // The caller is about to reuse `target` for a new picture (beginPicture)
    // or destroy it. Releases the held frame and invalidates a still-pending
    // token so a late completion is dropped, never published.
    void release(const TargetPtr& target);
    void release_locked(const TargetPtr& target);
    // Erases a token from `pending_` together with any retained copy. A
    // caller that still holds the pointer keeps the target alive.
    void forget(std::map<uint64_t, TargetPtr>::iterator it);
    void forget_token(uint64_t token);

    // Finish the stream: flush, STOP, wait LAST. After this no submit is
    // accepted. Called from destroyContext.
    void finish();

    // Number of CAPTURE slots the firmware currently owns / the driver holds.
    unsigned capture_queued() const { return pool_.capture_queued(); }
    unsigned capture_held() const { return pool_.capture_held(); }

private:
    void configure_output();
    void configure_capture();
    void enter_streaming();
    void pump(int timeout_ms);
    void handle_events();
    void handle_output_returns();
    bool handle_capture_returns(); // returns true when LAST was seen
    void publish(Target& target, FrameRef frame, const Dequeued& completion, const char* event = nullptr);
    // Import pools: hand the firmware the next client buffer from the
    // backlog when none is in flight. The firmware picks any queued buffer
    // for the picture it finishes, so it is never given more than one to
    // pick from: lockstep is what makes token and buffer agree.
    void queue_import_next();
    static bool import_compatible(const Layout& client, const Layout& capture);
    // wait_output: block until every pre-STOP OUTPUT is recycled, which a
    // following START requires; a resolution change keeps its new-stream
    // OUTPUT queued by design and skips it.
    void drain(const char* reason, bool wait_output);
    void restart();
    void reconfigure();
    // Wait for the LAST the kernel marks on the implicit drain a SOURCE_CHANGE
    // already performed. Issuing a decoder STOP here would ask the firmware
    // for a second drain it will not complete.
    void await_drc_last();
    // Completes a deferred resolution change once no CAPTURE frame is held.
    void continue_reconfigure();
    void fail_unrecoverable_tokens();
    void fail(const char* what);
    void fail_all_pending();
    bool expired(std::chrono::steady_clock::time_point deadline) const;
    int sync_timeout_ms() const;

    std::unique_ptr<Device> device_;
    SessionConfig config_;
    Options options_;
    CopyEngine* copier_;
    Trace trace_;
    SlotPool pool_;
    // 0 before the CAPTURE pool is sized; see can_publish_direct().
    unsigned direct_min_pool_ = 0;
    SessionMode mode_ = SessionMode::DisplayOrder;
    SessionState state_ = SessionState::Configured;
    SessionStats stats_;
    Selection visible_;
    uint64_t next_token_ = 1;
    // Live tokens -> targets. A token leaves the map when it completes,
    // errors, or its target is released.
    std::map<uint64_t, TargetPtr> pending_;
    // Storage for targets whose surface outlived the client's interest: an
    // Import picture the firmware still owns. The map holds its own copy of
    // the target, shared with `pending_`, so the entry stays valid until the
    // completion is handled; it is erased with the token, never later.
    std::map<uint64_t, TargetPtr> retained_;
    unsigned retained_total_ = 0;
    bool source_change_ = false;
    bool saw_last_ = false;
    bool cold_ = true; // no completion yet in this session
    // The first pool was built in Mmap memory although an Import target
    // asked for it (display-order kernel, or an incompatible client
    // layout); every Import target is published as Copy from then on.
    bool import_rejected_ = false;
    // Import: pictures whose client buffer has not been queued yet, in
    // submission order. The fd is an owned duplicate: the entry outlives a
    // released target, because its picture was already submitted to the
    // OUTPUT queue and must still be given a buffer — a hole in the buffer
    // sequence shifts every later picture into a neighbour's buffer.
    //
    // `completions` is how many CAPTURE completions the picture produces and
    // `lent` how many of its buffers are already with the firmware. A VP9
    // alt-ref access unit is one VA picture the firmware decodes as two, and
    // it wants a buffer for each half before it returns the first, so the
    // entry is lent twice before the window moves on. The entry leaves the
    // backlog when it has nothing left to lend and its token has been
    // answered, which for a superframe is the second completion — never the
    // first.
    struct ImportEntry {
        uint64_t token = 0;
        int fd = -1;
        unsigned completions = 1;
        unsigned lent = 0;
        // The client layout, copied while the target's buffer was still
        // alive. A retained target outlives its StableBuffer, so the entry
        // cannot ask the target's `destination` after a detach; a resolution
        // change still has to compare the buffer's geometry with the new
        // CAPTURE layout before queueing it.
        Layout client_layout;
    };
    std::deque<ImportEntry> import_backlog_;
    void clear_import_backlog();
    // Bumped on every completion and state transition. wait() measures its
    // bound from the last progress, not from the call: a drain or
    // reconfigure that took 500 ms is progress, not a stall.
    uint64_t progress_ = 0;
    std::mutex mutex_;
    void* dump_ = nullptr;
};

} // namespace iris
