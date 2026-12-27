#pragma once

#include <turbojpeg.h>
#include <emmintrin.h>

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
        if (!pixels || !prepare(width, height, quality)) return {};
        auto* output = scratch_.get();
        auto bytes = capacity_;
        // Tightly packed, top-down BGRA. JPEG consumes B/G/R at offsets 0/1/2
        // and ignores the fourth byte for both BGRX and BGRA input formats.
        if (tj3Compress8(handle_, pixels, width, width * 4, height, TJPF_BGRX, &output, &bytes) != 0 ||
            output != scratch_.get() || bytes < 4 || bytes > capacity_) return {};
        return {output, output + bytes};
    }

    std::vector<uint8_t> encode_nv12(const uint8_t* pixels, int width, int height,
                                     int canvas_height, float quality) {
        if (!pixels || width <= 0 || height <= 0 || (width & 1) || (height & 1) ||
            canvas_height < height || !prepare(width, height, quality)) return {};
        const size_t luma = static_cast<size_t>(width) * height;
        planes_.resize(luma + luma / 2);
        auto* y = planes_.data();
        auto* u = y + luma;
        auto* v = u + luma / 4;
        const auto* uv = pixels + static_cast<size_t>(width) * canvas_height;
        // JPEG YCbCr is full-range BT.601. Normalize studio-range NV12 and
        // split interleaved chroma, excluding the entire marker band.
        // Exactly round x * 255 / 219 (Y) or / 224 (C) for every byte.
        auto expand = [](__m128i x, int scale) {
            x = _mm_subs_epu16(x, _mm_set1_epi16(16));
            auto f = _mm_mulhi_epu16(x, _mm_set1_epi16(static_cast<short>(scale * 2)));
            return _mm_add_epi16(x, _mm_srli_epi16(_mm_add_epi16(f, _mm_set1_epi16(1)), 1));
        };
        size_t j = 0;
        for (; j + 16 <= luma; j += 16) {
            auto b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(pixels + j));
            auto lo = expand(_mm_unpacklo_epi8(b, _mm_setzero_si128()), 10774);
            auto hi = expand(_mm_unpackhi_epi8(b, _mm_setzero_si128()), 10774);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(y + j), _mm_packus_epi16(lo, hi));
        }
        for (; j < luma; ++j)
            y[j] = static_cast<uint8_t>(std::clamp(((int(pixels[j]) - 16) * 255 + 109) / 219, 0, 255));
        size_t k = 0;
        for (; k + 8 <= luma / 4; k += 8) {
            auto b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv + k * 2));
            auto U = expand(_mm_and_si128(b, _mm_set1_epi16(255)), 9070);
            auto V = expand(_mm_srli_epi16(b, 8), 9070);
            auto packed = _mm_packus_epi16(U, V);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(u + k), packed);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(v + k), _mm_srli_si128(packed, 8));
        }
        for (size_t i = k; i < luma / 4; ++i) {
            u[i] = static_cast<uint8_t>(std::clamp(((int(uv[i * 2]) - 16) * 255 + 112) / 224, 0, 255));
            v[i] = static_cast<uint8_t>(std::clamp(((int(uv[i * 2 + 1]) - 16) * 255 + 112) / 224, 0, 255));
        }
        const unsigned char* source[3]{y, u, v};
        const int strides[3]{width, width / 2, width / 2};
        auto* output = scratch_.get();
        auto bytes = capacity_;
        if (tj3CompressFromYUVPlanes8(handle_, source, width, strides, height, &output, &bytes) != 0 ||
            output != scratch_.get() || bytes < 4 || bytes > capacity_) return {};
        return {output, output + bytes};
    }

private:
    bool prepare(int width, int height, float quality) {
        if (!handle_ || width <= 0 || height <= 0 ||
            width > std::numeric_limits<int>::max() / 4 || !std::isfinite(quality)) return false;

        const int level = static_cast<int>(std::lround(std::clamp(quality, 0.30f, 0.95f) * 100));
        if (level != quality_) {
            if (tj3Set(handle_, TJPARAM_QUALITY, level) != 0) return false;
            quality_ = level;
        }
        if (width != width_ || height != height_) {
            const auto required = tj3JPEGBufSize(width, height, TJSAMP_420);
            if (!required) return false;
            if (required > capacity_) {
                scratch_ = std::make_unique_for_overwrite<uint8_t[]>(required);
                capacity_ = required;
            }
            width_ = width;
            height_ = height;
        }
        return true;
    }

    std::vector<uint8_t> planes_;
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
