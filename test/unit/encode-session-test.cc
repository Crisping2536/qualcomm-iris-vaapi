// SPDX-License-Identifier: MIT
//
// The encoder session's control contract on a scripted Iris encoder node.
// Deblocking is the interesting one: the request arrives per slice in VA,
// leaves as three V4L2 controls, and the kernel either has them or does not.
// The session must write them when it does and refuse the request when it
// does not, because the firmware's own default is "filtering on, 0/0
// offsets" and returning that for a different request would be a silent lie.
//
// Everything else here is the machinery those cases need: a node that grants
// the encoder formats, accepts the controls a real SM8550 node carries, and
// completes one picture per queued raw buffer.
//
// The last case is the other half of the same contract: how the access unit
// leaves the session. A coded buffer's completion is claimed by whichever of
// vaSyncSurface, vaSyncBuffer or vaMapBuffer arrives first, and the second
// caller must find the bytes instead of overwriting them with an empty answer.

#include "../../src/iris/encode.h"

#include "../../src/util/error.h"
#include "../../src/util/options.h"
#include "../../src/util/trace.h"
#include "../../src/va/driver.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

extern "C" {
#include <linux/v4l2-controls.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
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

// Runs `body` and reports the VA status it raised, or -1 when it did not
// raise. A test that only asserts "something threw" would pass on a typo in
// the message, so the status is what gets checked.
template <typename Function> VAStatus status_of(Function&& body)
{
    try {
        body();
    } catch (const iris::Error& error) {
        return error.status;
    } catch (const std::exception& error) {
        std::cerr << "unexpected exception: " << error.what() << '\n';
        return static_cast<VAStatus>(-2);
    }
    return static_cast<VAStatus>(-1);
}

constexpr unsigned kCaptureSlot = 1u << 20;
constexpr uint32_t kPayload = 1024;
// The reconstruction surface the first picture occupies; P pictures name it
// as their reference and move to the next one.
constexpr uint32_t kReconstruction = 0x1000;
// The ROI control's maximum array extent, as the module registers it for an
// 8192x4352 H.264 picture (480 * 272 macroblocks).
constexpr uint32_t kRoiMaxCells = 139264;

class FakeEncoderNode final : public iris::Device {
public:
    // `sync_frame_control` models a kernel that carries REQUEST_SYNC_FRAME
    // and therefore exposes V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME; without it
    // the node is the running 7.2.6 shape, where the intra period is the
    // only way to request an IDR.
    explicit FakeEncoderNode(bool loop_filter_controls, bool sync_frame_control = false,
        bool multi_slice_controls = false, bool temporal_layer_controls = false, bool roi_control = false)
        : roi_(roi_control)
    {
        if (sync_frame_control)
            known_.insert(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME);
        if (multi_slice_controls) {
            for (uint32_t id : { V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE,
                     V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_BYTES, V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_MB })
                known_.insert(id);
        }
        if (temporal_layer_controls) {
            for (uint32_t id : { V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING,
                     V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_TYPE,
                     V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_LAYER,
                     V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_TYPE,
                     V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER })
                known_.insert(id);
        }
        for (uint32_t id : { V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_CID_MPEG_VIDEO_H264_LEVEL,
                 V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE, V4L2_CID_MPEG_VIDEO_HEVC_PROFILE,
                 V4L2_CID_MPEG_VIDEO_HEVC_LEVEL, V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE,
                 V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_CID_MPEG_VIDEO_BITRATE,
                 V4L2_CID_MPEG_VIDEO_BITRATE_PEAK, V4L2_CID_MPEG_VIDEO_B_FRAMES,
                 V4L2_CID_MPEG_VIDEO_GOP_SIZE, V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR,
                 V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP, V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP,
                 V4L2_CID_MPEG_VIDEO_H264_B_FRAME_QP,
                 V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP, V4L2_CID_MPEG_VIDEO_HEVC_P_FRAME_QP,
                 V4L2_CID_MPEG_VIDEO_H264_MIN_QP, V4L2_CID_MPEG_VIDEO_H264_MAX_QP,
                 V4L2_CID_MPEG_VIDEO_HEVC_MIN_QP, V4L2_CID_MPEG_VIDEO_HEVC_MAX_QP,
                 V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD,
                 V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE }) {
            known_.insert(id);
        }
        if (loop_filter_controls) {
            for (uint32_t id : { V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE,
                     V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_ALPHA, V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_BETA,
                     V4L2_CID_MPEG_VIDEO_HEVC_LOOP_FILTER_MODE,
                     V4L2_CID_MPEG_VIDEO_HEVC_LF_TC_OFFSET_DIV2,
                     V4L2_CID_MPEG_VIDEO_HEVC_LF_BETA_OFFSET_DIV2 }) {
                known_.insert(id);
            }
        }
    }

    const std::map<uint32_t, int32_t>& written() const { return written_; }
    unsigned writes(uint32_t id) const
    {
        const auto it = writes_.find(id);
        return it == writes_.end() ? 0 : it->second;
    }
    bool wrote(uint32_t id) const { return written_.count(id) != 0; }
    unsigned stops() const { return stops_; }
    int32_t value(uint32_t id) const
    {
        const auto it = written_.find(id);
        return it == written_.end() ? INT32_MIN : it->second;
    }
    unsigned crop_width() const { return crop_width_; }
    unsigned crop_height() const { return crop_height_; }
    const std::vector<std::vector<int32_t>>& roi_maps() const { return roi_maps_; }

    std::string path() const override { return "/dev/fake-encoder"; }
    int fd() const override { return -1; }

    iris::FormatInfo get_format(iris::Queue queue) override
    {
        iris::FormatInfo info;
        info.pixelformat = queue == iris::Queue::Output ? V4L2_PIX_FMT_NV12 : codec_;
        info.width = width_;
        info.height = height_;
        info.num_planes = 1;
        info.bytesperline = width_;
        info.sizeimage = queue == iris::Queue::Output ? width_ * height_ * 3 / 2 : kCaptureSlot;
        return info;
    }

    iris::FormatInfo set_format(iris::Queue queue, const iris::FormatInfo& request) override
    {
        if (queue == iris::Queue::Capture)
            codec_ = request.pixelformat;
        else
            raw_ = request.pixelformat;
        width_ = request.width;
        height_ = request.height;
        return get_format(queue);
    }

    std::optional<iris::Selection> get_compose(iris::Queue) override { return std::nullopt; }

    void set_crop(unsigned, unsigned, unsigned width, unsigned height) override
    {
        crop_width_ = width;
        crop_height_ = height;
    }

    bool format_supported(iris::Queue, uint32_t) override { return true; }

    std::optional<int32_t> get_control(uint32_t id) override
    {
        if (!known_.count(id))
            return std::nullopt;
        const auto it = written_.find(id);
        return it == written_.end() ? 0 : it->second;
    }

    bool set_control(uint32_t id, int32_t value) override
    {
        if (!known_.count(id))
            return false;
        written_[id] = value;
        ++writes_[id];
        return true;
    }

    std::optional<iris::ControlInfo> query_control(uint32_t id) override
    {
        if (!roi_) {
            // Without the ROI patch the node answers nothing for the id.
            return std::nullopt;
        }
        if (id != iris::kRoiDeltaQpControl)
            return known_.count(id) ? std::optional<iris::ControlInfo>(iris::ControlInfo {})
                                    : std::nullopt;
        iris::ControlInfo info;
        info.type = V4L2_CTRL_TYPE_INTEGER;
        info.flags = V4L2_CTRL_FLAG_DYNAMIC_ARRAY;
        info.elems = 1;
        info.elem_size = sizeof(int32_t);
        info.dims[0] = kRoiMaxCells;
        info.minimum = -31;
        info.maximum = 30;
        info.step = 1;
        return info;
    }

    bool set_control_array(uint32_t id, const int32_t* values, size_t count) override
    {
        if (!roi_ || id != iris::kRoiDeltaQpControl)
            return false;
        roi_maps_.emplace_back(values, values + count);
        return true;
    }

    unsigned request_buffers(iris::Queue queue, unsigned count, uint32_t) override
    {
        if (count == 0)
            return 0;
        if (queue == iris::Queue::Capture) {
            capture_.assign(std::min(count, 4u), std::vector<uint8_t>(kCaptureSlot));
            return static_cast<unsigned>(capture_.size());
        }
        output_count_ = std::min(count, 4u);
        return output_count_;
    }

    iris::BufferInfo query_buffer(iris::Queue queue, unsigned index) override
    {
        if (queue == iris::Queue::Capture)
            return iris::BufferInfo { index, kCaptureSlot, 0, 0 };
        return iris::BufferInfo { index, 256u * 1024, 0, 0 };
    }

    int export_buffer(iris::Queue, unsigned) override { return -1; }

    void* map_buffer(iris::Queue queue, const iris::BufferInfo& info) override
    {
        if (queue == iris::Queue::Capture && info.index < capture_.size())
            return capture_[info.index].data();
        return nullptr;
    }

    void unmap_buffer(void*, unsigned) override { }

    void queue_buffer(iris::Queue queue, unsigned index, unsigned, uint64_t, uint32_t flags) override
    {
        if (queue == iris::Queue::Capture && flags == 0)
            return;
        if (queue == iris::Queue::Capture && (flags & V4L2_BUF_FLAG_LAST))
            staged_.push_back(iris::Dequeued { index, V4L2_BUF_FLAG_LAST, 0, 0, 0 });
    }

    int allocate_dmabuf(unsigned) override { return -1; }

    void queue_buffer_dmabuf(iris::Queue queue, unsigned index, int, unsigned, unsigned, uint64_t timestamp_us,
        uint32_t) override
    {
        // One raw frame in, one access unit out, and the input buffer comes
        // back — the transaction the session expects from a real node.
        if (queue == iris::Queue::Output) {
            timestamps_.push_back(timestamp_us);
            gop_at_queue_.push_back(written_.count(V4L2_CID_MPEG_VIDEO_GOP_SIZE)
                    ? written_.at(V4L2_CID_MPEG_VIDEO_GOP_SIZE)
                    : INT32_MIN);
            returned_.push_back(iris::Dequeued { index, 0, timestamp_us, 0, 0 });
            // Withhold completions to model firmware latency: a real node
            // answers a few pictures late, which is what makes the session's
            // pipelining visible.
            if (hold_ == 0) {
                complete_next();
            } else {
                held_outputs_.push_back(timestamp_us);
                ++withheld_;
            }
        }
    }

    // Withhold every completion: the firmware latency a pipelining client
    // hides behind.
    void hold_completions() { hold_ = 1; }
    // Answer every picture at once again.
    void complete_immediately() { hold_ = 0; }
    // Complete `count` withheld pictures, oldest first.
    void release(unsigned count = 1)
    {
        for (unsigned i = 0; i < count && !held_outputs_.empty(); ++i) {
            held_outputs_.erase(held_outputs_.begin());
            complete_next();
            --withheld_;
        }
    }
    // Pictures whose access unit the firmware has not produced yet.
    unsigned outstanding() const { return withheld_; }

    std::optional<iris::Dequeued> dequeue_buffer(iris::Queue queue) override
    {
        if (queue == iris::Queue::Capture) {
            if (staged_.empty())
                return std::nullopt;
            const iris::Dequeued done = staged_.front();
            staged_.erase(staged_.begin());
            return done;
        }
        if (returned_.empty())
            return std::nullopt;
        const iris::Dequeued input = returned_.front();
        returned_.erase(returned_.begin());
        return input;
    }

    void stream(iris::Queue, bool) override { }

    bool set_frame_rate(iris::Queue queue, unsigned num, unsigned den) override
    {
        s_parm_calls_.push_back({ queue, num, den });
        if (queue == iris::Queue::Capture && reject_capture_parm_)
            return false;
        frame_rate_num_ = num;
        frame_rate_den_ = den;
        return true;
    }

    struct SParmCall {
        iris::Queue queue;
        unsigned num;
        unsigned den;
    };
    void set_reject_capture_parm(bool reject) { reject_capture_parm_ = reject; }
    const std::vector<SParmCall>& s_parm_calls() const { return s_parm_calls_; }
    const std::vector<uint64_t>& timestamps() const { return timestamps_; }
    const std::vector<int32_t>& gop_at_queue() const { return gop_at_queue_; }
    unsigned frame_rate_num() const { return frame_rate_num_; }
    unsigned frame_rate_den() const { return frame_rate_den_; }

    void subscribe(uint32_t) override { }
    iris::Event dequeue_event() override { return iris::Event::None; }
    bool decoder_command(uint32_t) override { return true; }

    bool encoder_command(uint32_t cmd) override
    {
        // The drain marker: the firmware hands back a bare LAST buffer and
        // the session stops waiting.
        if (cmd == V4L2_ENC_CMD_STOP) {
            ++stops_;
            staged_.push_back(iris::Dequeued { 0, V4L2_BUF_FLAG_LAST, 0, 0, 0 });
        }
        return true;
    }

    short poll(short events, int) override
    {
        short revents = 0;
        if ((events & (POLLIN | POLLPRI)) && !staged_.empty())
            revents |= POLLIN;
        return revents;
    }

private:
    void complete_next()
    {
        staged_.push_back(iris::Dequeued { 0, 0, 0, kPayload, 0 });
    }
    std::set<uint32_t> known_;
    std::map<uint32_t, int32_t> written_;
    std::map<uint32_t, unsigned> writes_;
    std::vector<std::vector<uint8_t>> capture_;
    std::vector<iris::Dequeued> staged_;
    unsigned stops_ = 0;
    // Returned input buffers, carrying the timestamp the firmware echoes.
    std::vector<iris::Dequeued> returned_;
    std::vector<uint64_t> timestamps_;
    std::vector<int32_t> gop_at_queue_;
    uint32_t codec_ = V4L2_PIX_FMT_H264;
    uint32_t raw_ = 0;
    unsigned width_ = 1920, height_ = 1080;
    unsigned crop_width_ = 0, crop_height_ = 0;
    unsigned output_count_ = 0;
    unsigned frame_rate_num_ = 0, frame_rate_den_ = 0;
    bool reject_capture_parm_ = false;
    std::vector<SParmCall> s_parm_calls_;
    // Pictures whose access unit is withheld until release().
    unsigned hold_ = 0;
    unsigned withheld_ = 0;
    std::vector<uint64_t> held_outputs_;
    bool roi_ = false;
    std::vector<std::vector<int32_t>> roi_maps_;
};

std::unique_ptr<iris::EncoderSession> make_session(bool loop_filter_controls, uint32_t codec)
{
    auto device = std::make_unique<FakeEncoderNode>(loop_filter_controls);
    iris::EncodeConfig config;
    config.codec = codec;
    config.width = 1920;
    config.height = 1080;
    return std::make_unique<iris::EncoderSession>(
        std::move(device), config, iris::Options {}, iris::Trace(false));
}

// A stream of pictures in the shape a real client sends: an intra picture
// first, then P pictures that each predict from the surface the previous one
// reconstructed. The session refuses anything else, so a fixture that skipped
// these would test a stream no client can produce.
iris::EncodeParams params(int deblock_mode, int alpha, int beta)
{
    iris::EncodeParams out;
    out.profile = V4L2_MPEG_VIDEO_H264_PROFILE_HIGH;
    out.rate_mode = iris::RateMode::Vbr;
    out.bitrate = 4000000;
    out.gop_size = 60;
    out.deblock_mode = deblock_mode;
    out.deblock_alpha = alpha;
    out.deblock_beta = beta;
    out.intra = true;
    out.reconstruction = kReconstruction;
    return out;
}

// A P picture that predicts from the surface the previous one reconstructed.
iris::EncodeParams p_params(uint32_t reference = kReconstruction, uint32_t reconstruction = kReconstruction + 1)
{
    iris::EncodeParams out = params(0, 0, 0);
    out.intra = false;
    out.reference = reference;
    out.reconstruction = reconstruction;
    return out;
}

// The reconstruction surface of picture `n` in a chain that started at
// kReconstruction. The first picture is intra and reconstructs kReconstruction.
uint32_t reconstruction_of(unsigned n) { return kReconstruction + n; }

int dmabuf()
{
    const int fd = memfd_create("encode-session-test", 0);
    if (fd >= 0 && ftruncate(fd, kCaptureSlot) != 0) {
        std::fprintf(stderr, "ftruncate: %s\n", std::strerror(errno));
        return -1;
    }
    return fd;
}

// A kernel without the loop-filter controls is the SM8550 case: the firmware
// always filters with 0/0, so only that request may pass. configure() runs
// once per session, so every case gets its own.
void test_default_without_controls()
{
    auto session = make_session(false, V4L2_PIX_FMT_H264);
    check(status_of([&] { session->configure(params(0, 0, 0), 1920, 1080); }) == -1,
        "the kernel's own deblocking default configures");
    check(session->config().width == 1920 && session->config().height == 1080,
        "the surface geometry reaches the encoder crop");

    check(status_of([&] { make_session(false, V4L2_PIX_FMT_H264)->configure(params(1, 0, 0), 1920, 1080); })
            == VA_STATUS_ERROR_UNIMPLEMENTED,
        "disabled deblocking without kernel controls is refused");
    check(status_of([&] { make_session(false, V4L2_PIX_FMT_H264)->configure(params(0, -3, 0), 1920, 1080); })
            == VA_STATUS_ERROR_UNIMPLEMENTED,
        "a deblocking offset without kernel controls is refused");

    // HEVC's across-slices flag is clear by default, which normalises to
    // mode 2: same stream as mode 0 with one slice per picture, so it passes.
    check(status_of([&] { make_session(false, V4L2_PIX_FMT_HEVC)->configure(params(2, 0, 0), 1920, 1080); })
            == -1,
        "HEVC mode 2 configures without kernel controls");
    check(status_of([&] { make_session(false, V4L2_PIX_FMT_HEVC)->configure(params(1, 0, 0), 1920, 1080); })
            == VA_STATUS_ERROR_UNIMPLEMENTED,
        "disabled HEVC deblocking without kernel controls is refused");
}

// The values as they land in the node, read back through the fake. A
// separate session per case keeps the assertion independent of configure()'s
// ordering.
void test_control_values()
{
    struct Case {
        uint32_t codec;
        int mode;
        int alpha;
        int beta;
        uint32_t mode_id;
        uint32_t alpha_id;
        uint32_t beta_id;
        int want_mode;
        const char* what;
    };
    const Case cases[] = {
        { V4L2_PIX_FMT_H264, 0, -3, 4, V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE,
            V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_ALPHA, V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_BETA, 0,
            "H.264 keeps the idc numbering" },
        { V4L2_PIX_FMT_H264, 1, 0, 0, V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE,
            V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_ALPHA, V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_BETA, 1,
            "H.264 disabled" },
        { V4L2_PIX_FMT_H264, 2, 0, 0, V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE,
            V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_ALPHA, V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_BETA, 2,
            "H.264 disabled at slice boundaries" },
        { V4L2_PIX_FMT_HEVC, 0, 5, -1, V4L2_CID_MPEG_VIDEO_HEVC_LOOP_FILTER_MODE,
            V4L2_CID_MPEG_VIDEO_HEVC_LF_TC_OFFSET_DIV2, V4L2_CID_MPEG_VIDEO_HEVC_LF_BETA_OFFSET_DIV2,
            V4L2_MPEG_VIDEO_HEVC_LOOP_FILTER_MODE_ENABLED, "HEVC enabled" },
        { V4L2_PIX_FMT_HEVC, 1, 0, 0, V4L2_CID_MPEG_VIDEO_HEVC_LOOP_FILTER_MODE,
            V4L2_CID_MPEG_VIDEO_HEVC_LF_TC_OFFSET_DIV2, V4L2_CID_MPEG_VIDEO_HEVC_LF_BETA_OFFSET_DIV2,
            V4L2_MPEG_VIDEO_HEVC_LOOP_FILTER_MODE_DISABLED, "HEVC disabled" },
        { V4L2_PIX_FMT_HEVC, 2, 0, 0, V4L2_CID_MPEG_VIDEO_HEVC_LOOP_FILTER_MODE,
            V4L2_CID_MPEG_VIDEO_HEVC_LF_TC_OFFSET_DIV2, V4L2_CID_MPEG_VIDEO_HEVC_LF_BETA_OFFSET_DIV2,
            V4L2_MPEG_VIDEO_HEVC_LOOP_FILTER_MODE_DISABLED_AT_SLICE_BOUNDARY,
            "HEVC disabled at slice boundaries" },
    };
    for (const Case& test : cases) {
        auto node = std::make_unique<FakeEncoderNode>(true);
        FakeEncoderNode* raw = node.get();
        iris::EncodeConfig config;
        config.codec = test.codec;
        config.width = 1920;
        config.height = 1080;
        iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));
        iris::EncodeParams want = params(test.mode, test.alpha, test.beta);
        want.profile = test.codec == V4L2_PIX_FMT_HEVC
            ? static_cast<int>(V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN)
            : static_cast<int>(V4L2_MPEG_VIDEO_H264_PROFILE_HIGH);
        check(status_of([&] { session.configure(want, 1920, 1080); }) == -1, test.what);
        check(raw->value(test.mode_id) == test.want_mode, test.what);
        check(raw->value(test.alpha_id) == test.alpha, test.what);
        check(raw->value(test.beta_id) == test.beta, test.what);
    }
}

