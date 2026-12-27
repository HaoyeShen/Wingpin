#include "wpin_h264.hpp"

#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
#include "wpin_x264.hpp"
#endif

#ifdef _WIN32

#include <windows.h>
#include <icodecapi.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#if defined(__SSE2__) || (defined(_M_X64) && !defined(_M_ARM64EC))
#include <emmintrin.h>
#define WPIN_H264_SSE2 1
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

namespace wpin::client {
namespace {

using Microsoft::WRL::ComPtr;
using Bytes = std::span<const uint8_t>;
constexpr size_t kMaxAccessUnit = 16 * 1024 * 1024;
constexpr UINT32 kMaxWidth = 4096;
constexpr UINT32 kMaxHeight = 4096;
constexpr size_t kMaxPixels = 4096 * 2304;
constexpr auto kMaxTimestamp = std::numeric_limits<int64_t>::max() / 10;
constexpr auto kNoTime = int64_t{-1};
constexpr std::array<uint8_t, 4> kStartCode{0, 0, 0, 1};

// The names in codecapi.h map to library GUID exports on some SDKs.
template<class... Tail>
constexpr GUID codec_guid(unsigned long a, unsigned short b, unsigned short c, Tail... tail) {
    return {a, b, c, {static_cast<unsigned char>(tail)...}};
}

constexpr GUID kMicrosoftEncoder{0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}};
constexpr GUID kMicrosoftDecoder{0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};
constexpr GUID kLowLatency = codec_guid(STATIC_CODECAPI_AVLowLatencyMode);
constexpr GUID kForceKeyframe = codec_guid(STATIC_CODECAPI_AVEncVideoForceKeyFrame);
constexpr GUID kBFrames = codec_guid(STATIC_CODECAPI_AVEncMPVDefaultBPictureCount);
constexpr GUID kGop = codec_guid(STATIC_CODECAPI_AVEncMPVGOPSize);
constexpr GUID kQualityVsSpeed = codec_guid(STATIC_CODECAPI_AVEncCommonQualityVsSpeed);
constexpr GUID kWorkerThreads = codec_guid(STATIC_CODECAPI_AVEncNumWorkerThreads);

bool dimensions_valid(int width, int height) {
    return width >= 16 && height >= 16 && !(width & 1) && !(height & 1) &&
        width <= static_cast<int>(kMaxWidth) && height <= static_cast<int>(kMaxHeight) &&
        static_cast<size_t>(width) * height <= kMaxPixels;
}

bool fail(std::string& error, const char* name, HRESULT hr = E_INVALIDARG) {
    char hex[16]{};
    std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(static_cast<DWORD>(hr)));
    error = std::string(name) + " (" + hex + ")";
    return false;
}

HRESULT configure(ICodecAPI* codec, const GUID& property, UINT32 value, bool boolean = false) {
    if (!codec) return E_NOINTERFACE;
    VARIANT v{};
    if (boolean) {
        v.vt = VT_BOOL;
        v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    } else {
        v.vt = VT_UI4;
        v.ulVal = value;
    }
    return codec->SetValue(&property, &v);
}

struct Transform {
    ComPtr<IMFTransform> mft;
    ComPtr<ICodecAPI> codec;
    bool mf = false;
    bool com = false;
    int width = 0, height = 0;
    int64_t base_time = kNoTime, last_input = kNoTime;

    ~Transform() { close(); }

    HRESULT create(const GUID& id, int w, int h) {
        const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return initialized;
        com = SUCCEEDED(initialized);
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        if (FAILED(hr)) return hr;
        mf = true;
        hr = CoCreateInstance(id, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(mft.GetAddressOf()));
        if (FAILED(hr)) return hr;
        mft.As(&codec);
        width = w;
        height = h;
        return S_OK;
    }

    HRESULT start() {
        const auto hr = mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        if (FAILED(hr)) return hr;
        return mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    }

    void close() {
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
        codec.Reset();
        mft.Reset();
        if (mf) MFShutdown();
        if (com) CoUninitialize();
        mf = com = false;
        width = height = 0;
        base_time = last_input = kNoTime;
    }

    bool valid_timestamp(int64_t timestamp) const {
        return timestamp >= 0 && timestamp <= kMaxTimestamp && timestamp > last_input;
    }

    int64_t relative_ticks(int64_t timestamp) {
        if (base_time == kNoTime) base_time = timestamp;
        return (timestamp - base_time) * 10;
    }

    bool sample_time(IMFSample& sample, int64_t& timestamp) const {
        LONGLONG ticks = 0;
        if (base_time < 0 || FAILED(sample.GetSampleTime(&ticks)) || ticks < 0 ||
            ticks / 10 > kMaxTimestamp - base_time) return false;
        timestamp = base_time + ticks / 10;
        return true;
    }
};

HRESULT media_type(ComPtr<IMFMediaType>& type, const GUID& subtype, int width, int height, int fps) {
    HRESULT hr = MFCreateMediaType(type.GetAddressOf());
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, subtype);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, width, height);
    if (SUCCEEDED(hr) && fps > 0) hr = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, fps, 1);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
    return hr;
}

bool is_single_stream_sync_transform(IMFTransform& transform) {
    DWORD inputs = 0, outputs = 0;
    if (transform.GetStreamCount(&inputs, &outputs) != S_OK || inputs != 1 || outputs != 1) return false;
    ComPtr<IMFAttributes> attrs;
    const auto hr = transform.GetAttributes(attrs.GetAddressOf());
    if (hr == E_NOTIMPL) return true;
    if (hr != S_OK || !attrs) return false;
    UINT32 asynchronous = 0;
    const auto lookup = attrs->GetUINT32(MF_TRANSFORM_ASYNC, &asynchronous);
    return lookup == MF_E_ATTRIBUTENOTFOUND || (lookup == S_OK && asynchronous == 0);
}

