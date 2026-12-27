#pragma once
#include <optional>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>

namespace wpin::client {

struct WindowInfo {
    uint64_t hwnd = 0;
    uint32_t pid = 0;
    std::string app_name;
    std::string title;
    std::string exe_path;
    int x = 0, y = 0, w = 0, h = 0;
    bool elevated = false; // True if target runs at higher integrity (UIPI blocks SendInput).
};

struct MaskRect {
    int x = 0, y = 0, w = 0, h = 0; // Window-local physical pixels.
};

struct DisplayWindowIdentity {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    RECT bounds{};
};

struct MaskScanTrace {
    bool used_uia = false;
    double guard_ms = 0.0;
    double guard_children_ms = 0.0;
    double guard_password_messages_ms = 0.0;
    unsigned guard_password_messages = 0;
    const char* guard_outcome = nullptr;
    double native_enum_ms = 0.0;
    double uia_root_ms = 0.0;
    double uia_descendants_ms = 0.0;
    bool full_uia_requested_for_test = false;
    bool used_live_fallback = false;
    double uia_build_cache_ms = 0.0;
    double uia_cached_read_ms = 0.0;
    double uia_live_find_ms = 0.0;
    double uia_live_read_ms = 0.0;
};

struct PrintWindowTrace {
    double dc_ms = 0.0;
    double paint_ms = 0.0;
    double flush_ms = 0.0;
    unsigned attempts = 0;
    unsigned flags = 0;
};

struct CaptureScheduleTrace {
    double forced_requested_s = 0.0;
    double prior_capture_started_s = 0.0;
    double prior_capture_finished_s = 0.0;
    bool prior_capture_periodic = false;
    const char* trigger = nullptr;
};

struct CaptureTiming {
    double send_privacy_ms = 0;
    size_t jpeg_payload_bytes = 0;
    bool dib_shared = false;
    int dib_allocation = 0;
    int lab_density = 0;  // 0 off, 1 initial, 2 recycled, 3 copy fallback.
    double privacy_ms = 0.0;
    double capture_ms = 0.0;
    double jpeg_ms = 0.0;
    bool jpeg_reused = false;
    bool prefer_software_codecs = false;
    bool rtc_x264_applied = false;
    bool jpeg_turbo_applied = false;
    bool jpeg_nv12_applied = false;