// Deblocking is per-context in V4L2 and per-slice in VA. A live context
// cannot take a new value, and saying so beats a control write the kernel
// rejects as not dynamic.
void test_change_needs_a_new_context()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

    check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1, "configure");
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");
    const iris::EncodeResult first = session.encode(fd, kCaptureSlot, params(0, 0, 0));
    check(first.bytes.size() == kPayload, "one picture returns its access unit");
    check(raw->value(V4L2_CID_MPEG_VIDEO_H264_LOOP_FILTER_MODE) == 0, "filtering stays on");

    check(status_of([&] { session.encode(fd, kCaptureSlot, params(1, 0, 0)); })
            == VA_STATUS_ERROR_UNIMPLEMENTED,
        "changing deblocking mid-context is refused");
    session.finish();
}

// FFmpeg sends VAEncMiscParameterFrameRate only with IDR pictures: its global
// parameters go out with IDR (vaapi_encode.c). A timestamp derived from each
// picture's own rate therefore jumps forward at an IDR and back on the
// picture after it, and the firmware stops returning access units once a
// timestamp goes backwards. The session keeps the rate it configured with and
// advances one frame duration per picture.
void test_timestamps_never_go_backwards()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

    iris::EncodeParams with_rate = params(0, 0, 0);
    with_rate.frame_rate_num = 24;
    with_rate.frame_rate_den = 1;
    check(status_of([&] { session.configure(with_rate, 1920, 1080); }) == -1, "24 fps configures");
    check(raw->frame_rate_num() == 24 && raw->frame_rate_den() == 1, "S_PARM carries the session rate");

    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");
    // Pictures 1..9 and 11 carry no FrameRate misc, the way FFmpeg encodes
    // them; picture 0 and the IDR at picture 10 do.
    std::vector<iris::EncodeParams> stream;
    for (unsigned i = 0; i < 12; ++i) {
        if (i == 0 || i == 10) {
            // An intra picture: it reconstructs the next surface and needs
            // no reference.
            iris::EncodeParams picture = params(0, 0, 0);
            picture.reconstruction = reconstruction_of(i);
            stream.push_back(picture);
        } else {
            stream.push_back(p_params(reconstruction_of(i - 1), reconstruction_of(i)));
        }
    }
    stream[0].frame_rate_num = 24;
    stream[0].frame_rate_den = 1;
    stream[10].frame_rate_num = 24;
    stream[10].frame_rate_den = 1;
    for (const iris::EncodeParams& picture : stream) {
        const iris::EncodeResult result = session.encode(fd, kCaptureSlot, picture);
        check(result.bytes.size() == kPayload, "every picture returns its access unit");
    }

    const std::vector<uint64_t>& submitted = raw->timestamps();
    bool rising = submitted.size() == stream.size();
    for (size_t i = 1; rising && i < submitted.size(); ++i)
        rising = submitted[i] > submitted[i - 1];
    check(rising, "timestamps rise across an IDR that carries the frame rate");
    session.finish();
}