HRESULT input_sample(IMFTransform& mft, Bytes bytes, int64_t ticks, int64_t duration, ComPtr<IMFSample>& sample) {
    MFT_INPUT_STREAM_INFO desc{};
    HRESULT hr = mft.GetInputStreamInfo(0, &desc);
    if (FAILED(hr)) return hr;
    if (desc.cbAlignment > 512) return E_INVALIDARG;
    const DWORD alignment = std::bit_ceil(std::max<DWORD>(desc.cbAlignment, 1)) - 1;
    ComPtr<IMFMediaBuffer> buffer;
    hr = MFCreateAlignedMemoryBuffer(static_cast<DWORD>(bytes.size()), alignment, buffer.GetAddressOf());
    if (FAILED(hr)) return hr;
    BYTE* memory = nullptr;
    hr = buffer->Lock(&memory, nullptr, nullptr);
    if (FAILED(hr)) return hr;
    std::memcpy(memory, bytes.data(), bytes.size());
    hr = buffer->Unlock();
    if (SUCCEEDED(hr)) hr = buffer->SetCurrentLength(static_cast<DWORD>(bytes.size()));
    if (SUCCEEDED(hr)) hr = MFCreateSample(sample.GetAddressOf());
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(ticks);
    if (SUCCEEDED(hr) && duration > 0) hr = sample->SetSampleDuration(duration);
    return hr;
}

HRESULT output_sample(IMFTransform& mft, DWORD reserve, ComPtr<IMFSample>& sample,
                      bool* clean_sample = nullptr) {
    if (clean_sample) *clean_sample = false;
    MFT_OUTPUT_STREAM_INFO desc{};
    HRESULT hr = mft.GetOutputStreamInfo(0, &desc);
    if (FAILED(hr)) return hr;
    if (!(desc.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
        const DWORD capacity = std::max(desc.cbSize, reserve);
        if (!capacity || capacity > kMaxAccessUnit || desc.cbAlignment > 512) return E_INVALIDARG;
        const DWORD alignment = std::bit_ceil(std::max<DWORD>(desc.cbAlignment, 1)) - 1;
        ComPtr<IMFMediaBuffer> buffer;
        hr = MFCreateAlignedMemoryBuffer(capacity, alignment, buffer.GetAddressOf());
        if (SUCCEEDED(hr)) hr = MFCreateSample(sample.GetAddressOf());
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
        if (FAILED(hr)) return hr;
    }
    MFT_OUTPUT_DATA_BUFFER data{};
    DWORD status = 0;
    data.pSample = sample.Get();
    hr = mft.ProcessOutput(0, 1, &data, &status);
    const bool returned_events = data.pEvents != nullptr;
    if (data.pEvents) data.pEvents->Release();
    if (data.pSample != sample.Get()) sample.Attach(data.pSample);
    if (FAILED(hr)) return hr;
    if (data.dwStatus == MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) sample.Reset();
    if (clean_sample)
        *clean_sample = hr == S_OK && sample && data.dwStatus == 0 && status == 0 && !returned_events;
    return S_OK;
}

class BufferLock {
public:
    ~BufferLock() { if (data) buffer->Unlock(); }

    HRESULT open(IMFSample& sample) {
        HRESULT hr = sample.ConvertToContiguousBuffer(buffer.GetAddressOf());
        if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, &length);
        return hr;
    }

    HRESULT open(const ComPtr<IMFMediaBuffer>& media) {
        buffer = media;
        return buffer->Lock(&data, nullptr, &length);
    }

    Bytes bytes() const { return {data, length}; }

private:
    ComPtr<IMFMediaBuffer> buffer;
    BYTE* data = nullptr;
    DWORD length = 0;
};

uint8_t clamp_byte(int value) {
    return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

#ifdef WPIN_H264_SSE2
__m128i bgra_luma4_sse2(__m128i low, __m128i high) {
    const auto weights = _mm_setr_epi16(25, 129, 66, 0, 25, 129, 66, 0);
    const auto lo_pairs = _mm_madd_epi16(low, weights);
    const auto hi_pairs = _mm_madd_epi16(high, weights);
    const auto lo = _mm_add_epi32(lo_pairs, _mm_srli_si128(lo_pairs, 4));
    const auto hi = _mm_add_epi32(hi_pairs, _mm_srli_si128(hi_pairs, 4));
    const auto luma = _mm_unpacklo_epi64(_mm_shuffle_epi32(lo, _MM_SHUFFLE(2, 0, 2, 0)),
                                        _mm_shuffle_epi32(hi, _MM_SHUFFLE(2, 0, 2, 0)));
    return _mm_srli_epi32(_mm_add_epi32(luma, _mm_set1_epi32((16 << 8) + 128)), 8);
}

void store_four_bytes_sse2(uint8_t* output, __m128i packed) {
    const auto bytes = static_cast<uint32_t>(_mm_cvtsi128_si32(packed));
    std::memcpy(output, &bytes, sizeof(bytes));
}

void bgra_block_to_nv12_sse2(const uint8_t* top, const uint8_t* bottom,
                            uint8_t* top_y, uint8_t* bottom_y, uint8_t* uv) {
    const auto zero = _mm_setzero_si128();
    const auto top_pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(top));
    const auto bottom_pixels = _mm_loadu_si128(reinterpret_cast<const __m128i*>(bottom));
    const auto top_low = _mm_unpacklo_epi8(top_pixels, zero);
    const auto top_high = _mm_unpackhi_epi8(top_pixels, zero);
    const auto bottom_low = _mm_unpacklo_epi8(bottom_pixels, zero);
    const auto bottom_high = _mm_unpackhi_epi8(bottom_pixels, zero);
    const auto luma = _mm_packs_epi32(bgra_luma4_sse2(top_low, top_high), bgra_luma4_sse2(bottom_low, bottom_high));
    const auto packed_y = _mm_packus_epi16(luma, zero);
    store_four_bytes_sse2(top_y, packed_y);
    store_four_bytes_sse2(bottom_y, _mm_srli_si128(packed_y, 4));

    const auto left = _mm_add_epi16(top_low, bottom_low);
    const auto right = _mm_add_epi16(top_high, bottom_high);
    const auto sums = _mm_unpacklo_epi64(_mm_add_epi16(left, _mm_srli_si128(left, 8)),
                                        _mm_add_epi16(right, _mm_srli_si128(right, 8)));
    // Average the four pixels once, retaining the scalar (+2) rounding before the color matrix.
    const auto average = _mm_srli_epi16(_mm_add_epi16(sums, _mm_set1_epi16(2)), 2);
    const auto u_pairs = _mm_madd_epi16(average, _mm_setr_epi16(112, -74, -38, 0, 112, -74, -38, 0));
    const auto v_pairs = _mm_madd_epi16(average, _mm_setr_epi16(-18, -94, 112, 0, -18, -94, 112, 0));
    const auto u = _mm_add_epi32(u_pairs, _mm_srli_si128(u_pairs, 4));
    const auto v = _mm_add_epi32(v_pairs, _mm_srli_si128(v_pairs, 4));
    const auto chroma = _mm_unpacklo_epi64(_mm_unpacklo_epi32(u, v), _mm_unpackhi_epi32(u, v));
    const auto rounded = _mm_srai_epi32(_mm_add_epi32(chroma, _mm_set1_epi32((128 << 8) + 128)), 8);
    store_four_bytes_sse2(uv, _mm_packus_epi16(_mm_packs_epi32(rounded, zero), zero));
}
#endif

