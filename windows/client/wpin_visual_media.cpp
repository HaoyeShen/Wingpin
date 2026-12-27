#include "wpin_visual_media.hpp"

#ifdef _WIN32

#include "ecu_win.hpp"
#include "wpin_h264.hpp"
#include "wpin_rtc.hpp"
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
#include "wpin_turbojpeg.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

namespace wpin::client {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kStartupTimeout = std::chrono::seconds(2);
constexpr DWORD kPollIntervalMs = 3;
constexpr auto kMetadataAge = std::chrono::seconds(1);
// Match the freshness limit for publishing a decoded frame in service_visual.
constexpr double kMaxFrameAgeSeconds = 0.8;
constexpr size_t kInFlightLimit = 8;
constexpr int kMarkerHeight = 16;
constexpr int kMarkerBits = 64;
constexpr int kMinMarkerWidth = 4 * kMarkerBits;
constexpr int kMaxDimension = 4096;
constexpr size_t kMaxPixels = 4096 * 2304;
constexpr auto kColorBytes = size_t{4};

struct Canvas {
    int width;
    int height;
    int marker_y;
};

int even(int size) { return (size + 1) & ~1; }

Canvas canvas_for(const CapturedFrame& frame) {
    const int top = even(frame.height);
    return {std::max(kMinMarkerWidth, even(frame.width)), top + kMarkerHeight, top};
}

bool acceptable_frame(const CapturedFrame& frame) {
    if (frame.privacy_held || !std::isfinite(frame.captured_s) || frame.captured_s < 0 ||
        frame.captured_s > 100'000'000'000.0 ||
        frame.width < 16 || frame.height < 16 || frame.width > kMaxDimension ||
        frame.height > kMaxDimension - kMarkerHeight || frame.password_masks.size() > 4096 ||
        (frame.password_masked && frame.password_masks.empty())) return false;
    const auto canvas = canvas_for(frame);
    if (static_cast<size_t>(canvas.width) * canvas.height > kMaxPixels ||
        frame.bgra.size() != static_cast<size_t>(frame.width) * frame.height * kColorBytes) return false;
    return std::all_of(frame.password_masks.begin(), frame.password_masks.end(), [](const MaskRect& mask) {
        return mask.w > 0 && mask.h > 0;
    });
}

double monotonic_seconds() {
    return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

bool frame_expired(const CapturedFrame& frame) {
    return monotonic_seconds() - frame.captured_s > kMaxFrameAgeSeconds;
}

uint32_t rtp_stamp(int64_t timestamp_us) {
    // 90 kHz wraps naturally at the width of the RTP timestamp field.
    return static_cast<uint32_t>((timestamp_us / 100) * 9 + (timestamp_us % 100) * 9 / 100);
}

uint32_t marker_check(std::string_view epoch, int64_t timestamp_us, const CapturedFrame& frame) {
    // This is only a decoded-pixel consistency check. Identity and metadata
    // are supplied by the local epoch and the trusted in-flight record.
    uint32_t hash = 2166136261u;
    const auto byte = [&hash](uint8_t value) { hash = (hash ^ value) * 16777619u; };
    for (char ch : epoch) byte(static_cast<uint8_t>(ch));
    for (uint64_t value : {static_cast<uint64_t>(timestamp_us), static_cast<uint64_t>(frame.seq),
                           static_cast<uint64_t>(frame.width), static_cast<uint64_t>(frame.height)}) {
        for (unsigned bits = 0; bits < 64; bits += 8) byte(static_cast<uint8_t>(value >> bits));
    }
    return hash;
}

void black_masks(CapturedFrame& frame) {
    for (const auto& mask : frame.password_masks) {
        const int x0 = std::clamp(mask.x, 0, frame.width);
        const int y0 = std::clamp(mask.y, 0, frame.height);
        const int x1 = static_cast<int>(std::clamp<int64_t>(static_cast<int64_t>(mask.x) + mask.w, 0, frame.width));
        const int y1 = static_cast<int>(std::clamp<int64_t>(static_cast<int64_t>(mask.y) + mask.h, 0, frame.height));
        for (int y = y0; y < y1; ++y) {
            auto* row = frame.bgra.data() + (static_cast<size_t>(y) * frame.width + x0) * kColorBytes;
            for (int x = x0; x < x1; ++x, row += kColorBytes) {
                row[0] = row[1] = row[2] = 0;
                row[3] = 255;
            }
        }
    }
}

void write_canvas(const CapturedFrame& frame, Canvas canvas, uint64_t marker, std::vector<uint8_t>& pixels) {
    const size_t pitch = static_cast<size_t>(canvas.width) * kColorBytes;
    const size_t content_pitch = static_cast<size_t>(frame.width) * kColorBytes;
    pixels.resize(pitch * canvas.height);
    if (content_pitch == pitch) {
        std::memcpy(pixels.data(), frame.bgra.data(), content_pitch * frame.height);
    } else {
        for (int y = 0; y < frame.height; ++y) {
            auto* row = pixels.data() + y * pitch;
            std::memcpy(row, frame.bgra.data() + y * content_pitch, content_pitch);
            std::memset(row + content_pitch, 0, pitch - content_pitch);
        }
    }
    if (frame.height < canvas.marker_y)
        std::memset(pixels.data() + frame.height * pitch, 0, (canvas.marker_y - frame.height) * pitch);

    // The marker uses the same scanline across its full height.
    auto* marker_row = pixels.data() + canvas.marker_y * pitch;
    for (int bit = 0; bit < kMarkerBits; ++bit) {
        const uint8_t v = (marker >> (kMarkerBits - 1 - bit)) & 1 ? 255 : 0;
        const int left = bit * canvas.width / kMarkerBits;
        const int right = (bit + 1) * canvas.width / kMarkerBits;
        auto* pixel = marker_row + static_cast<size_t>(left) * kColorBytes;
        for (int x = left; x < right; ++x, pixel += kColorBytes) {
            pixel[0] = pixel[1] = pixel[2] = v;
            pixel[3] = 255;
        }
    }
    for (int y = canvas.marker_y + 1; y < canvas.height; ++y)
        std::memcpy(pixels.data() + y * pitch, marker_row, pitch);
}

bool direct_yuv_enabled() {
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
    wchar_t value[2]{};
    if (GetEnvironmentVariableW(L"WPIN_R28_WINDOW_TIMING", value, 2) == 1 && value[0] == L'1') return false;
    wchar_t codec[8]{};
    const DWORD length = GetEnvironmentVariableW(L"WPIN_JPEG_CODEC", codec, 8);
    return !(length > 0 && length < 8 && _wcsicmp(codec, L"wic") == 0);
#else
    return false;
#endif
}

bool restore_pixels(H264DecodedFrame& decoded, CapturedFrame& frame, Canvas canvas, uint64_t expected) {
    const size_t pitch = static_cast<size_t>(canvas.width) * kColorBytes;
    if (decoded.width != canvas.width || decoded.height != canvas.height) return false;
    const bool direct_yuv = !decoded.nv12.empty() && !frame.password_masked && frame.password_masks.empty() &&
        frame.width == canvas.width && frame.height == canvas.marker_y && direct_yuv_enabled();
    std::vector<uint8_t> marker_pixels;
    const uint8_t* marker_base = nullptr;
    if (direct_yuv) {
        // Convert only the exact eight marker rows with the existing BGRA conversion.
        marker_pixels = decoded.marker_bgra(canvas.marker_y + 4, 8);
        if (marker_pixels.size() != pitch * 8) return false;
        marker_base = marker_pixels.data();
    } else {
        if (!decoded.materialize_bgra() || decoded.bgra.size() != pitch * canvas.height) return false;
        marker_base = decoded.bgra.data() + (canvas.marker_y + 4) * pitch;
    }
    uint64_t marker = 0;
    for (int bit = 0; bit < kMarkerBits; ++bit) {
        const int left = bit * canvas.width / kMarkerBits;
        const int right = (bit + 1) * canvas.width / kMarkerBits;
        const int x = (left + right) / 2;
        int sum = 0;
        for (int y = 0; y < 8; ++y) {
            const auto* p = marker_base + y * pitch + static_cast<size_t>(x) * kColorBytes;
            sum += p[0] + p[1] + p[2];
        }
        const int average = sum / 24;
        if (average > 64 && average < 192) return false;
        marker = (marker << 1) | static_cast<uint64_t>(average >= 192);
    }
    if (marker != expected) return false;
    if (direct_yuv) return true;

    const size_t content_pitch = static_cast<size_t>(frame.width) * kColorBytes;
    // Reuse the verified surface buffer, compacting padded rows if necessary.
    if (content_pitch != pitch) {
        auto* pixels = decoded.bgra.data();
        for (int y = 1; y < frame.height; ++y)
            std::memmove(pixels + y * content_pitch, pixels + y * pitch, content_pitch);
    }
    decoded.bgra.resize(content_pitch * frame.height);
    frame.bgra = std::move(decoded.bgra);
    black_masks(frame);
    return true;
}

struct TrackedFrame {
    CapturedFrame frame;
    int64_t time_us;
    uint64_t marker;
    Clock::time_point deadline;
    bool sent = false;
    bool received = false;
};

class Stream {
public:
    explicit Stream(std::string_view epoch) : epoch_(epoch) {}

    void reset() {
        encoder_.reset();
        decoder_.reset();
        tracked_.clear();
        std::vector<uint8_t>().swap(canvas_pixels_);
        width_ = height_ = 0;
        last_qpc_ = -1;
    }

    bool resize_needed(const CapturedFrame& frame) const {
        return width_ != frame.width || height_ != frame.height;
    }

    bool can_submit() {
        trim();
        return tracked_.size() < kInFlightLimit;
    }

    template<class Send>
    bool submit(CapturedFrame frame, RtcLoopback& rtc, Send send, std::string& error) {
        const int64_t qpc_us = static_cast<int64_t>(std::llround(frame.captured_s * 1'000'000.0));
        if (frame.timing.source_started_s != 0) frame.timing.rtc_started_s = monotonic_seconds();
        const Canvas canvas = canvas_for(frame);
        if (resize_needed(frame)) {
            reset();
            width_ = frame.width;
            height_ = frame.height;
            const int bitrate = std::clamp(canvas.width * canvas.height * 4, 500'000, 12'000'000);
            if (!encoder_.open(canvas.width, canvas.height, 30, bitrate, error,
                               frame.timing.source_started_s != 0, frame.timing.prefer_software_codecs) ||
                !decoder_.open(canvas.width, canvas.height, error,
                               frame.timing.prefer_software_codecs && frame.width <= 480 &&
                               frame.height <= 320 && direct_yuv_enabled())) return false;
        }
        if (qpc_us <= last_qpc_) return true;
        const uint64_t marker = (static_cast<uint64_t>(frame.seq) << 32) | marker_check(epoch_, qpc_us, frame);
        // The source capture is already masked. Apply the attached masks again
        // before entering the codec, then repeat after the lossy reconstruction.
        black_masks(frame);
        write_canvas(frame, canvas, marker, canvas_pixels_);
        if (frame.timing.source_started_s != 0) frame.timing.rtc_canvas_ready_s = monotonic_seconds();
        std::vector<uint8_t>().swap(frame.bgra);
        std::vector<uint8_t>().swap(frame.jpeg);
        const bool first = last_qpc_ < 0;
        last_qpc_ = qpc_us;
        tracked_.push_back({std::move(frame), qpc_us, marker, Clock::now() + kMetadataAge});
        std::vector<H264AccessUnit> packets;
        if (!encoder_.encode(canvas_pixels_, qpc_us, first, packets, error)) return false;
        auto& input_timing = tracked_.back().frame.timing;
        if (input_timing.source_started_s != 0) input_timing.rtc_encode_ready_s = monotonic_seconds();

        for (const auto& packet : packets) {
            const auto meta = find_qpc(packet.timestamp_us);
            if (meta == tracked_.end()) continue;
            auto& timing = meta->frame.timing;
            timing.rtc_x264_applied = encoder_.uses_x264();
            if (timing.source_started_s != 0) {
                timing.rtc_packet_bytes = packet.annex_b.size();
                timing.rtc_keyframe = packet.keyframe;
                timing.rtc_fast_mode_applied = encoder_.fast_mode_applied_for_test();
                timing.rtc_encoder_workers = encoder_.worker_count_for_test();
                timing.rtc_encoder_output_probe = static_cast<int>(packet.output_probe_for_test);
            }
            const auto sent = send(packet, rtp_stamp(meta->time_us), timing);
            if (!sent) return true; // A privacy hold or epoch change cancelled this input.
            if (!*sent) {
                error = rtc.failure();
                if (error.empty()) error = "WebRTC could not send the encoded window frame";
                return false;
            }
            meta->sent = true;
        }
        return true;
    }

    bool receive(RtcLoopback& rtc, std::optional<VisualDecodedFrame>& latest, std::string& error) {
        trim();
        for (size_t i = 0; i < kInFlightLimit * 2; ++i) {
            auto packet = rtc.receive_h264();
            if (!packet) break;
            auto meta = std::find_if(tracked_.begin(), tracked_.end(), [&](const TrackedFrame& tracked) {
                return tracked.sent && !tracked.received && rtp_stamp(tracked.time_us) == packet->timestamp_90k;
            });
            if (meta == tracked_.end()) continue;
            meta->received = true;

            std::vector<H264DecodedFrame> decoded;
            auto& timing = meta->frame.timing;
            if (timing.source_started_s != 0) {
                timing.rtp_callback_s = std::chrono::duration<double>(packet->received_at.time_since_epoch()).count();
                timing.rtp_received_s = monotonic_seconds();
            }
            if (!decoder_.decode(packet->annex_b, meta->time_us, decoded, error)) return false;
            for (auto& image : decoded) {
                const auto original = find_qpc(image.timestamp_us);
                if (original == tracked_.end() || !original->received) continue;
                auto frame = std::move(original->frame);
                const auto marker = original->marker;
                tracked_.erase(original);
                if (!restore_pixels(image, frame, canvas_for(frame), marker)) {
                    error = "Decoded WebRTC frame did not match the capture stamp";
                    return false;
                }
                if (frame.timing.source_started_s != 0) frame.timing.decoded_ready_s = monotonic_seconds();
                latest = VisualDecodedFrame{std::move(frame), std::move(image)};
            }
        }
        return true;
    }

private:
    void trim() {
        const auto now = Clock::now();
        while (!tracked_.empty() && tracked_.front().deadline <= now) tracked_.pop_front();
    }

    std::deque<TrackedFrame>::iterator find_qpc(int64_t timestamp_us) {
        return std::find_if(tracked_.begin(), tracked_.end(), [&](const TrackedFrame& frame) {
            return frame.time_us == timestamp_us;
        });
    }

    std::string_view epoch_;
    H264Encoder encoder_;
    H264Decoder decoder_;
    std::deque<TrackedFrame> tracked_;
    std::vector<uint8_t> canvas_pixels_;
    int width_ = 0, height_ = 0;
    int64_t last_qpc_ = -1;
};

}  // namespace

void VisualDecodedFrame::encode_jpeg(float quality) {
    if (!yuv.nv12.empty()) {
        // NV12 is retained only for a verified, unpadded and unmasked content frame.
        const auto canvas = canvas_for(frame);
        if (frame.privacy_held || frame.password_masked || !frame.password_masks.empty() ||
            frame.width != canvas.width || frame.height != canvas.marker_y ||
            yuv.width != canvas.width || yuv.height != canvas.height ||
            yuv.nv12.size() != static_cast<size_t>(canvas.width) * canvas.height * 3 / 2) return;
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
        if (direct_yuv_enabled()) {
            thread_local capture_detail::TurboJpegEncoder encoder;
            frame.jpeg = encoder.encode_nv12(yuv.nv12.data(), frame.width, frame.height, yuv.height, quality);
            if (!frame.jpeg.empty()) {
                frame.timing.jpeg_turbo_applied = true;
                frame.timing.jpeg_nv12_applied = true;
                return;
            }
        }
#endif
        if (!yuv.materialize_bgra()) return;
        yuv.bgra.resize(static_cast<size_t>(frame.width) * frame.height * kColorBytes);
        frame.bgra = std::move(yuv.bgra);
        black_masks(frame);
    }
    frame.jpeg = encode_realtime_jpeg(frame.bgra.data(), frame.width, frame.height, quality, frame.timing);
}

struct VisualMedia::Impl {
    Impl(std::function<void()> control, std::function<void()> frame) :
        notify_control(std::move(control)), notify_frame(std::move(frame)) {}

    std::mutex lifecycle;
    mutable std::mutex state;
    // One worker drains the pending frame and the receive queue. An event
    // remembers a callback that arrives before the worker starts waiting.
    const std::shared_ptr<ecu::win::Handle> wake =
        std::make_shared<ecu::win::Handle>(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    std::thread thread;
    uint64_t generation = 0;
    uint64_t privacy_generation = 0;
    bool stopping = false;
    std::string epoch;
    std::string fault;
    std::shared_ptr<RtcLoopback> active_rtc;
    std::optional<CapturedFrame> pending;
    std::optional<VisualDecodedFrame> output;
    const std::function<void()> notify_control;
    const std::function<void()> notify_frame;

    bool current(uint64_t expected) const {
        return !stopping && generation == expected && !epoch.empty();
    }

    void clear_frames() {
        pending.reset();
        output.reset();
        ++privacy_generation;
    }

    void report(uint64_t expected, std::string error) {
        std::lock_guard lock(state);
        if (!current(expected)) return;
        fault = std::move(error);
        epoch.clear();
        active_rtc.reset();
        clear_frames();
    }

    void process(uint64_t expected, const std::string& session_epoch) {
        const auto rtc = std::make_shared<RtcLoopback>(notify_control, [wake = wake] {
            SetEvent(wake->h);
        });
        std::string error;
        if (!rtc->start(kStartupTimeout, error)) {
            report(expected, error.empty() ? "WebRTC startup failed" : std::move(error));
            return;
        }
        {
            std::lock_guard lock(state);
            if (!current(expected)) return;
            active_rtc = rtc;
        }

        Stream stream(session_epoch);
        uint64_t last_privacy = 0;
        for (;;) {
            uint64_t privacy = 0;
            bool resize = false;
            {
                std::lock_guard lock(state);
                if (!current(expected)) break;
                privacy = privacy_generation;
                if (pending && frame_expired(*pending)) pending.reset();
                resize = pending && stream.resize_needed(*pending);
                if (resize) output.reset();
            }
            if (privacy != last_privacy || resize) {
                stream.reset();
                last_privacy = privacy;
            }
            if (!rtc->is_open()) {
                error = rtc->failure();
                report(expected, error.empty() ? "WebRTC media channels closed" : std::move(error));
                break;
            }

            const auto send = [&](const H264AccessUnit& packet, uint32_t timestamp, CaptureTiming& timing)
                -> std::optional<bool> {
                std::lock_guard lock(state);
                if (!current(expected) || privacy_generation != privacy) return std::nullopt;
                if (timing.source_started_s != 0 && timing.rtp_send_started_s == 0)
                    timing.rtp_send_started_s = monotonic_seconds();
                return rtc->send_h264(packet.annex_b, timestamp);
            };
            std::optional<VisualDecodedFrame> received;
            if (!stream.receive(*rtc, received, error)) {
                report(expected, error.empty() ? "WebRTC media processing failed" : std::move(error));
                break;
            }
            std::optional<CapturedFrame> frame;
            bool published = false;
            {
                std::lock_guard lock(state);
                if (!current(expected)) break;
                if (privacy_generation == privacy) {
                    if (pending && frame_expired(*pending)) pending.reset();
                    const bool resize_pending = pending && stream.resize_needed(*pending);
                    if (resize_pending) output.reset();
                    else if (received) {
                        output = std::move(received);
                        published = true;
                    }
                    // Leave the latest raw capture in its single slot until a
                    // decoded or expired in-flight record frees space.
                    if (pending && (resize_pending || stream.can_submit()))
                        frame = std::exchange(pending, std::nullopt);
                }
            }
            if (published && notify_frame) notify_frame();
            if (frame && !stream.submit(std::move(*frame), *rtc, send, error)) {
                report(expected, error.empty() ? "WebRTC media processing failed" : std::move(error));
                break;
            }
            // Poll connection health if the transport has no frames to signal.
            WaitForSingleObject(wake->h, kPollIntervalMs);
        }
        rtc->stop();
    }

    void work() {
        for (;;) {
            uint64_t expected = 0;
            std::string session_epoch;
            {
                std::lock_guard lock(state);
                if (stopping) return;
                expected = generation;
                session_epoch = epoch;
            }
            if (session_epoch.empty()) {
                WaitForSingleObject(wake->h, INFINITE);
                continue;
            }
            try {
                process(expected, session_epoch);
            } catch (const std::exception& exception) {
                report(expected, exception.what());
            }
        }
    }

    bool send(RtcEndpoint endpoint, const std::string& message) {
        std::lock_guard lock(state);
        return active_rtc && active_rtc->send_control(endpoint, message);
    }

    std::optional<std::string> poll(RtcEndpoint endpoint) {
        std::lock_guard lock(state);
        return active_rtc ? active_rtc->receive_control(endpoint) : std::nullopt;
    }
};

VisualMedia::VisualMedia(std::function<void()> notify_control, std::function<void()> notify_frame) :
    impl_(std::make_unique<Impl>(std::move(notify_control), std::move(notify_frame))) {}
VisualMedia::~VisualMedia() { stop(); }

void VisualMedia::start(std::string epoch) {
    std::lock_guard lifecycle(impl_->lifecycle);
    {
        std::lock_guard lock(impl_->state);
        if (epoch.empty() || epoch.size() > 256) {
            impl_->fault = "Invalid WebRTC media epoch";
            return;
        }
        if (!*impl_->wake) {
            impl_->fault = "Unable to create the WebRTC media wake event";
            return;
        }
        if (impl_->epoch == epoch) return;
        impl_->epoch = std::move(epoch);
        ++impl_->generation;
        impl_->fault.clear();
        impl_->active_rtc.reset();
        impl_->clear_frames();
    }
    if (!impl_->thread.joinable()) {
        try {
            impl_->thread = std::thread([state = impl_.get()] { state->work(); });
        } catch (const std::exception& exception) {
            std::lock_guard lock(impl_->state);
            impl_->fault = exception.what();
            impl_->epoch.clear();
            return;
        }
    }
    SetEvent(impl_->wake->h);
}

void VisualMedia::stop() {
    std::lock_guard lifecycle(impl_->lifecycle);
    {
        std::lock_guard lock(impl_->state);
        impl_->stopping = true;
        ++impl_->generation;
        impl_->epoch.clear();
        impl_->active_rtc.reset();
        impl_->clear_frames();
    }
    if (*impl_->wake) SetEvent(impl_->wake->h);
    if (impl_->thread.joinable()) impl_->thread.join();
    std::lock_guard lock(impl_->state);
    impl_->stopping = false;
}

bool VisualMedia::ready() const {
    std::lock_guard lock(impl_->state);
    return impl_->active_rtc && impl_->active_rtc->is_open();
}

std::string VisualMedia::take_error() {
    std::lock_guard lock(impl_->state);
    return std::exchange(impl_->fault, {});
}

void VisualMedia::submit(CapturedFrame frame) {
    std::lock_guard lock(impl_->state);
    if (impl_->epoch.empty()) return;
    if (frame.privacy_held) {
        impl_->clear_frames();
    } else if (!acceptable_frame(frame)) {
        impl_->fault = "Captured window geometry or privacy masks cannot be encoded";
        impl_->clear_frames();
    } else {
        impl_->pending = std::move(frame);
    }
    SetEvent(impl_->wake->h);
}

std::optional<VisualDecodedFrame> VisualMedia::poll_frame() {
    std::lock_guard lock(impl_->state);
    return std::exchange(impl_->output, std::nullopt);
}

bool VisualMedia::send_from_sender(std::string message) { return impl_->send(RtcEndpoint::Sender, message); }
bool VisualMedia::send_from_receiver(std::string message) { return impl_->send(RtcEndpoint::Receiver, message); }
std::optional<std::string> VisualMedia::poll_at_sender() { return impl_->poll(RtcEndpoint::Sender); }
std::optional<std::string> VisualMedia::poll_at_receiver() { return impl_->poll(RtcEndpoint::Receiver); }

}  // namespace wpin::client

#endif
