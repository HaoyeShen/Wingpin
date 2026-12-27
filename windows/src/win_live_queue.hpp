#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace ecu::live::media {

inline uint64_t configured_image_interval(std::string_view config, uint64_t provider_floor) {
    if (config.empty()) return provider_floor;
    uint64_t value = 0;
    const auto parsed = std::from_chars(config.data(), config.data() + config.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != config.data() + config.size()) return provider_floor;
    return std::max<uint64_t>(provider_floor, value);
}

// Caller serializes access with the controller mutex. Timestamps use monotonic milliseconds.
struct Frame {
    bool audio;
    uint64_t queued_at;
    uint64_t seq;
    bool changed;
    std::vector<uint8_t> bytes;
};

class Queue {
public:
    static constexpr size_t audio_limit = 64;
    static constexpr size_t audio_byte_limit = 4 * 1024 * 1024;
    static constexpr uint64_t audio_ttl_ms = 500;
    static constexpr uint64_t image_ttl_ms = 5000;

    void configure(uint64_t interval, bool audio_required) {
        interval_ = std::max<uint64_t>(interval, 1);
        constexpr auto max_interval = (std::numeric_limits<uint64_t>::max)();
        const auto doubled = interval_ <= max_interval / 2 ? interval_ * 2 : max_interval;
        static_interval_ = std::max<uint64_t>(5000, doubled);
        audio_required_ = audio_required;
        clear();
        last_image_.reset();
    }

    void clear() {
        audio_.clear();
        audio_bytes_ = 0;
        image_.reset();
        highest_image_seq_ = 0;
        fresh_ = true;
        audio_since_image_ = false;
    }

    void request_fresh_image() {
        image_.reset();
        fresh_ = true;
    }

    bool push(Frame frame) {
        if (frame.audio) {
            prune_audio(frame.queued_at);
            if (audio_.size() >= audio_limit || frame.bytes.size() > audio_byte_limit - audio_bytes_)
                return false;
            const auto size = frame.bytes.size();
            audio_.push_back(std::move(frame));
            audio_bytes_ += size;
        } else {
            if (frame.seq && frame.seq <= highest_image_seq_) return false;
            if (frame.seq) highest_image_seq_ = frame.seq;
            // Preserve an unsent significant change while replacing its pixels with the newest frame.
            if (image_) frame.changed = frame.changed || image_->changed;
            image_ = std::move(frame);
        }
        return true;
    }

    // Exactly one writer. Once a transmit succeeds its quota counts even if
    // a concurrent privacy reset invalidated its frame as a control target.
    void note_image_sent(uint64_t now, bool same_image_generation = true) {
        last_image_ = now;
        if (same_image_generation) fresh_ = false;
        audio_since_image_ = false;
    }

    // Return milliseconds until the queued image becomes eligible, or 0 if ready now.
    // Caps at 15 ms only at caller side so privacy/cancel polling stays responsive.
    std::optional<uint64_t> next_image_wait_ms(uint64_t now) {
        if (image_ && now - image_->queued_at >= image_ttl_ms) image_.reset();
        if (!image_ || (audio_required_ && !audio_since_image_)) return std::nullopt;
        if (!last_image_) return 0;
        const uint64_t required = (image_->changed || fresh_) ? interval_ : static_interval_;
        const uint64_t elapsed = now >= *last_image_ ? now - *last_image_ : 0;
        return elapsed >= required ? 0 : (required - elapsed);
    }

    std::optional<Frame> take(uint64_t now) {
        auto frame = take_pending(now);
        if (frame && !frame->audio) note_image_sent(now);
        return frame;
    }

    // A dropped frame never gets requeued. Carry only its need for a refresh,
    // never its bytes or sequence number, until a replacement is committed.
    std::optional<Frame> take_pending(uint64_t now) {
        prune_audio(now);
        if (image_ && now - image_->queued_at >= image_ttl_ms) image_.reset();
        const bool image_due = image_ && (!audio_required_ || audio_since_image_) &&
            (!last_image_ || now - *last_image_ >=
                (image_->changed || fresh_ ? interval_ : static_interval_));
        // Alternate when both kinds are ready so a sustained microphone stream cannot starve images.
        if (image_due && (audio_.empty() || audio_since_image_)) {
            auto frame = std::move(image_);
            image_.reset();
            fresh_ = fresh_ || frame->changed;
            return frame;
        }
        if (audio_.empty()) return std::nullopt;
        Frame frame = std::move(audio_.front());
        audio_.pop_front();
        audio_bytes_ -= frame.bytes.size();
        audio_since_image_ = true;
        return frame;
    }

private:
    void prune_audio(uint64_t now) {
        while (!audio_.empty() && now - audio_.front().queued_at >= audio_ttl_ms) {
            audio_bytes_ -= audio_.front().bytes.size();
            audio_.pop_front();
        }
    }

    std::deque<Frame> audio_;
    size_t audio_bytes_ = 0;
    std::optional<Frame> image_;
    std::optional<uint64_t> last_image_;
    uint64_t interval_ = 1000;
    uint64_t static_interval_ = 5000;
    uint64_t highest_image_seq_ = 0;
    bool audio_required_ = false;
    bool audio_since_image_ = false;
    bool fresh_ = true;
};

} // namespace ecu::live::media