void nv12_from_bgra(Bytes bgra, int width, int height, std::vector<uint8_t>& nv12) {
    const size_t luma_size = static_cast<size_t>(width) * height;
    nv12.resize(luma_size + luma_size / 2);
    auto* y_plane = nv12.data();
    auto* uv_plane = y_plane + luma_size;
    for (int y = 0; y < height; y += 2) {
        const auto row = static_cast<size_t>(y) * width;
        int x = 0;
#ifdef WPIN_H264_SSE2
        for (; x + 4 <= width; x += 4) {
            const size_t p = row + x;
            bgra_block_to_nv12_sse2(bgra.data() + p * 4, bgra.data() + (p + width) * 4,
                                    y_plane + p, y_plane + p + width, uv_plane + row / 2 + x);
        }
#endif
        for (; x < width; x += 2) {
            const size_t p = row + x;
            const auto y_value = [&](size_t i) {
                const auto* pixel = bgra.data() + i * 4;
                y_plane[i] = static_cast<uint8_t>(((66 * pixel[2] + 129 * pixel[1] + 25 * pixel[0] + 128) >> 8) + 16);
            };
            for (const auto i : {p, p + 1, p + width, p + width + 1}) y_value(i);
            const auto average = [&](size_t c) {
                return (bgra[p * 4 + c] + bgra[(p + 1) * 4 + c] +
                        bgra[(p + width) * 4 + c] + bgra[(p + width + 1) * 4 + c] + 2) / 4;
            };
            const int b = average(0), g = average(1), r = average(2);
            const auto chroma = row / 2 + x;
            uv_plane[chroma] = clamp_byte(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            uv_plane[chroma + 1] = clamp_byte(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
    }
}

struct Nal {
    Bytes bytes;
    int type() const { return bytes[0] & 31; }
};

size_t start_code(Bytes bytes, size_t from, size_t& length) {
    for (size_t offset = from; offset + 2 < bytes.size(); ++offset) {
        if (bytes[offset] || bytes[offset + 1]) continue;
        if (bytes[offset + 2] == 1) { length = 3; return offset; }
        if (offset + 3 < bytes.size() && !bytes[offset + 2] && bytes[offset + 3] == 1) {
            length = 4;
            return offset;
        }
    }
    return bytes.size();
}

bool parse_annex_b(Bytes bytes, std::vector<Nal>& nals) {
    if (bytes.empty() || bytes.size() > kMaxAccessUnit) return false;
    size_t prefix = 0;
    size_t offset = start_code(bytes, 0, prefix);
    if (offset > 3 || offset == bytes.size()) return false;
    if (std::any_of(bytes.begin(), bytes.begin() + offset, [](uint8_t value) { return value != 0; })) return false;
    while (offset < bytes.size()) {
        const size_t payload = offset + prefix;
        offset = start_code(bytes, payload, prefix);
        size_t end = offset;
        while (end > payload && bytes[end - 1] == 0) --end;
        if (end <= payload || bytes[payload] & 0x80u || (bytes[payload] & 31u) == 0 || nals.size() >= 1024) {
            return false;
        }
        nals.push_back({bytes.subspan(payload, end - payload)});
    }
    return !nals.empty();
}

void append_nal(std::vector<uint8_t>& bytes, Bytes nal) {
    bytes.insert(bytes.end(), kStartCode.begin(), kStartCode.end());
    bytes.insert(bytes.end(), nal.begin(), nal.end());
}

struct Layout {
    int width = 0, height = 0, x = 0, y = 0;
    bool operator==(const Layout&) const = default;
};

#ifdef WPIN_H264_SSE2
__m128i nv12_channel_sse2(__m128i low_luma, __m128i high_luma, __m128i chroma) {
    const auto low = _mm_add_epi32(low_luma, _mm_unpacklo_epi32(chroma, chroma));
    const auto high = _mm_add_epi32(high_luma, _mm_unpackhi_epi32(chroma, chroma));
    const auto shifted = _mm_packs_epi32(_mm_srai_epi32(low, 8), _mm_srai_epi32(high, 8));
    return _mm_packus_epi16(shifted, _mm_setzero_si128());
}

void nv12_row8_to_bgra_sse2(const uint8_t* luma, uint8_t* bgra, __m128i blue, __m128i green, __m128i red) {
    const auto zero = _mm_setzero_si128();
    const auto loaded = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(luma));
    const auto luma16 = _mm_unpacklo_epi8(_mm_subs_epu8(loaded, _mm_set1_epi8(16)), zero);
    const auto scale = _mm_set1_epi32(298); // Pairs of 16-bit coefficients (298, 0).
    const auto round = _mm_set1_epi32(128);
    const auto low = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(luma16, zero), scale), round);
    const auto high = _mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(luma16, zero), scale), round);
    const auto b = nv12_channel_sse2(low, high, blue);
    const auto g = nv12_channel_sse2(low, high, green);
    const auto r = nv12_channel_sse2(low, high, red);
    const auto bg = _mm_unpacklo_epi8(b, g);
    const auto ra = _mm_unpacklo_epi8(r, _mm_set1_epi8(-1));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(bgra), _mm_unpacklo_epi16(bg, ra));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(bgra + 16), _mm_unpackhi_epi16(bg, ra));
}
#endif