// The node has no force-keyframe control, so one picture becomes an IDR by
// asking the firmware for an intra picture and putting the period back before
// the picture is queued. An intra-only stream needs no lever, and the lever
// is pulled for every requested picture so no request is dropped.
void test_on_demand_idr()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

    check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1, "configure");
    check(raw->value(V4L2_CID_MPEG_VIDEO_GOP_SIZE) == 59, "GOP 60 programs 59 into the raw control");

    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");
    check(session.encode(fd, kCaptureSlot, params(0, 0, 0)).bytes.size() == kPayload, "a P-position picture");
    check(raw->value(V4L2_CID_MPEG_VIDEO_GOP_SIZE) == 59, "a regular picture leaves the GOP alone");

    iris::EncodeParams key = params(0, 0, 0);
    key.keyframe = true;
    check(session.encode(fd, kCaptureSlot, key).bytes.size() == kPayload, "the requested picture");
    check(raw->value(V4L2_CID_MPEG_VIDEO_GOP_SIZE) == 59, "the GOP is back after the IDR");

    // The period must be back before the picture reaches the firmware: the
    // firmware schedules the next boundary from the value it sees, and a
    // restore after the completion made the following picture an IDR too.
    const std::vector<int32_t>& queued = raw->gop_at_queue();
    check(queued.size() == 2 && queued[0] == 59 && queued[1] == 59,
        "the period is restored before the picture is queued");

    // A request at the firmware's own boundary is not skipped: skipping made
    // the driver's schedule drift and dropped requests.
    const unsigned before = raw->writes(V4L2_CID_MPEG_VIDEO_GOP_SIZE);
    check(session.encode(fd, kCaptureSlot, key).bytes.size() == kPayload, "a second requested picture");
    check(raw->writes(V4L2_CID_MPEG_VIDEO_GOP_SIZE) == before + 2,
        "every requested picture pulls the lever and puts it back");

    iris::EncodeParams intra = params(0, 0, 0);
    intra.gop_size = 0;
    intra.keyframe = true;
    check(session.encode(fd, kCaptureSlot, intra).bytes.size() == kPayload, "an intra-only picture");
    check(raw->value(V4L2_CID_MPEG_VIDEO_GOP_SIZE) == 0, "an intra-only stream writes no lever");
    session.finish();
}

