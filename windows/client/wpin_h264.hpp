#pragma once

#ifdef _WIN32

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace wpin::client {

enum class EncoderOutputProbe { none, skipped, verified_empty, unexpected_output };

struct H264AccessUnit {
    std::vector<uint8_t> annex_b;
    int64_t timestamp_us = 0;
    bool keyframe = false;
    EncoderOutputProbe output_probe_for_test = EncoderOutputProbe::none;
};

struct H264DecodedFrame {
    std::vector<uint8_t> bgra;
    int width = 0;
    int height = 0;
    int64_t timestamp_us = 0;
    // Tight, top-down BT.601 limited-range NV12, only for explicitly opted-in callers.
    std::vector<uint8_t> nv12;
    bool materialize_bgra();
    std::vector<uint8_t> marker_bgra(int top, int rows) const;
};

// Use each codec on one worker thread. Reopen after a session or size change.
// The caller supplies tightly packed top-down BGRA after masking. A successful
// encode or decode may produce no output if the transform is still buffering.
class H264Encoder {
public:
    H264Encoder();
    ~H264Encoder();
    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    bool open(int width, int height, int fps, int bitrate, std::string& error, bool allow_bench_fast_mode = false,
              bool prefer_software = false);
    bool encode(std::span<const uint8_t> bgra, int64_t timestamp_us, bool keyframe,
                std::vector<H264AccessUnit>& packets, std::string& error);
    bool fast_mode_applied_for_test() const;
    bool uses_x264() const;
    // Returns the confirmed benchmark worker count, or 0 without a confirmed override.
    int worker_count_for_test() const;
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Pass complete Annex B access units in presentation order from this encoder.
// The first input must be an IDR with SPS and PPS. Output defaults to tight top-down BGRA.
class H264Decoder {
public:
    H264Decoder();
    ~H264Decoder();
    H264Decoder(const H264Decoder&) = delete;
    H264Decoder& operator=(const H264Decoder&) = delete;

    bool open(int width, int height, std::string& error, bool prefer_nv12 = false);
    bool decode(std::span<const uint8_t> annex_b, int64_t timestamp_us,
                std::vector<H264DecodedFrame>& frames, std::string& error);
    void reset();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wpin::client

#endif