void bgra_from_nv12(Bytes nv12, size_t pitch, const Layout& layout, int width, int height, uint8_t* bgra) {
    const auto* luma_plane = nv12.data();
    const auto* chroma_plane = luma_plane + pitch * layout.height;
    const size_t bgra_stride = static_cast<size_t>(width) * 4;
    for (int y = 0; y < height; y += 2) {
        const auto source_y = static_cast<size_t>(y + layout.y);
        const auto* top_luma = luma_plane + source_y * pitch + layout.x;
        const auto* bottom_luma = top_luma + pitch;
        const auto* uv = chroma_plane + (source_y / 2) * pitch + layout.x;
        auto* top_bgra = bgra + static_cast<size_t>(y) * bgra_stride;
        auto* bottom_bgra = top_bgra + bgra_stride;
        int x = 0;
#ifdef WPIN_H264_SSE2
        for (; x + 8 <= width; x += 8) {
            const auto packed = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(uv + x));
            const auto uv16 = _mm_sub_epi16(_mm_unpacklo_epi8(packed, _mm_setzero_si128()), _mm_set1_epi16(128));
            const auto blue = _mm_madd_epi16(uv16, _mm_setr_epi16(516, 0, 516, 0, 516, 0, 516, 0));
            const auto green = _mm_madd_epi16(uv16, _mm_setr_epi16(-100, -208, -100, -208, -100, -208, -100, -208));
            const auto red = _mm_madd_epi16(uv16, _mm_setr_epi16(0, 409, 0, 409, 0, 409, 0, 409));
            const size_t pixel = static_cast<size_t>(x) * 4;
            nv12_row8_to_bgra_sse2(top_luma + x, top_bgra + pixel, blue, green, red);
            nv12_row8_to_bgra_sse2(bottom_luma + x, bottom_bgra + pixel, blue, green, red);
        }
#endif
        for (; x < width; x += 2) {
            // Each NV12 chroma pair contributes to four pixels at an even crop origin.
            const int u = uv[x] - 128, v = uv[x + 1] - 128;
            const int blue = 516 * u + 128;
            const int green = -100 * u - 208 * v + 128;
            const int red = 409 * v + 128;
            const auto convert = [&](int y_value, uint8_t* out) {
                const int luma = 298 * std::max(0, y_value - 16);
                out[0] = clamp_byte((luma + blue) >> 8);
                out[1] = clamp_byte((luma + green) >> 8);
                out[2] = clamp_byte((luma + red) >> 8);
                out[3] = 255;
            };
            const size_t pixel = static_cast<size_t>(x) * 4;
            convert(top_luma[x], top_bgra + pixel);
            convert(top_luma[x + 1], top_bgra + pixel + 4);
            convert(bottom_luma[x], bottom_bgra + pixel);
            convert(bottom_luma[x + 1], bottom_bgra + pixel + 4);
        }
    }
}

class SpsBits {
public:
    explicit SpsBits(Bytes ebsp) {
        size_t zeros = 0;
        for (const uint8_t byte : ebsp) {
            if (zeros == 2 && byte == 3) { zeros = 0; continue; }
            buffer.push_back(byte);
            zeros = byte ? 0 : zeros + 1;
        }
    }

    unsigned read(unsigned count) {
        unsigned value = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto offset = position++;
            if (offset / 8 >= buffer.size()) { ok = false; return 0; }
            value = (value << 1) | ((buffer[offset / 8] >> (7 - offset % 8)) & 1u);
        }
        return value;
    }

    unsigned ue() {
        unsigned zeroes = 0;
        while (!read(1) && ok) {
            if (++zeroes > 20) { ok = false; return 0; }
        }
        return ((1u << zeroes) - 1u) + read(zeroes);
    }

    void se() { ue(); }

    bool ok = true;

private:
    std::vector<uint8_t> buffer;
    size_t position = 0;
};