// A kernel carrying REQUEST_SYNC_FRAME exposes the direct control, and then
// the intra period is left alone: moving it would change the schedule the
// client asked for.
void test_on_demand_idr_by_sync_frame()
{
    auto node = std::make_unique<FakeEncoderNode>(true, true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

    check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1, "configure");
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");
    const unsigned gop_writes = raw->writes(V4L2_CID_MPEG_VIDEO_GOP_SIZE);
    // configure() probes the control once, so count writes, not presence.
    const unsigned probe = raw->writes(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME);

    check(session.encode(fd, kCaptureSlot, params(0, 0, 0)).bytes.size() == kPayload, "a regular picture");
    check(raw->writes(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME) == probe,
        "a regular picture does not request a sync frame");

    iris::EncodeParams key = params(0, 0, 0);
    key.keyframe = true;
    check(session.encode(fd, kCaptureSlot, key).bytes.size() == kPayload, "the requested picture");
    check(raw->writes(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME) == probe + 1,
        "the requested picture uses the direct control");
    check(raw->writes(V4L2_CID_MPEG_VIDEO_GOP_SIZE) == gop_writes,
        "the intra period is untouched when the direct control exists");

    // The direct request is a one-shot on the kernel side, so the picture
    // after it must not ask again.
    const unsigned sync_writes = raw->writes(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME);
    check(session.encode(fd, kCaptureSlot, params(0, 0, 0)).bytes.size() == kPayload, "the next picture");
    check(raw->writes(V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME) == sync_writes,
        "the request is not repeated for the next picture");
    session.finish();
}

