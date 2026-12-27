#pragma once

#include "wpin_capture.hpp"

#ifdef _WIN32
#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <utility>

namespace wpin::client::capture_detail {

using Clock = std::chrono::steady_clock;

inline double elapsed_ms(Clock::time_point start, Clock::time_point end = Clock::now()) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

inline double seconds(Clock::time_point time) {
    return std::chrono::duration<double>(time.time_since_epoch()).count();
}

// Only used to classify live updates. Keep change rectangles, JPEG reuse,
// byte equality and all privacy decisions independent of this hint.
inline bool live_sparse_rgb(const uint8_t* a, const uint8_t* b, int w, int h) {
    if (!a || !b || w < 1 || h < 1) return false;
    const auto stride = size_t(w) * 4;
    const uint64_t threshold = (uint64_t(w) * uint64_t(h) + 99) / 100;
    uint64_t count = 0;
    for (int y = 0; y < h; ++y, a += stride, b += stride) {
        if (std::memcmp(a, b, stride) == 0) continue;
        for (size_t at = 0; at < stride; at += 4) {
            auto delta = [&](size_t i) { return a[i] > b[i] ? a[i] - b[i] : b[i] - a[i]; };
            if (delta(at) + delta(at + 1) + delta(at + 2) > 18 && ++count >= threshold) return false;
        }
    }
    return true;
}

class ImageHistory {
public:
    void clear() {
        prior_unmasked_ = false;
        previous_.clear();
        previous_dib_.reset();
        jpeg_.clear();
        identical_ = false;
    }

    void prepare(CapturedFrame& frame, const uint8_t* pixels, bool encode_jpeg, float quality, bool measure_density = false) {
        const auto bytes = static_cast<size_t>(frame.width) * frame.height * 4;
        const bool same_size = width_ == frame.width && height_ == frame.height &&
                               (previous_dib_ || previous_.size() == bytes);
        const auto* previous_pixels = previous_dib_ ? previous_dib_.get() : previous_.data();
        const bool check_jpeg_reuse = encode_jpeg && same_size && !jpeg_.empty();
        static const bool fast_frame = [] {
            wchar_t value[2]{};
            return !(GetEnvironmentVariableW(L"WPIN_LAB_FAST_FRAME", value, 2) == 1 && value[0] == L'0');
        }();
        constexpr size_t bytes_720p = size_t{1280} * 720 * 4;
        constexpr size_t bytes_4k = size_t{3840} * 2160 * 4;
        const bool reuse_compared_rows = check_jpeg_reuse && bytes >= (fast_frame ? bytes_720p : bytes_4k);
        identical_ = check_jpeg_reuse && !reuse_compared_rows &&
                     std::memcmp(previous_pixels, pixels, bytes) == 0;
        if (identical_) {
            frame.changed = false;
            std::ranges::fill(frame.changed_rect, 0);
        } else {
            frame.changed = compute_changed_rect(same_size ? previous_pixels : nullptr, pixels,
                                                 frame.width, frame.height, frame.changed_rect,
                                                 reuse_compared_rows ? &identical_ : nullptr);
        }
        frame.live_sparse = false;
        if (measure_density && encode_jpeg && same_size && frame.changed && !frame.password_masked &&
            prior_unmasked_ && int64_t(frame.changed_rect[2]) * frame.changed_rect[3] >= int64_t(frame.width) * frame.height / 100) {
            frame.timing.lab_density = 1;
            frame.live_sparse = live_sparse_rgb(previous_pixels, pixels, frame.width, frame.height);
        }
        if (!encode_jpeg) {
            jpeg_.clear();
            return;
        }
        frame.timing.jpeg_reused = identical_ && quality == quality_;
        if (!frame.timing.jpeg_reused) {
            const auto started = Clock::now();
            jpeg_ = encode_bgra_jpeg(pixels, frame.width, frame.height, quality);
            frame.timing.jpeg_ms = elapsed_ms(started);
            quality_ = quality;
        }
        frame.jpeg = jpeg_;
    }

    void store_dib(CapturedFrame& frame, std::shared_ptr<const uint8_t> dib) {
        prior_unmasked_ = !frame.password_masked;
        previous_.clear();
        previous_dib_ = std::move(dib);
        width_ = frame.width;
        height_ = frame.height;
        frame.bgra.clear();
        frame.dib_bgra = previous_dib_;
    }

    void store(CapturedFrame& frame, std::vector<uint8_t>& pixels, bool keep_bgra) {
        if (!identical_ || previous_dib_) previous_.swap(pixels);
        finish(frame, keep_bgra);
    }

    void store(CapturedFrame& frame, const uint8_t* pixels, bool keep_bgra) {
        if (!identical_ || previous_dib_) {
            previous_.assign(pixels, pixels + static_cast<size_t>(frame.width) * frame.height * 4);
        }
        finish(frame, keep_bgra);
    }

private:
    void finish(CapturedFrame& frame, bool keep_bgra) {
        prior_unmasked_ = !frame.password_masked;
        previous_dib_.reset();
        width_ = frame.width;
        height_ = frame.height;
        frame.dib_bgra.reset();
        if (keep_bgra) frame.bgra = previous_;
        else frame.bgra.clear();
    }

    std::vector<uint8_t> previous_;
    std::shared_ptr<const uint8_t> previous_dib_;
    std::vector<uint8_t> jpeg_;
    int width_ = 0, height_ = 0;
    float quality_ = 0;
    bool identical_ = false;
    bool prior_unmasked_ = false;
};

}  // namespace wpin::client::capture_detail
#endif