bool sequence_layout(Bytes nal, int width, int height, Layout& layout) {
    if (nal.size() < 5 || nal.size() > 4096) return false;
    SpsBits bits(nal.subspan(1));
    const auto profile = bits.read(8);
    if (profile != 66 && profile != 77 && profile != 88) return false;
    bits.read(8); // constraint flags
    bits.read(8); // level
    if (bits.ue() > 31 || bits.ue() > 12) return false;
    const unsigned order = bits.ue();
    if (order == 0 && bits.ue() > 12) return false;
    if (order == 1) {
        bits.read(1);
        bits.se();
        bits.se();
        const unsigned cycle = bits.ue();
        if (cycle > 255) return false;
        for (unsigned i = 0; i < cycle; ++i) bits.se();
    }
    if (order > 2 || bits.ue() > 16) return false;
    bits.read(1); // gaps_in_frame_num_value_allowed_flag
    const unsigned columns = bits.ue() + 1;
    const unsigned rows = bits.ue() + 1;
    if (!bits.read(1)) return false; // only progressive 4:2:0
    bits.read(1); // direct_8x8_inference_flag
    unsigned left = 0, right = 0, top = 0, bottom = 0;
    if (bits.read(1)) {
        left = bits.ue() * 2;
        right = bits.ue() * 2;
        top = bits.ue() * 2;
        bottom = bits.ue() * 2;
    }
    if (!bits.ok || columns > kMaxWidth / 16 || rows > kMaxHeight / 16) return false;
    const unsigned coded_width = columns * 16, coded_height = rows * 16;
    if (static_cast<size_t>(coded_width) * coded_height > kMaxPixels ||
        left + right >= coded_width || top + bottom >= coded_height ||
        coded_width - left - right != static_cast<unsigned>(width) ||
        coded_height - top - bottom != static_cast<unsigned>(height)) return false;
    layout = {static_cast<int>(coded_width), static_cast<int>(coded_height), static_cast<int>(left), static_cast<int>(top)};
    return true;
}

}  // namespace

struct H264Encoder::Impl {
    enum class OutputStatusMode { disabled, skip, verify };
    Transform transform;
    int64_t duration = 0;
    std::vector<uint8_t> input;
    std::vector<uint8_t> sps, pps;
    bool fast_mode_applied = false;
    int worker_count = 0;
    OutputStatusMode output_status_mode = OutputStatusMode::disabled;
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
    std::unique_ptr<X264Encoder> x264;
#endif

    void parameters(const std::vector<Nal>& nals) {
        for (const auto nal : nals) {
            if (nal.type() == 7) sps.assign(nal.bytes.begin(), nal.bytes.end());
            if (nal.type() == 8) pps.assign(nal.bytes.begin(), nal.bytes.end());
        }
    }

    void media_parameters() {
        ComPtr<IMFMediaType> type;
        UINT32 length = 0;
        if (FAILED(transform.mft->GetOutputCurrentType(0, type.GetAddressOf())) ||
            FAILED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &length)) ||
            !length || length > 8192) return;
        std::vector<uint8_t> header(length);
        if (FAILED(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), length, nullptr))) return;
        std::vector<Nal> nals;
        if (parse_annex_b(header, nals)) parameters(nals);
    }

    HRESULT collect(std::vector<H264AccessUnit>& packets, bool after_input = false) {
        bool verify_next_output = false;
        for (int i = 0; i < 16; ++i) {
            ComPtr<IMFSample> sample;
            const auto pixels = static_cast<size_t>(transform.width) * transform.height;
            const auto reserve = static_cast<DWORD>(pixels * 3 / 2 + 64 * 1024);
            const bool check_status = after_input && output_status_mode != OutputStatusMode::disabled && i < 15;
            bool clean_sample = false;
            HRESULT hr = output_sample(*transform.mft.Get(), reserve, sample, check_status ? &clean_sample : nullptr);
            if (verify_next_output) {
                packets.back().output_probe_for_test = hr == MF_E_TRANSFORM_NEED_MORE_INPUT
                    ? EncoderOutputProbe::verified_empty : EncoderOutputProbe::unexpected_output;
                verify_next_output = false;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_OK;
            if (FAILED(hr)) return hr;
            if (!sample) continue;
            BufferLock buffer;
            hr = buffer.open(*sample.Get());
            if (FAILED(hr)) return hr;
            std::vector<Nal> nals;
            if (!parse_annex_b(buffer.bytes(), nals)) return MF_E_INVALID_STREAM_DATA;
            parameters(nals);
            const bool vcl = std::any_of(nals.begin(), nals.end(), [](const Nal& n) {
                return n.type() >= 1 && n.type() <= 5;
            });
            if (!vcl) continue;
            H264AccessUnit packet;
            if (!transform.sample_time(*sample.Get(), packet.timestamp_us)) return MF_E_NO_SAMPLE_TIMESTAMP;
            packet.keyframe = std::any_of(nals.begin(), nals.end(), [](const Nal& n) { return n.type() == 5; });
            if (packet.keyframe) {
                if (sps.empty() || pps.empty()) media_parameters();
                if (sps.empty() || pps.empty()) return MF_E_INVALID_STREAM_DATA;
                for (const auto nal : nals) {
                    if (nal.type() == 9) append_nal(packet.annex_b, nal.bytes);
                }
                append_nal(packet.annex_b, sps);
                append_nal(packet.annex_b, pps);
            }
            for (const auto nal : nals) {
                if (packet.keyframe && (nal.type() == 7 || nal.type() == 8 || nal.type() == 9)) continue;
                append_nal(packet.annex_b, nal.bytes);
            }
            if (packet.annex_b.size() > kMaxAccessUnit) return MF_E_INVALID_STREAM_DATA;
            packets.push_back(std::move(packet));
            if (clean_sample) {
                DWORD ready = 0;
                const auto readiness = transform.mft->GetOutputStatus(&ready);
                if (readiness == S_OK && ready == 0) {
                    if (output_status_mode == OutputStatusMode::skip) {
                        packets.back().output_probe_for_test = EncoderOutputProbe::skipped;
                        return S_OK;
                    }
                    verify_next_output = true;
                }
                if (readiness == E_NOTIMPL) output_status_mode = OutputStatusMode::disabled;
            }
        }
        return E_UNEXPECTED;
    }
};

H264Encoder::H264Encoder() = default;
H264Encoder::~H264Encoder() = default;