// The point of the split: with the firmware holding completions, several
// pictures are in flight at once and each ticket still gets its own access
// unit. A synchronous session could not get past the first submit.
void test_pipelined_pictures()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

    check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1, "configure");
    raw->hold_completions();
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");

    const iris::EncodeTicket first = session.submit(fd, kCaptureSlot, params(0, 0, 0));
    const iris::EncodeTicket second = session.submit(fd, kCaptureSlot, params(0, 0, 0));
    const iris::EncodeTicket third = session.submit(fd, kCaptureSlot, params(0, 0, 0));
    check(raw->outstanding() == 3, "three pictures are in flight without any completion");
    check(first.timestamp_us != second.timestamp_us && second.timestamp_us != third.timestamp_us,
        "every ticket is distinct");

    // A timeout of zero must not consume anything.
    check(status_of([&] { session.wait_timeout(first, 0); }) == VA_STATUS_ERROR_TIMEDOUT,
        "a zero timeout reports the picture is not ready");
    check(raw->outstanding() == 3, "a timed-out wait leaves the picture queued");

    // Completions land oldest first, and each ticket claims its own.
    raw->release(1);
    check(session.wait(first).bytes.size() == kPayload, "the first ticket gets its access unit");
    raw->release(2);
    check(session.wait(third).bytes.size() == kPayload, "a later ticket waits through the middle one");
    check(session.wait(second).bytes.size() == kPayload, "the middle ticket was kept, not overwritten");
    check(raw->outstanding() == 0, "every completion was consumed");

    // The synchronous shape is the same path with the wait attached.
    raw->complete_immediately();
    check(session.encode(fd, kCaptureSlot, params(0, 0, 0)).bytes.size() == kPayload,
        "encode() still submits and waits");
    session.finish();
}

// An input surface is free again when the firmware has read it, not when the
// access unit exists. A client that syncs the surface and lets the coded
// buffer's own sync claim the unit was serialised behind the whole encode
// when the two were one wait.
void test_input_release_is_not_the_access_unit()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_HEVC;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

    check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1, "configure");
    raw->hold_completions();
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");

    const iris::EncodeTicket ticket = session.submit(fd, kCaptureSlot, params(0, 0, 0));
    check(status_of([&] { session.wait_timeout(ticket, 0); }) == VA_STATUS_ERROR_TIMEDOUT,
        "the access unit has not arrived");

    check(status_of([&] { session.wait_input(ticket); }) == -1, "the input is released before the unit");
    check(status_of([&] { session.wait_input(ticket); }) == -1, "a second sync of the same surface succeeds");
    check(status_of([&] { session.wait_timeout(ticket, 0); }) == VA_STATUS_ERROR_TIMEDOUT,
        "syncing the input did not consume the access unit");

    raw->release(1);
    check(session.wait(ticket).bytes.size() == kPayload, "the access unit is still claimable");
    check(status_of([&] { session.wait_input(ticket); }) == -1, "a sync after the claim still succeeds");
    session.finish();
}

// A picture still with the firmware when the context goes away is resolved
// by the drain rather than dropped: the client that submitted it and never
// waited still gets its bytes.
void test_drain_resolves_outstanding_pictures()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_HEVC;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

    iris::EncodeParams hevc = params(0, 0, 0);
    hevc.profile = V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN;
    check(status_of([&] { session.configure(hevc, 1920, 1080); }) == -1, "configure");
    raw->hold_completions();
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");
    const iris::EncodeTicket ticket = session.submit(fd, kCaptureSlot, hevc);
    check(raw->outstanding() == 1, "the picture is with the firmware");

    raw->release(1);
    session.finish();
    check(session.wait(ticket).bytes.size() == kPayload, "the drain kept the picture for its ticket");
}

// A coded buffer waiting for its access unit, in the shape vaCreateBuffer
// makes it: the capacity is `size`, the bytes arrive in `payload`.
std::shared_ptr<va::Buffer> coded_buffer(unsigned capacity)
{
    auto buffer = std::make_shared<va::Buffer>();
    buffer->type = VAEncCodedBufferType;
    buffer->size = capacity;
    buffer->count = 1;
    return buffer;
}

// Whichever of vaSyncSurface, vaSyncBuffer and vaMapBuffer arrives first
// claims the picture; the others must return success with the bytes already
// there. GStreamer's encoder calls both surfaces and buffers, and the old
// behaviour — a second claim overwriting the access unit with the empty
// answer of an already-claimed ticket — is a silently empty encoded frame.
void test_coded_buffer_claim_contract()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    // Shared, because a Buffer keeps the session alive past vaDestroyContext.
    auto session = std::make_shared<iris::EncoderSession>(
        std::move(node), config, iris::Options {}, iris::Trace(false));

    check(status_of([&] { session->configure(params(0, 0, 0), 1920, 1080); }) == -1, "configure");
    raw->hold_completions();
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");
    const iris::EncodeTicket first = session->submit(fd, kCaptureSlot, params(0, 0, 0));
    const iris::EncodeTicket second = session->submit(fd, kCaptureSlot, params(0, 0, 0));

    va::DriverData d;

    // Nothing outstanding: another entry point already claimed the picture.
    // That is success, not an empty access unit.
    auto claimed = coded_buffer(kCaptureSlot);
    check(va::claim_coded(d, claimed, 0) == VA_STATUS_SUCCESS, "a buffer with nothing outstanding is claimed");
    check(claimed->payload.empty() && claimed->segment.buf == nullptr, "and nothing is invented for it");

    // A coded buffer whose picture was submitted but which lost its session
    // cannot be waited on, and must say so instead of reporting no bytes.
    auto orphaned = coded_buffer(kCaptureSlot);
    orphaned->ticket = iris::EncodeTicket { 1 };
    check(status_of([&] { va::claim_coded(d, orphaned, 0); }) == VA_STATUS_ERROR_INVALID_CONTEXT,
        "a coded buffer without its session is refused");

    // The first claim waits for the completion and stores the access unit.
    auto coded = coded_buffer(kCaptureSlot);
    coded->ticket = first;
    coded->coded_session = session;
    raw->release(1);
    check(va::claim_coded(d, coded, VA_TIMEOUT_INFINITE) == VA_STATUS_SUCCESS, "the first claim succeeds");
    check(coded->payload.size() == kPayload, "the first claim stored the access unit");
    check(coded->segment.size == kPayload && coded->segment.buf == coded->payload.data(),
        "the segment describes those bytes");
    check(!coded->ticket && !coded->coded_session, "the claim cleared the ticket");

    // The second caller read the ticket before the first one cleared it, so
    // its wait answers empty. The bytes stay.
    const std::vector<uint8_t> answered = coded->payload;
    coded->ticket = first;
    coded->coded_session = session;
    check(va::claim_coded(d, coded, VA_TIMEOUT_INFINITE) == VA_STATUS_SUCCESS, "a second claim succeeds");
    check(coded->payload == answered, "an answered ticket does not overwrite the bytes");

    // A buffer smaller than the access unit fails instead of truncating.
    auto small = coded_buffer(kPayload - 1);
    small->ticket = second;
    small->coded_session = session;
    raw->release(1);
    check(status_of([&] { va::claim_coded(d, small, VA_TIMEOUT_INFINITE); }) == VA_STATUS_ERROR_ENCODING_ERROR,
        "a buffer smaller than the access unit is refused");
    check(small->payload.empty(), "and nothing is written into it");

    session->finish();
}

} // namespace

