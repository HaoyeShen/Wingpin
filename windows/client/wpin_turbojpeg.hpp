#pragma once

#include <turbojpeg.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace wpin::client::capture_detail {

class TurboJpegEncoder {
public:
    TurboJpegEncoder() {
        handle_ = tj3Init(TJINIT_COMPRESS);
        if (handle_ && (tj3Set(handle_, TJPARAM_SUBSAMP, TJSAMP_420) != 0 ||
                        tj3Set(handle_, TJPARAM_NOREALLOC, 1) != 0)) {
            tj3Destroy(handle_);
            handle_ = nullptr;
        }
    }
    ~TurboJpegEncoder() {
        if (handle_) tj3Destroy(handle_);
    }
    TurboJpegEncoder(const TurboJpegEncoder&) = delete;
    TurboJpegEncoder& operator=(const TurboJpegEncoder&) = delete;

    std::vector<uint8_t> encode(const uint8_t* pixels, int width, int height, float quality) {
        if (!handle_ || !pixels || width <= 0 || height <= 0 ||
            width > std::numeric_limits<int>::max() / 4 || !std::isfinite(quality)) return {};

        const int level = static_cast<int>(std::lround(std::clamp(quality, 0.30f, 0.95f) * 100));
        if (level != quality_) {
            if (tj3Set(handle_, TJPARAM_QUALITY, level) != 0) return {};
            quality_ = level;
        }
        if (width != width_ || height != height_) {
            const auto required = tj3JPEGBufSize(width, height, TJSAMP_420);
            if (!required) return {};
            if (required > capacity_) {
                scratch_ = std::make_unique_for_overwrite<uint8_t[]>(required);
                capacity_ = required;
            }
            width_ = width;
            height_ = height;
        }
        auto* output = scratch_.get();
        auto bytes = capacity_;
        // Tightly packed, top-down BGRA. JPEG consumes B/G/R at offsets 0/1/2
        // and ignores the fourth byte for both BGRX and BGRA input formats.
        if (tj3Compress8(handle_, pixels, width, width * 4, height, TJPF_BGRX, &output, &bytes) != 0 ||
            output != scratch_.get() || bytes < 4 || bytes > capacity_) return {};
        return {output, output + bytes};
    }

private:
    tjhandle handle_ = nullptr;
    std::unique_ptr<uint8_t[]> scratch_;
    size_t capacity_ = 0;
    int width_ = 0;
    int height_ = 0;
    int quality_ = 0;
};

inline std::vector<uint8_t> encode_turbojpeg(const uint8_t* pixels, int width, int height, float quality) {
    thread_local TurboJpegEncoder encoder;
    return encoder.encode(pixels, width, height, quality);
}

}  // namespace wpin::client::capture_detail