bool H264Encoder::open(int width, int height, int fps, int bitrate, std::string& error, bool allow_bench_fast_mode, bool prefer_software) {
    reset();
    error.clear();
    if (!dimensions_valid(width, height) || fps < 1 || fps > 60 || bitrate < 10000 || bitrate > 50'000'000) {
        return fail(error, "Invalid H.264 encoder settings");
    }

    auto impl = std::make_unique<Impl>();
    auto& transform = impl->transform;
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
    if (prefer_software) {
        auto software = std::make_unique<X264Encoder>();
        if (software->open(width, height, fps, bitrate, error)) {
            impl->x264 = std::move(software);
            transform.width = width;
            transform.height = height;
            impl_ = std::move(impl);
            return true;
        }
        error.clear();
    }
#else
    (void)prefer_software;
#endif
    HRESULT hr = transform.create(kMicrosoftEncoder, width, height);
    if (FAILED(hr)) return fail(error, "Microsoft H.264 encoder is unavailable", hr);
    const HRESULT low_latency = configure(transform.codec.Get(), kLowLatency, 1, true);
    configure(transform.codec.Get(), kBFrames, 0);
    configure(transform.codec.Get(), kGop, static_cast<UINT32>(fps));

    ComPtr<IMFMediaType> output, input;
    hr = media_type(output, MFVideoFormat_H264, width, height, fps);
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate));
    if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);
    if (SUCCEEDED(hr)) hr = transform.mft->SetOutputType(0, output.Get(), 0);

    if (SUCCEEDED(hr)) hr = media_type(input, MFVideoFormat_NV12, width, height, fps);
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(width));
    if (SUCCEEDED(hr)) hr = transform.mft->SetInputType(0, input.Get(), 0);
    if (SUCCEEDED(hr) && FAILED(low_latency)) hr = configure(transform.codec.Get(), kLowLatency, 1, true);
    auto* codec = transform.codec.Get();
    wchar_t fast_mode[2]{};
    const bool fast_mode_requested = SUCCEEDED(hr) && allow_bench_fast_mode && codec &&
        GetEnvironmentVariableW(L"WPIN_BENCH_H264_FAST", fast_mode, 2) == 1 && fast_mode[0] == L'1';
    const bool fast_mode_set = fast_mode_requested && codec->IsSupported(&kQualityVsSpeed) == S_OK &&
        SUCCEEDED(configure(codec, kQualityVsSpeed, 0));

    // Keep low latency enabled: the Microsoft encoder parallelizes slices of a single frame.
    wchar_t workers[2]{};
    UINT32 worker_count_requested = 0;
    if (SUCCEEDED(hr) && allow_bench_fast_mode && codec &&
        GetEnvironmentVariableW(L"WPIN_BENCH_H264_WORKERS", workers, 2) == 1 &&
        workers[0] >= L'1' && workers[0] <= L'4') {
        worker_count_requested = static_cast<UINT32>(workers[0] - L'0');
    }
    const bool workers_set = worker_count_requested && codec->IsSupported(&kWorkerThreads) == S_OK &&
        configure(codec, kWorkerThreads, worker_count_requested) == S_OK;

    wchar_t output_status[2]{};
    if (SUCCEEDED(hr) && allow_bench_fast_mode &&
        GetEnvironmentVariableW(L"WPIN_BENCH_H264_OUTPUT_STATUS", output_status, 2) == 1 &&
        (output_status[0] == L'1' || output_status[0] == L'2') &&
        is_single_stream_sync_transform(*transform.mft.Get())) {
        impl->output_status_mode = output_status[0] == L'1' ? Impl::OutputStatusMode::skip : Impl::OutputStatusMode::verify;
    }

    if (SUCCEEDED(hr)) hr = transform.start();
    if (FAILED(hr)) return fail(error, "Could not configure the low-latency H.264 encoder", hr);
    if (fast_mode_set) {
        VARIANT value{};
        impl->fast_mode_applied = SUCCEEDED(codec->GetValue(&kQualityVsSpeed, &value)) &&
            value.vt == VT_UI4 && value.ulVal == 0;
        VariantClear(&value);
    }
    if (workers_set) {
        VARIANT value{};
        if (codec->GetValue(&kWorkerThreads, &value) == S_OK && value.vt == VT_UI4 &&
            value.ulVal == worker_count_requested) {
            impl->worker_count = static_cast<int>(value.ulVal);
        }
        VariantClear(&value);
    }
    impl->duration = 10'000'000 / fps;
    impl_ = std::move(impl);
    return true;
}

bool H264Encoder::encode(Bytes bgra, int64_t timestamp_us, bool keyframe,
                         std::vector<H264AccessUnit>& packets, std::string& error) {
    packets.clear();
    error.clear();
    if (!impl_) return fail(error, "H.264 encoder is closed", MF_E_NOT_INITIALIZED);
    auto& transform = impl_->transform;
    if (!transform.valid_timestamp(timestamp_us) ||
        bgra.size() != static_cast<size_t>(transform.width) * transform.height * 4) {
        return fail(error, "Invalid BGRA frame size or timestamp");
    }

    nv12_from_bgra(bgra, transform.width, transform.height, impl_->input);
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
    if (impl_->x264) {
        if (!impl_->x264->encode(impl_->input, timestamp_us, keyframe, packets, error)) {
            packets.clear();
            reset();
            return false;
        }
        if (packets.size() != 1) {
            packets.clear();
            reset();
            return fail(error, "x264 did not return one access unit per input");
        }
        const auto& packet = packets.front();
        std::vector<Nal> nals;
        const bool parsed = parse_annex_b(Bytes(packet.annex_b), nals);
        const auto contains = [&](int type) {
            return std::any_of(nals.begin(), nals.end(), [type](const Nal& nal) { return nal.type() == type; });
        };
        if (!parsed || packet.timestamp_us != timestamp_us || !(contains(1) || contains(5)) ||
            (packet.keyframe && !(contains(5) && contains(7) && contains(8))) ||
            (keyframe && !packet.keyframe)) {
            packets.clear();
            reset();
            return fail(error, "x264 access unit failed timestamp or H.264 validation", MF_E_INVALID_STREAM_DATA);
        }
        transform.last_input = timestamp_us;
        return true;
    }
#endif
    ComPtr<IMFSample> sample;
    HRESULT hr = input_sample(*transform.mft.Get(), impl_->input, transform.relative_ticks(timestamp_us),
                              impl_->duration, sample);
    if (FAILED(hr)) return fail(error, "Could not prepare H.264 input", hr);
    if (keyframe) {
        hr = configure(transform.codec.Get(), kForceKeyframe, 1);
        if (FAILED(hr)) return fail(error, "Could not request an H.264 keyframe", hr);
    }

    hr = transform.mft->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        hr = impl_->collect(packets);
        if (SUCCEEDED(hr)) hr = transform.mft->ProcessInput(0, sample.Get(), 0);
    }
    if (SUCCEEDED(hr)) {
        transform.last_input = timestamp_us;
        hr = impl_->collect(packets, true);
    }
    if (FAILED(hr)) {
        packets.clear();
        reset();
        return fail(error, "H.264 encoding failed", hr);
    }
    return true;
}