namespace va {

// The two lookups src/va/buffer.cc needs that the coded buffer's claim never
// reaches. Linking the real driver.cc for them would drag the whole VA glue,
// and its init, into a host test.
std::shared_ptr<Buffer> buffer(DriverData& d, VABufferID id)
{
    const auto it = d.buffers.find(id);
    return it == d.buffers.end() ? nullptr : it->second;
}

iris::StableBuffer& ensure_stable(DriverData&, Surface&)
{
    std::fputs("ensure_stable is not part of the coded buffer's claim\n", stderr);
    std::abort();
}

} // namespace va

// A rolling intra refresh reaches the node as two controls: the cyclic period
// type and the picture count of one sweep. The firmware acts on them only
// under CBR, so a VBR or CQP request is refused instead of being written and
// ignored; that refusal is the whole point of the second half of this test.
void test_intra_refresh()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

    iris::EncodeParams want = params(0, 0, 0);
    want.rate_mode = iris::RateMode::Cbr;
    want.intra_refresh_period = 9;
    check(status_of([&] { session.configure(want, 1920, 1080); }) == -1, "CBR with a refresh configures");
    check(raw->value(V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD) == 9, "the period reaches the node");
    check(raw->value(V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE)
            == V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD_TYPE_CYCLIC,
        "the node gets the cyclic period type");

    // A period that changes mid-context needs a new context: the kernel marks
    // the cyclic period static, and a write it refuses would leave the
    // firmware sweeping at the old rate.
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");
    iris::EncodeParams next = want;
    next.intra_refresh_period = 12;
    check(status_of([&] { session.encode(fd, kCaptureSlot, next); }) == VA_STATUS_ERROR_UNIMPLEMENTED,
        "changing the refresh period mid-context is refused");
    session.finish();

    // VBR and CQP: the firmware ignores the control in both, so the request
    // fails rather than producing a stream that does not refresh.
    for (iris::RateMode mode : { iris::RateMode::Vbr, iris::RateMode::Cqp }) {
        auto node2 = std::make_unique<FakeEncoderNode>(true);
        FakeEncoderNode* raw2 = node2.get();
        iris::EncoderSession other(std::move(node2), config, iris::Options {}, iris::Trace(false));
        iris::EncodeParams vbr = params(0, 0, 0);
        vbr.rate_mode = mode;
        vbr.qp = mode == iris::RateMode::Cqp ? 26 : -1;
        vbr.intra_refresh_period = 9;
        check(status_of([&] { other.configure(vbr, 1920, 1080); }) == VA_STATUS_ERROR_UNIMPLEMENTED,
            mode == iris::RateMode::Cqp ? "CQP intra refresh is refused" : "VBR intra refresh is refused");
        check(!raw2->wrote(V4L2_CID_MPEG_VIDEO_INTRA_REFRESH_PERIOD),
            "a refused refresh writes no period");
    }
}

// vaSyncBuffer(..., 0) is a poll. With B pictures the tail-flush path used a
// timeout to decide the stream was over and sent the one-shot STOP; a zero
// timeout must not take that path.
void test_zero_timeout_does_not_drain()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::Options options;
    options.b_frames = true;
    iris::EncoderSession session(std::move(node), config, options, iris::Trace(false));

    iris::EncodeParams picture = params(0, 0, 0);
    picture.b_frames = 1;
    check(status_of([&] { session.configure(picture, 1920, 1080); }) == -1, "configure with B pictures");
    raw->hold_completions();
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");
    const iris::EncodeTicket ticket = session.submit(fd, kCaptureSlot, picture);
    check(status_of([&] { session.wait_timeout(ticket, 0); }) == VA_STATUS_ERROR_TIMEDOUT,
        "a zero timeout reports the picture is not ready");
    check(raw->stops() == 0, "a zero timeout does not send STOP");
    raw->release(1);
    check(session.wait(ticket).bytes.size() == kPayload, "the picture is still encodable afterwards");
    session.finish();
}

// The multi-slice controls are per-context and written once, before the
// stream starts. The firmware takes a slice budget only under CBR or with
// rate control off, so a client asking for slices under VBR is refused here
// rather than by a control write that fails halfway through configure().
void test_multi_slice_controls()
{
    {
        auto node = std::make_unique<FakeEncoderNode>(true, false, true);
        FakeEncoderNode* raw = node.get();
        iris::EncodeConfig config;
        config.codec = V4L2_PIX_FMT_H264;
        config.width = 1920;
        config.height = 1080;
        iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));
        iris::EncodeParams one = params(0, 0, 0);
        one.rate_mode = iris::RateMode::Cbr;
        check(status_of([&] { session.configure(one, 1920, 1080); }) == -1,
            "a single-slice picture configures");
        check(!raw->wrote(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE),
            "a single slice leaves the firmware's layout alone");
        session.finish();

        auto split_node = std::make_unique<FakeEncoderNode>(true, false, true);
        FakeEncoderNode* split = split_node.get();
        iris::EncoderSession split_session(
            std::move(split_node), config, iris::Options {}, iris::Trace(false));
        iris::EncodeParams two = params(0, 0, 0);
        two.rate_mode = iris::RateMode::Cbr;
        two.slices = 2;
        two.slice_mb = 4080;
        check(status_of([&] { split_session.configure(two, 1920, 1080); }) == -1,
            "two slices configure under CBR");
        check(split->value(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE)
                == V4L2_MPEG_VIDEO_MULTI_SLICE_MODE_MAX_MB,
            "the slice mode names the macroblock budget");
        check(split->value(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MAX_MB) == 4080,
            "the slice budget reaches the kernel");
        check(split->writes(V4L2_CID_MPEG_VIDEO_MULTI_SLICE_MODE) == 1,
            "the slice mode is written once");

        const int fd = dmabuf();
        check(fd >= 0, "memfd for the raw frame");
        check(status_of([&] { split_session.encode(fd, kCaptureSlot, two); }) == -1,
            "a sliced picture encodes");
        iris::EncodeParams four = two;
        four.slices = 4;
        four.slice_mb = 2040;
        check(status_of([&] { split_session.encode(fd, kCaptureSlot, four); })
                == VA_STATUS_ERROR_UNIMPLEMENTED,
            "changing the slice count mid-context is refused");
        split_session.finish();
    }

    auto vbr_node = std::make_unique<FakeEncoderNode>(true, false, true);
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession vbr_session(std::move(vbr_node), config, iris::Options {}, iris::Trace(false));
    iris::EncodeParams vbr = params(0, 0, 0);
    vbr.slices = 2;
    vbr.slice_mb = 4080;
    check(status_of([&] { vbr_session.configure(vbr, 1920, 1080); })
            == VA_STATUS_ERROR_INVALID_PARAMETER,
        "slices under VBR are refused");

    // The kernel drops the slice budget above 60 fps and codes one slice per
    // picture, with the control write and the stream both succeeding, so the
    // rate is refused here. Its rate is the truncated integer: 60000/1001 is
    // 59 and passes.
    const auto at_rate = [&](unsigned num, unsigned den) {
        iris::EncoderSession session(std::make_unique<FakeEncoderNode>(true, false, true), config,
            iris::Options {}, iris::Trace(false));
        iris::EncodeParams sliced = params(0, 0, 0);
        sliced.rate_mode = iris::RateMode::Cbr;
        sliced.slices = 2;
        sliced.slice_mb = 4080;
        sliced.frame_rate_num = num;
        sliced.frame_rate_den = den;
        return status_of([&] { session.configure(sliced, 1920, 1080); });
    };
    check(at_rate(60, 1) == -1, "slices at 60 fps configure");
    check(at_rate(60000, 1001) == -1, "slices at 59.94 fps configure");
    check(at_rate(61, 1) == VA_STATUS_ERROR_INVALID_PARAMETER, "slices at 61 fps are refused");
    check(at_rate(120, 1) == VA_STATUS_ERROR_INVALID_PARAMETER, "slices at 120 fps are refused");
}

