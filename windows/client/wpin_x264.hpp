#pragma once

#include "wpin_h264.hpp"

#include <windows.h>
#include <x264.h>

#include <cassert>
#include <utility>

namespace wpin::client {

class X264Encoder {
public:
    X264Encoder() = default;
    X264Encoder(const X264Encoder&) = delete;
    X264Encoder& operator=(const X264Encoder&) = delete;
    ~X264Encoder() {
        if (encoder_) x264_encoder_close(encoder_);
    }

    bool open(int width, int height, int fps, int bitrate, std::string& error) {
        x264_param_t settings{};
        if (encoder_ || x264_param_default_preset(&settings, "ultrafast", "zerolatency") < 0) {
            error = "Could not initialize x264 settings";
            return false;
        }
        settings.i_width = width;
        settings.i_height = height;
        settings.i_csp = X264_CSP_NV12;
        settings.i_fps_num = fps;
        settings.i_fps_den = 1;
        // x264 adds a frame of lookahead for VFR. Keep its zero-latency CFR
        // frame index separate from Wingpin's original RTP timestamp.
        settings.b_vfr_input = 0;
        settings.i_threads = 1;
        settings.i_bframe = 0;
        settings.i_keyint_min = fps;
        settings.i_keyint_max = fps;
        settings.i_scenecut_threshold = 0;
        settings.b_annexb = 1;
        settings.b_repeat_headers = 1;
        wchar_t rc_env[8]{};
        const DWORD rc_len = GetEnvironmentVariableW(L"WPIN_X264_RC", rc_env, static_cast<DWORD>(std::size(rc_env)));
        const bool use_abr = rc_len > 0 && rc_len < std::size(rc_env) && _wcsicmp(rc_env, L"abr") == 0;
        if (use_abr) {
            settings.rc.i_rc_method = X264_RC_ABR;
            settings.rc.i_bitrate = (bitrate + 500) / 1000;
        } else {
            // Verified on Win10 19045 MF decode: CQP 22 matches/exceeds ABR text PSNR
            // (27.45 vs 27.43 dB), keeps mask_inner_max=1 identical to ABR, cuts 10-frame
            // bytes by 17% (P-frames 15.6x smaller), and speeds encode by 1.58x.
            settings.rc.i_rc_method = X264_RC_CQP;
            settings.rc.i_qp_constant = 22;
        }
        settings.vui.b_fullrange = 0;
        settings.vui.i_colmatrix = 6; // SMPTE 170M / BT.601, like the shared NV12 conversion.
        settings.i_log_level = X264_LOG_ERROR;
        if (x264_param_apply_profile(&settings, "baseline") < 0) {
            error = "Could not select x264 baseline profile";
            return false;
        }
        if (settings.i_bframe != 0) {
            error = "x264 settings unexpectedly enable B-frames";
            return false;
        }
        assert(settings.i_bframe == 0);
        encoder_ = x264_encoder_open(&settings);
        if (!encoder_ || x264_encoder_maximum_delayed_frames(encoder_) != 0) {
            if (encoder_) {
                x264_encoder_close(encoder_);
                encoder_ = nullptr;
            }
            error = "Could not open a zero-buffering x264 encoder";
            return false;
        }
        x264_param_t active{};
        x264_encoder_parameters(encoder_, &active);
        if (active.i_bframe != 0 || (!use_abr && (active.rc.i_rc_method != X264_RC_CQP || active.rc.i_qp_constant != 22))) {
            x264_encoder_close(encoder_);
            encoder_ = nullptr;
            error = "x264 did not apply expected zero-latency rate control";
            return false;
        }
        width_ = width;
        height_ = height;
        return true;
    }

    bool encode(std::span<uint8_t> nv12, int64_t timestamp_us, bool keyframe,
                std::vector<H264AccessUnit>& packets, std::string& error) {
        const size_t luma_bytes = static_cast<size_t>(width_) * height_;
        if (!encoder_ || nv12.size() != luma_bytes + luma_bytes / 2) {
            error = "Invalid NV12 input for x264";
            return false;
        }
        x264_picture_t input{}, output{};
        x264_picture_init(&input);
        x264_picture_init(&output);
        input.i_type = keyframe ? X264_TYPE_IDR : X264_TYPE_AUTO;
        input.i_pts = frame_index_;
        input.img.i_csp = X264_CSP_NV12;
        input.img.i_plane = 2;
        input.img.plane[0] = nv12.data();
        input.img.plane[1] = nv12.data() + luma_bytes;
        input.img.i_stride[0] = input.img.i_stride[1] = width_;

        x264_nal_t* nals = nullptr;
        int count = 0;
        const auto bytes = x264_encoder_encode(encoder_, &nals, &count, &input, &output);
        if (bytes <= 0 || bytes > 16 * 1024 * 1024 || !nals || count <= 0 || output.i_pts != input.i_pts) {
            error = "x264 returned an invalid or delayed access unit";
            return false;
        }
        H264AccessUnit packet;
        packet.timestamp_us = timestamp_us;
        packet.keyframe = output.i_type == X264_TYPE_IDR;
        packet.annex_b.reserve(static_cast<size_t>(bytes));
        for (int index = 0; index < count; ++index) {
            const auto& nal = nals[index];
            if (!nal.p_payload || nal.i_payload <= 0 ||
                static_cast<size_t>(nal.i_payload) > static_cast<size_t>(bytes) - packet.annex_b.size()) {
                error = "x264 returned an invalid NAL unit";
                return false;
            }
            packet.annex_b.insert(packet.annex_b.end(), nal.p_payload, nal.p_payload + nal.i_payload);
        }
        if (packet.annex_b.size() != static_cast<size_t>(bytes)) {
            error = "x264 access unit length mismatch";
            return false;
        }
        packets.push_back(std::move(packet));
        ++frame_index_;
        return true;
    }

private:
    x264_t* encoder_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    int64_t frame_index_ = 0;
};

}  // namespace wpin::client