bool H264Encoder::fast_mode_applied_for_test() const { return impl_ && impl_->fast_mode_applied; }

bool H264Encoder::uses_x264() const {
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
    return impl_ && impl_->x264;
#else
    return false;
#endif
}

int H264Encoder::worker_count_for_test() const { return impl_ ? impl_->worker_count : 0; }

void H264Encoder::reset() { impl_.reset(); }

bool H264DecodedFrame::materialize_bgra() {
    if (nv12.empty()) return true;
    if (!dimensions_valid(width, height) || nv12.size() != static_cast<size_t>(width) * height * 3 / 2)
        return false;
    bgra.resize(static_cast<size_t>(width) * height * 4);
    bgra_from_nv12(nv12, width, Layout{width, height, 0, 0}, width, height, bgra.data());
    std::vector<uint8_t>().swap(nv12);
    return true;
}

std::vector<uint8_t> H264DecodedFrame::marker_bgra(int top, int rows) const {
    if (!dimensions_valid(width, height) || nv12.size() != static_cast<size_t>(width) * height * 3 / 2 ||
        top < 0 || rows <= 0 || (top & 1) || (rows & 1) || rows > height || top > height - rows)
        return {};
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * rows * 4);
    bgra_from_nv12(nv12, width, Layout{width, height, 0, top}, width, rows, pixels.data());
    return pixels;
}

struct H264Decoder::Impl {
    Transform transform;
    Layout sps_layout{};
    Layout output_layout{};
    std::vector<uint8_t> tight_nv12;
    size_t stride = 0;
    bool began = false;
    bool prefer_nv12 = false;
    bool standard_yuv = false;

    HRESULT choose_output(bool permit_placeholder) {
        for (DWORD i = 0; i < 32; ++i) {
            ComPtr<IMFMediaType> type;
            HRESULT hr = transform.mft->GetOutputAvailableType(0, i, type.GetAddressOf());
            if (FAILED(hr)) return hr;
            GUID subtype{};
            UINT32 width = 0, height = 0;
            if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != MFVideoFormat_NV12 ||
                FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height)) ||
                width > kMaxWidth || height > kMaxHeight ||
                !dimensions_valid(static_cast<int>(width), static_cast<int>(height))) continue;

            Layout layout{static_cast<int>(width), static_cast<int>(height), 0, 0};
            if (layout.width == sps_layout.width && layout.height == sps_layout.height) {
                layout.x = sps_layout.x;
                layout.y = sps_layout.y;
            } else if (!permit_placeholder && (layout.width != transform.width || layout.height != transform.height)) {
                continue;
            }

            UINT32 reported_pitch = 0;
            const UINT32 pitch = SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &reported_pitch))
                ? reported_pitch : width;
            if (pitch < width || pitch > kMaxWidth * 2 ||
                static_cast<size_t>(pitch) * height * 3 / 2 > kMaxAccessUnit) continue;
            hr = transform.mft->SetOutputType(0, type.Get(), 0);
            if (SUCCEEDED(hr)) {
                output_layout = layout;
                stride = pitch;
                UINT32 range = 0, matrix = 0;
                standard_yuv = prefer_nv12 && SUCCEEDED(type->GetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, &range)) &&
                    range == MFNominalRange_16_235 &&
                    SUCCEEDED(type->GetUINT32(MF_MT_YUV_MATRIX, &matrix)) &&
                    matrix == MFVideoTransferMatrix_BT601;
                return S_OK;
            }
        }
        return MF_E_INVALIDMEDIATYPE;
    }

    HRESULT convert_nv12(IMFSample& sample, H264DecodedFrame& frame) {
        const auto& layout = output_layout;
        const int width = transform.width, height = transform.height;
        if (layout.x < 0 || layout.y < 0 || layout.x % 2 != 0 || layout.y % 2 != 0 ||
            layout.x > layout.width - width || layout.y > layout.height - height) return MF_E_INVALID_STREAM_DATA;
        if ((layout.width != width || layout.height != height) &&
            (layout.width != sps_layout.width || layout.height != sps_layout.height)) return MF_E_INVALID_STREAM_DATA;

        ComPtr<IMFMediaBuffer> media;
        HRESULT hr = sample.ConvertToContiguousBuffer(media.GetAddressOf());
        if (FAILED(hr)) return hr;

        ComPtr<IMF2DBuffer> surface;
        BufferLock buffer;
        Bytes nv12;
        size_t pitch = stride;
        if (SUCCEEDED(media.As(&surface))) {
            DWORD length = 0;
            const size_t expected = static_cast<size_t>(layout.width) * layout.height * 3 / 2;
            hr = surface->GetContiguousLength(&length);
            if (FAILED(hr)) return hr;
            if (length != expected) return MF_E_INVALID_STREAM_DATA;
            tight_nv12.resize(length);
            hr = surface->ContiguousCopyTo(tight_nv12.data(), length);
            if (FAILED(hr)) return hr;
            nv12 = tight_nv12;
            pitch = static_cast<size_t>(layout.width);
        } else {
            hr = buffer.open(media);
            if (FAILED(hr)) return hr;
            nv12 = buffer.bytes();
        }

        const size_t chroma = pitch * layout.height;
        if (nv12.size() < chroma + chroma / 2) return MF_E_INVALID_STREAM_DATA;
        frame.width = width;
        frame.height = height;
        if (prefer_nv12 && standard_yuv && layout.x == 0 && layout.y == 0 &&
            layout.width == width && layout.height == height && pitch == static_cast<size_t>(width)) {
            if (surface) frame.nv12 = std::move(tight_nv12);
            else frame.nv12.assign(nv12.begin(), nv12.begin() + chroma + chroma / 2);
            return S_OK;
        }
        frame.bgra.resize(static_cast<size_t>(width) * height * 4);
        bgra_from_nv12(nv12, pitch, layout, width, height, frame.bgra.data());
        return S_OK;
    }

    HRESULT collect(std::vector<H264DecodedFrame>& frames) {
        for (int i = 0; i < 16; ++i) {
            ComPtr<IMFSample> sample;
            const auto reserve = static_cast<DWORD>(stride * output_layout.height * 3 / 2);
            HRESULT hr = output_sample(*transform.mft.Get(), reserve, sample);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return S_OK;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                hr = choose_output(false);
                if (FAILED(hr)) return hr;
                continue;
            }
            if (FAILED(hr)) return hr;
            if (!sample) continue;
            H264DecodedFrame frame;
            if (!transform.sample_time(*sample.Get(), frame.timestamp_us)) return MF_E_NO_SAMPLE_TIMESTAMP;
            hr = convert_nv12(*sample.Get(), frame);
            if (FAILED(hr)) return hr;
            frames.push_back(std::move(frame));
        }
        return E_UNEXPECTED;
    }
};