// The layer count is a per-context control, like the slice budget: written
// once in configure(), and a later picture that changes it is refused rather
// than coded into a hierarchy the earlier pictures do not belong to.
void test_temporal_layer_controls()
{
    {
        auto node = std::make_unique<FakeEncoderNode>(true, false, false, true);
        FakeEncoderNode* raw = node.get();
        iris::EncodeConfig config;
        config.codec = V4L2_PIX_FMT_HEVC;
        config.width = 1920;
        config.height = 1080;
        iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));
        iris::EncodeParams three = params(0, 0, 0);
        three.rate_mode = iris::RateMode::Cbr;
        three.temporal_layers = 3;
        check(status_of([&] { session.configure(three, 1920, 1080); }) == -1,
            "three temporal layers configure");
        check(raw->value(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER) == 2,
            "the HEVC layer count reaches the kernel as count minus one");
        check(raw->value(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_TYPE)
                == V4L2_MPEG_VIDEO_HEVC_HIERARCHICAL_CODING_P,
            "the HEVC hierarchy is P");
        check(raw->writes(V4L2_CID_MPEG_VIDEO_HEVC_HIER_CODING_LAYER) == 1,
            "the layer count is written once");

        const int fd = dmabuf();
        check(fd >= 0, "memfd for the raw frame");
        check(status_of([&] { session.encode(fd, kCaptureSlot, three); }) == -1,
            "a layered picture encodes");
        iris::EncodeParams four = three;
        four.temporal_layers = 4;
        check(status_of([&] { session.encode(fd, kCaptureSlot, four); }) == VA_STATUS_ERROR_UNIMPLEMENTED,
            "changing the layer count mid-context is refused");
        session.finish();
    }

    auto node = std::make_unique<FakeEncoderNode>(true, false, false, true);
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));
    iris::EncodeParams two = params(0, 0, 0);
    two.rate_mode = iris::RateMode::Cbr;
    two.temporal_layers = 2;
    check(status_of([&] { session.configure(two, 1920, 1080); }) == -1,
        "two H.264 temporal layers configure");
    check(raw->value(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING) == 1,
        "H.264 enables hierarchical coding");
    check(raw->value(V4L2_CID_MPEG_VIDEO_H264_HIERARCHICAL_CODING_LAYER) == 1,
        "the H.264 layer count reaches the kernel as count minus one");
    session.finish();
}

// The ROI map is per picture: the kernel arms one metadata buffer per write
// and attaches it to the raw buffer queued next, so every picture after the
// first one that used ROI needs its own write, zeros included.
void test_roi_controls()
{
    const size_t cells = ((1920 + 15) / 16) * ((1080 + 15) / 16);
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;

    {
        // A module without the 0017 patch: the picture is refused rather than
        // coded with no ROI.
        auto node = std::make_unique<FakeEncoderNode>(true);
        FakeEncoderNode* raw = node.get();
        iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));
        iris::EncodeParams with = params(0, 0, 0);
        with.roi_map.assign(cells, 0);
        with.roi_regions = 1;
        check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1,
            "the node configures without ROI");
        const int fd = dmabuf();
        check(fd >= 0, "memfd for the raw frame");
        check(status_of([&] { session.encode(fd, kCaptureSlot, with); }) == VA_STATUS_ERROR_UNIMPLEMENTED,
            "ROI without the kernel control is refused");
        check(raw->roi_maps().empty(), "and writes nothing");
        session.finish();
    }

    {
        // The control alone is not enough: advertising and honouring ROI is
        // opt-in, so a default session neither arms a map nor takes regions.
        auto node = std::make_unique<FakeEncoderNode>(true, false, false, false, true);
        FakeEncoderNode* raw = node.get();
        iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));
        check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1,
            "a node with the ROI control configures without the opt-in");
        check(raw->roi_maps().empty(), "and arms no map without the opt-in");
        const int fd = dmabuf();
        iris::EncodeParams with = params(0, 0, 0);
        with.roi_map.assign(cells, 0);
        with.roi_regions = 1;
        check(status_of([&] { session.encode(fd, kCaptureSlot, with); })
                == VA_STATUS_ERROR_UNIMPLEMENTED,
            "ROI without the opt-in is refused");
        check(raw->roi_maps().empty(), "and still writes nothing");
        session.finish();
    }

    iris::Options roi_options;
    roi_options.roi = true;
    auto node = std::make_unique<FakeEncoderNode>(true, false, false, false, true);
    FakeEncoderNode* raw = node.get();
    iris::EncoderSession session(std::move(node), config, roi_options, iris::Trace(false));
    check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1,
        "an opted-in node with the ROI control configures");
    // The kernel builds the metadata buffer and subscribes its delivery while
    // the session starts, so the map has to be in place before the queues
    // stream. Configure arms one all-zero map; per-picture writes replace it.
    check(raw->roi_maps().size() == 1, "configure arms one map before the queues stream");
    check(raw->roi_maps()[0].size() == cells, "covering the picture's macroblock grid");
    bool pre_armed_zero = true;
    for (int32_t delta : raw->roi_maps()[0])
        pre_armed_zero = pre_armed_zero && delta == 0;
    check(pre_armed_zero, "and it is all zeros");
    const int fd = dmabuf();
    check(fd >= 0, "memfd for the raw frame");

    iris::EncodeParams first = params(0, 0, 0);
    first.roi_map.assign(cells, 0);
    first.roi_map[0] = -7;
    first.roi_map[cells - 1] = 4;
    first.roi_regions = 2;
    check(status_of([&] { session.encode(fd, kCaptureSlot, first); }) == -1, "a picture with ROI encodes");
    check(raw->roi_maps().size() == 2, "one more map was written for the picture");
    check(raw->roi_maps()[1].size() == cells, "the map covers the picture's macroblock grid");
    check(raw->roi_maps()[1][0] == -7 && raw->roi_maps()[1][cells - 1] == 4,
        "the deltas reach the kernel unchanged");

    // A picture with no regions inherits nothing.
    iris::EncodeParams second = p_params();
    check(status_of([&] { session.encode(fd, kCaptureSlot, second); }) == -1,
        "a picture without regions encodes");
    check(raw->roi_maps().size() == 3, "it still writes a map");
    check(raw->roi_maps()[2].size() == cells, "of the same size");
    bool all_zero = true;
    for (int32_t delta : raw->roi_maps()[2])
        all_zero = all_zero && delta == 0;
    check(all_zero, "and the map is all zeros, so the previous picture's regions do not carry over");

    // A map that does not match the grid is a caller bug, not a write.
    iris::EncodeParams wrong = p_params(kReconstruction + 1, kReconstruction + 2);
    wrong.roi_map.assign(16, 0);
    wrong.roi_regions = 1;
    check(status_of([&] { session.encode(fd, kCaptureSlot, wrong); }) == VA_STATUS_ERROR_INVALID_PARAMETER,
        "a map of the wrong size is refused");
    check(raw->roi_maps().size() == 3, "and nothing was written");
    session.finish();
}