    // Local, opt-in steady-clock timestamps for frames verified by the latency harness.
    double source_started_s = 0.0;
    double source_ready_s = 0.0;
    double pre_privacy_ms = 0.0;
    double post_privacy_ms = 0.0;
    double pixels_started_s = 0.0;
    double pixels_finished_s = 0.0;
    double actual_source_s = 0.0;
    PrintWindowTrace print_window;
    CaptureScheduleTrace schedule;
    MaskScanTrace pre_mask_scan;
    MaskScanTrace post_mask_scan;
    double rtc_started_s = 0.0;
    double rtc_canvas_ready_s = 0.0;
    double rtc_encode_ready_s = 0.0;
    double rtp_send_started_s = 0.0;
    double rtp_received_s = 0.0;
    double decoded_ready_s = 0.0;
    double jpeg_started_s = 0.0;
    double jpeg_ready_s = 0.0;
    size_t rtc_packet_bytes = 0;
    bool rtc_keyframe = false;
    bool rtc_fast_mode_applied = false;
    int rtc_encoder_workers = 0;
    double rtp_callback_s = 0.0;
    int rtc_encoder_output_probe = 0;
};

struct CapturedFrame {
    // Non-null only for an explicitly leased, unscaled single-window DIB.
    // Immutable width * height * 4 bytes. The last reader returns it to the pool.
    std::shared_ptr<const uint8_t> dib_bgra;
    uint32_t seq = 0;
    int width = 0;
    int height = 0;
    int win_x = 0, win_y = 0, win_w = 0, win_h = 0;
    double dpi_scale = 1.0;
    double captured_s = 0.0;
    bool changed = true;
    bool live_sparse = false;
    int changed_rect[4] = {0, 0, 0, 0};
    // Retain original, unscaled coordinates for an exact post-encode recheck.
    std::optional<std::vector<MaskRect>> source_masks;
    std::vector<MaskRect> password_masks; // Scaled frame coordinates, before any codec.
    std::vector<DisplayWindowIdentity> visible_windows; // Local input gate for display capture.
    bool password_masked = false;
    bool privacy_held = false;
    std::string hold_reason;
    std::string capture_backend; // "WGC" | "PrintWindow" | "BitBlt-HWND"
    std::vector<uint8_t> bgra;   // Top-down BGRA32 (when requested or previewed)
    std::vector<uint8_t> jpeg;   // WIC-encoded JPEG
    CaptureTiming timing;       // Local measurements only.
};

/// Enumerates visible, non-cloaked top-level user windows (excluding our own PID).
std::vector<WindowInfo> enumerate_windows();

/// Queries exact bounds, visibility, DPI scale, and integrity level of a single HWND.
bool inspect_window(HWND hwnd, WindowInfo& out);

/// Display-scope variant allowing desktop/taskbar/tool windows (Progman, WorkerW,
/// Shell_TrayWnd) while still rejecting invisible, minimized, cloaked, self-owned,
/// or invalid windows and reporting UIPI elevation accurately.
bool inspect_display_input_window(HWND hwnd, WindowInfo& out);

/// Computes a conservative bounding rect of pixel changes between two equal-size BGRA frames.
// When requested, also compare all BGRA bytes for exact JPEG cache reuse.
bool compute_changed_rect(const uint8_t* prev_bgra, const uint8_t* next_bgra, int w, int h, int out_rect[4],
                          bool* identical = nullptr);

/// Single-window capturer honoring WGC on Win10 1903+/11 and PrintWindow(PW_RENDERFULLCONTENT)
/// on Win8.1 / Server 2012 R2. Never captures unrelated windows or the whole desktop.
class SingleWindowCapturer {
public:
    SingleWindowCapturer();
    ~SingleWindowCapturer();
    SingleWindowCapturer(const SingleWindowCapturer&) = delete;
    SingleWindowCapturer& operator=(const SingleWindowCapturer&) = delete;

    void set_target(HWND hwnd, bool low_latency_window = false);
    void release_capture_resources();
    void set_max_edge(int px);
    void set_live_density(bool enabled);          // 0 = native, 1280 = 720p, 1920 = 1080p, 3840 = 4K
    void set_jpeg_quality(float q);     // 0.3 .. 0.95
    void set_mask_provider(std::function<bool(HWND, std::vector<MaskRect>&, std::string&)> fn);

    // Opt in only when the caller accepts either dib_bgra or the owned bgra vector.
    enum class DibMode { Copy, DirectLarge, AnySizeForTest };
    /// Captures one frame of the bound HWND. Applies privacy black masks; fails closed if mask check fails.
    bool capture_frame(CapturedFrame& out, bool encode_jpeg = true, bool keep_bgra = false,
                       bool measure_for_test = false, DibMode dib_mode = DibMode::Copy);
    /// Writes a 32-bit frame sequence watermark strip into top row (matching macOS 32-bit WebRTC band).
    static void stamp_seq_watermark(std::vector<uint8_t>& bgra, int w, int h, uint32_t seq);
    static bool read_seq_watermark(const uint8_t* bgra, int w, int h, uint32_t& seq_out);

    static bool is_wgc_available();
    const char* active_backend() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Fast WIC-based BGR/BGRA -> JPEG encoder with configurable quality.
std::vector<uint8_t> encode_bgra_jpeg(const uint8_t* bgra, int w, int h, float quality = 0.72f);

std::vector<uint8_t> encode_realtime_jpeg(const uint8_t* bgra, int w, int h, float quality,
                                        CaptureTiming& timing);

/// Crops a JPEG ROI in memory using WIC (mirrors macOS crop_jpeg_roi in ecu_hub.cpp).
bool crop_jpeg_roi_wic(const std::vector<uint8_t>& jpeg, const int rect[4], int full_w, int full_h,
                       std::vector<uint8_t>& out_jpeg, int out_rect[4], float quality = 0.70f);

}  // namespace wpin::client

#endif