H264Decoder::H264Decoder() = default;
H264Decoder::~H264Decoder() = default;

bool H264Decoder::open(int width, int height, std::string& error, bool prefer_nv12) {
    reset();
    error.clear();
    if (!dimensions_valid(width, height)) return fail(error, "Invalid H.264 decoder dimensions");
    auto impl = std::make_unique<Impl>();
    impl->prefer_nv12 = prefer_nv12;
    auto& transform = impl->transform;
    HRESULT hr = transform.create(kMicrosoftDecoder, width, height);
    if (FAILED(hr)) return fail(error, "Microsoft H.264 decoder is unavailable", hr);
    const HRESULT low_latency = configure(transform.codec.Get(), kLowLatency, 1);
    ComPtr<IMFMediaType> input;
    hr = media_type(input, MFVideoFormat_H264, width, height, 0);
    if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive);
    if (SUCCEEDED(hr)) hr = transform.mft->SetInputType(0, input.Get(), 0);
    if (SUCCEEDED(hr) && FAILED(low_latency)) hr = configure(transform.codec.Get(), kLowLatency, 1);
    if (SUCCEEDED(hr)) hr = impl->choose_output(true);
    if (SUCCEEDED(hr)) hr = transform.start();
    if (FAILED(hr)) return fail(error, "Could not configure the low-latency H.264 decoder", hr);
    impl_ = std::move(impl);
    return true;
}

bool H264Decoder::decode(Bytes annex_b, int64_t timestamp_us, std::vector<H264DecodedFrame>& frames,
                         std::string& error) {
    frames.clear();
    error.clear();
    if (!impl_) return fail(error, "H.264 decoder is closed", MF_E_NOT_INITIALIZED);
    auto& transform = impl_->transform;
    std::vector<Nal> nals;
    if (!transform.valid_timestamp(timestamp_us) || !parse_annex_b(annex_b, nals)) {
        return fail(error, "Invalid Annex B access unit or timestamp");
    }

    bool idr = false, sps = false, pps = false, vcl = false;
    auto layout = impl_->sps_layout;
    for (const auto nal : nals) {
        idr |= nal.type() == 5;
        vcl |= nal.type() == 1 || nal.type() == 5;
        pps |= nal.type() == 8;
        if (nal.type() != 7) continue;
        Layout sequence;
        if (!sequence_layout(nal.bytes, transform.width, transform.height, sequence) ||
            (layout.width && sequence != layout)) return fail(error, "Unexpected H.264 sequence size or layout");
        sps = true;
        layout = sequence;
    }
    if (!vcl || (!impl_->began && !(idr && sps && pps))) {
        return fail(error, "H.264 stream requires an initial IDR with SPS and PPS");
    }
    impl_->sps_layout = layout;

    ComPtr<IMFSample> sample;
    HRESULT hr = input_sample(*transform.mft.Get(), annex_b, transform.relative_ticks(timestamp_us), 0, sample);
    if (FAILED(hr)) return fail(error, "Could not prepare H.264 decoder input", hr);
    if (idr) sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
    hr = transform.mft->ProcessInput(0, sample.Get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
        hr = impl_->collect(frames);
        if (SUCCEEDED(hr)) hr = transform.mft->ProcessInput(0, sample.Get(), 0);
    }
    if (SUCCEEDED(hr)) {
        transform.last_input = timestamp_us;
        impl_->began = true;
        hr = impl_->collect(frames);
    }
    if (FAILED(hr)) {
        frames.clear();
        reset();
        return fail(error, "H.264 decoding failed", hr);
    }
    return true;
}

void H264Decoder::reset() { impl_.reset(); }

}  // namespace wpin::client

#endif