void test_dynamic_frame_rate_and_output_first_sparm()
{
    // Case 1: kernel accepts both OUTPUT and CAPTURE S_PARM; OUTPUT must go first,
    // and dynamic fps changes mid-stream update both queues while keeping
    // timestamps strictly rising.
    {
        auto node = std::make_unique<FakeEncoderNode>(true);
        FakeEncoderNode* raw = node.get();
        iris::EncodeConfig config;
        config.codec = V4L2_PIX_FMT_H264;
        config.width = 1920;
        config.height = 1080;
        iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

        iris::EncodeParams first = params(0, 0, 0);
        first.frame_rate_num = 30;
        first.frame_rate_den = 1;
        first.frame_rate_set = true;
        check(status_of([&] { session.configure(first, 1920, 1080); }) == -1, "30 fps configures");
        check(raw->s_parm_calls().size() == 2 && raw->s_parm_calls()[0].queue == iris::Queue::Output
                && raw->s_parm_calls()[1].queue == iris::Queue::Capture,
            "S_PARM sets OUTPUT before CAPTURE");

        const int fd = dmabuf();
        check(fd >= 0, "memfd for dynamic fps test");
        check(session.encode(fd, kCaptureSlot, first).bytes.size() == kPayload, "first picture at 30 fps");

        // Picture without frame_rate_set leaves S_PARM alone even with default 30/1.
        iris::EncodeParams change = p_params(kReconstruction, kReconstruction + 1);
        change.frame_rate_num = 60;
        change.frame_rate_den = 1;
        change.frame_rate_set = true;
        check(session.encode(fd, kCaptureSlot, change).bytes.size() == kPayload, "mid-stream switch to 60 fps");
        check(raw->s_parm_calls().size() == 4 && raw->s_parm_calls()[2].queue == iris::Queue::Output
                && raw->s_parm_calls()[2].num == 60 && raw->s_parm_calls()[3].queue == iris::Queue::Capture
                && raw->s_parm_calls()[3].num == 60,
            "mid-stream fps change updates OUTPUT then CAPTURE");

        iris::EncodeParams implicit = p_params(kReconstruction + 1, kReconstruction + 2);
        // Default frame_rate_num = 30, frame_rate_set = false: must not revert to 30 fps.
        check(session.encode(fd, kCaptureSlot, implicit).bytes.size() == kPayload, "implicit picture keeps 60 fps");
        check(raw->s_parm_calls().size() == 4 && raw->frame_rate_num() == 60,
            "picture without FrameRate misc does not revert S_PARM");

        iris::EncodeParams slower = p_params(kReconstruction + 2, kReconstruction + 3);
        slower.frame_rate_num = 15;
        slower.frame_rate_den = 1;
        slower.frame_rate_set = true;
        check(session.encode(fd, kCaptureSlot, slower).bytes.size() == kPayload, "mid-stream switch to 15 fps");
        check(raw->s_parm_calls().size() == 6 && raw->frame_rate_num() == 15, "rate switches down to 15 fps");

        const auto& ts = raw->timestamps();
        check(ts.size() == 4 && ts[1] > ts[0] && ts[2] > ts[1] && ts[3] > ts[2],
            "timestamps rise strictly across dynamic fps changes");
        session.finish();
    }

    // Case 2: newer Iris kernel rejects CAPTURE S_PARM with EINVAL; OUTPUT succeeds
    // and dynamic fps changes only touch OUTPUT.
    {
        auto node = std::make_unique<FakeEncoderNode>(true);
        node->set_reject_capture_parm(true);
        FakeEncoderNode* raw = node.get();
        iris::EncodeConfig config;
        config.codec = V4L2_PIX_FMT_H264;
        config.width = 1920;
        config.height = 1080;
        iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));

        iris::EncodeParams first = params(0, 0, 0);
        first.frame_rate_num = 30;
        first.frame_rate_den = 1;
        check(status_of([&] { session.configure(first, 1920, 1080); }) == -1,
            "configure tolerates rejected CAPTURE S_PARM");
        const int fd = dmabuf();
        check(session.encode(fd, kCaptureSlot, first).bytes.size() == kPayload, "encodes without CAPTURE S_PARM");

        iris::EncodeParams faster = p_params(kReconstruction, kReconstruction + 1);
        faster.frame_rate_num = 60;
        faster.frame_rate_den = 1;
        faster.frame_rate_set = true;
        check(session.encode(fd, kCaptureSlot, faster).bytes.size() == kPayload,
            "dynamic fps works without CAPTURE S_PARM");
        check(raw->s_parm_calls().size() == 3 && raw->s_parm_calls()[2].queue == iris::Queue::Output
                && raw->s_parm_calls()[2].num == 60,
            "dynamic fps writes only OUTPUT once CAPTURE S_PARM was declined");
        session.finish();
    }
}

void test_staged_input_owner_lifetime()
{
    auto node = std::make_unique<FakeEncoderNode>(true);
    node->hold_completions();
    FakeEncoderNode* raw = node.get();
    iris::EncodeConfig config;
    config.codec = V4L2_PIX_FMT_H264;
    config.width = 1920;
    config.height = 1080;
    iris::EncoderSession session(std::move(node), config, iris::Options {}, iris::Trace(false));
    check(status_of([&] { session.configure(params(0, 0, 0), 1920, 1080); }) == -1, "configure");

    const int fd = memfd_create("staged-owner", MFD_CLOEXEC);
    check(fd >= 0 && ftruncate(fd, 4096) == 0, "memfd for staged owner");
    auto owner = std::make_shared<iris::StableBuffer>(
        fd, 4096, iris::MemoryOrigin::DmaHeap, iris::stable_layout(VA_FOURCC_NV12, 64, 64));
    std::weak_ptr<iris::StableBuffer> weak = owner;
    const iris::EncodeTicket ticket = session.submit(owner->fd(), owner->size(), params(0, 0, 0), owner);
    owner.reset();
    check(!weak.expired(), "staged input buffer stays alive while the picture is pending");
    raw->release(1);
    check(session.wait(ticket).bytes.size() == kPayload, "picture completes");
    check(weak.expired(), "staged input buffer is released once the picture completes");
    session.finish();
}

int main()
{
    test_default_without_controls();
    test_control_values();
    test_change_needs_a_new_context();
    test_timestamps_never_go_backwards();
    test_on_demand_idr();
    test_on_demand_idr_by_sync_frame();
    test_pipelined_pictures();
    test_intra_refresh();
    test_zero_timeout_does_not_drain();
    test_input_release_is_not_the_access_unit();
    test_drain_resolves_outstanding_pictures();
    test_coded_buffer_claim_contract();
    test_multi_slice_controls();
    test_temporal_layer_controls();
    test_roi_controls();
    test_dynamic_frame_rate_and_output_first_sparm();
    test_staged_input_owner_lifetime();
    if (failures) {
        std::cerr << failures << " encode session check(s) failed\n";
        return 1;
    }
    std::cout << "PASS encode session deblocking contract\n";
    return 0;
}
