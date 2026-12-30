#include "wpin_display_capture.hpp"
#include "wpin_capture_image.hpp"
#include "wpin_password_guard.hpp"
#include "wpin_uia.hpp"

#ifdef _WIN32
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <shellscalingapi.h>
#include <wrl/client.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <functional>
#include <mutex>
#include <tuple>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace wpin::client {
namespace {

constexpr size_t window_limit = 256;
constexpr size_t mask_limit = 2048;
constexpr int max_side = 16384;
constexpr uint64_t max_pixels = 35'389'440; // Allows 8K with bounded DIB and encoder allocations.

bool matches_object_name(HANDLE object, const wchar_t* expected) {
    wchar_t name[64]{};
    DWORD written = 0;
    return object && GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name), &written) &&
           written && written <= sizeof(name) && _wcsicmp(name, expected) == 0;
}

struct Desktop {
    DWORD session = 0;
    LONGLONG connected_at = 0;
    bool operator==(const Desktop&) const = default;
};

const char* desktop_failure(Desktop& desktop) {
    if (!matches_object_name(GetProcessWindowStation(), L"WinSta0")) return "display_window_station_unavailable";
    if (!matches_object_name(GetThreadDesktop(GetCurrentThreadId()), L"Default"))
        return "display_thread_desktop_unavailable";
    const auto input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return "display_input_desktop_unavailable";
    const bool default_input = matches_object_name(input, L"Default");
    CloseDesktop(input);
    if (!default_input) return "display_input_desktop_changed";
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &desktop.session) || !desktop.session)
        return "display_session_unavailable";
    LPWSTR data = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, desktop.session, WTSSessionInfoEx, &data, &bytes))
        return "display_session_query_failed";
    const auto* info = reinterpret_cast<const WTSINFOEXW*>(data);
    const bool valid = info && bytes >= sizeof(*info) && info->Level == 1 &&
                       info->Data.WTSInfoExLevel1.SessionId == desktop.session;
    const bool active = valid && info->Data.WTSInfoExLevel1.SessionState == WTSActive &&
                        info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
    if (active) desktop.connected_at = info->Data.WTSInfoExLevel1.ConnectTime.QuadPart;
    WTSFreeMemory(data);
    if (!valid) return "display_session_info_unavailable";
    return active ? nullptr : "display_session_inactive_or_locked";
}

bool physical_coordinates() {
    using GetContext = DPI_AWARENESS_CONTEXT(WINAPI*)();
    using GetAwareness = DPI_AWARENESS(WINAPI*)(DPI_AWARENESS_CONTEXT);
    static const auto user = GetModuleHandleW(L"user32.dll");
    const auto load = [](auto& fn, const char* name) {
        const auto proc = GetProcAddress(user, name);
        static_assert(sizeof(fn) == sizeof(proc));
        std::memcpy(&fn, &proc, sizeof(fn));
    };
    static const auto get_context = [&] { GetContext fn{}; load(fn, "GetThreadDpiAwarenessContext"); return fn; }();
    static const auto get_awareness = [&] { GetAwareness fn{}; load(fn, "GetAwarenessFromDpiAwarenessContext"); return fn; }();
    if (get_context && get_awareness) return get_awareness(get_context()) == DPI_AWARENESS_PER_MONITOR_AWARE;
    PROCESS_DPI_AWARENESS awareness{};
    return SUCCEEDED(GetProcessDpiAwareness(nullptr, &awareness)) && awareness == PROCESS_PER_MONITOR_DPI_AWARE;
}

struct Monitor {
    RECT bounds{};
    std::wstring device;
    std::wstring interface_id;
    UINT dpi_x = 0, dpi_y = 0;
    DWORD orientation = 0;

    bool operator==(const Monitor& other) const {
        return EqualRect(&bounds, &other.bounds) && device == other.device && interface_id == other.interface_id &&
               dpi_x == other.dpi_x && dpi_y == other.dpi_y && orientation == other.orientation;
    }
};

struct MonitorOverlap {
    HMONITOR target;
    RECT bounds;
    unsigned matches = 0;
    bool overlap = false;
};

BOOL CALLBACK check_monitor(HMONITOR monitor, HDC, LPRECT bounds, LPARAM lp) {
    auto& check = *reinterpret_cast<MonitorOverlap*>(lp);
    if (monitor == check.target) {
        if (EqualRect(bounds, &check.bounds)) ++check.matches;
        return TRUE;
    }
    RECT intersection{};
    check.overlap |= IntersectRect(&intersection, bounds, &check.bounds) != FALSE;
    return TRUE;
}

bool monitor_info(HMONITOR handle, Monitor& result) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!handle || !physical_coordinates() || !GetMonitorInfoW(handle, &info)) return false;
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    const auto width = info.rcMonitor.right - info.rcMonitor.left;
    const auto height = info.rcMonitor.bottom - info.rcMonitor.top;
    if (width < 16 || height < 16 || width > max_side || height > max_side ||
        static_cast<uint64_t>(width) * height > max_pixels ||
        !EnumDisplaySettingsExW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode, 0) ||
        mode.dmPosition.x != info.rcMonitor.left || mode.dmPosition.y != info.rcMonitor.top ||
        mode.dmPelsWidth != static_cast<DWORD>(width) || mode.dmPelsHeight != static_cast<DWORD>(height))
        return false;
    MonitorOverlap overlap{handle, info.rcMonitor};
    if (!EnumDisplayMonitors(nullptr, nullptr, check_monitor, reinterpret_cast<LPARAM>(&overlap)) ||
        overlap.matches != 1 || overlap.overlap) return false;
    result.bounds = info.rcMonitor;
    result.device = info.szDevice;
    result.orientation = mode.dmDisplayOrientation;
    if (FAILED(GetDpiForMonitor(handle, MDT_EFFECTIVE_DPI, &result.dpi_x, &result.dpi_y)) ||
        !result.dpi_x || !result.dpi_y) return false;
    for (DWORD index = 0; index < 32; ++index) {
        DISPLAY_DEVICEW display{};
        display.cb = sizeof(display);
        if (!EnumDisplayDevicesW(info.szDevice, index, &display, EDD_GET_DEVICE_INTERFACE_NAME)) break;
        if (!(display.StateFlags & DISPLAY_DEVICE_ACTIVE) || !display.DeviceID[0]) continue;
        if (!result.interface_id.empty() && result.interface_id != display.DeviceID) return false;
        result.interface_id = display.DeviceID;
    }
    // Some remote single-display sessions don't expose a monitor device interface.
    return !result.interface_id.empty() || GetSystemMetrics(SM_CMONITORS) == 1;
}

struct Window {
    DisplayWindowIdentity identity;
    DWORD thread;
    bool owned;
    RECT extent;
    LONG_PTR exstyle;
    bool opaque_occluder;
    RECT opaque_rect;
};

bool compute_opaque_occluder_rect(HWND hwnd, const RECT& display, LONG_PTR exstyle, RECT& out_rect) {
    out_rect = {};
    if ((exstyle & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) != 0) return false;
    RECT rgn_box{};
    if (GetWindowRgnBox(hwnd, &rgn_box) != ERROR) return false;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
    if (_wcsicmp(cls, L"ApplicationFrameWindow") == 0 ||
        _wcsicmp(cls, L"Windows.UI.Core.CoreWindow") == 0 ||
        _wcsicmp(cls, L"Progman") == 0 ||
        _wcsicmp(cls, L"WorkerW") == 0) {
        return false;
    }
    const bool is_taskbar = _wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
                            _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0;
    RECT ext_bounds{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_bounds, sizeof(ext_bounds)))) {
        return false;
    }
    RECT candidate{};
    if (is_taskbar) {
        if (!GetWindowRect(hwnd, &candidate)) return false;
    } else {
        const int inset = IsZoomed(hwnd) ? 0 : 2;
        candidate = {ext_bounds.left + inset, ext_bounds.top + inset,
                     ext_bounds.right - inset, ext_bounds.bottom - inset};
    }
    RECT clipped{};
    if (!IntersectRect(&clipped, &candidate, &display)) return false;
    if (clipped.right - clipped.left < 16 || clipped.bottom - clipped.top < 16) return false;
    out_rect = clipped;
    return true;
}

bool rect_covered_by_union(const RECT& target, const std::vector<RECT>& occluders) {
    if (target.right <= target.left || target.bottom <= target.top) return true;
    std::vector<RECT> remaining{target};
    std::vector<RECT> next;
    for (const auto& cov : occluders) {
        next.clear();
        for (const auto& r : remaining) {
            RECT inter{};
            if (!IntersectRect(&inter, &r, &cov)) {
                next.push_back(r);
                continue;
            }
            if (inter.top > r.top) next.push_back({r.left, r.top, r.right, inter.top});
            if (inter.bottom < r.bottom) next.push_back({r.left, inter.bottom, r.right, r.bottom});
            if (inter.left > r.left) next.push_back({r.left, inter.top, inter.left, inter.bottom});
            if (inter.right < r.right) next.push_back({inter.right, inter.top, r.right, inter.bottom});
        }
        remaining.swap(next);
        if (remaining.empty()) return true;
        if (remaining.size() > 64) return false;
    }
    return remaining.empty();
}

bool occlusion_cull_enabled() {
    wchar_t value[2]{};
    return !(GetEnvironmentVariableW(L"WPIN_DISABLE_OCCLUSION_CULL", value, 2) == 1 && value[0] == L'1');
}

enum class WindowChange { none, members, identity, geometry };

WindowChange window_change(const std::vector<Window>& first, const std::vector<Window>& second) {
    if (first.size() != second.size()) return WindowChange::members;
    if (first.size() > window_limit) return WindowChange::members;
    std::array<const Window*, window_limit> ordered_first, ordered_second;
    const auto by_handle = [](const Window* a, const Window* b) {
        return std::less<HWND>{}(a->identity.hwnd, b->identity.hwnd);
    };
    for (size_t i = 0; i < first.size(); ++i) {
        ordered_first[i] = &first[i];
        ordered_second[i] = &second[i];
    }
    std::sort(ordered_first.begin(), ordered_first.begin() + first.size(), by_handle);
    std::sort(ordered_second.begin(), ordered_second.begin() + second.size(), by_handle);
    WindowChange change = WindowChange::none;
    for (size_t i = 0; i < first.size(); ++i) {
        const auto& a = *ordered_first[i];
        const auto& b = *ordered_second[i];
        if (a.identity.hwnd != b.identity.hwnd || (i && a.identity.hwnd == ordered_first[i - 1]->identity.hwnd))
            return WindowChange::members;
        if (a.identity.pid != b.identity.pid || a.thread != b.thread || a.owned != b.owned ||
            a.exstyle != b.exstyle || a.opaque_occluder != b.opaque_occluder) {
            change = WindowChange::identity;
        } else if (change == WindowChange::none &&
                   (!EqualRect(&a.identity.bounds, &b.identity.bounds) || !EqualRect(&a.extent, &b.extent) ||
                    !EqualRect(&a.opaque_rect, &b.opaque_rect))) {
            change = WindowChange::geometry;
        }
    }
    return change;
}

enum class WindowCheck { before_pixels, after_pixels, after_masks };

const char* window_change_reason(WindowChange change, WindowCheck check) {
    switch (change) {
    case WindowChange::members:
        if (check == WindowCheck::before_pixels) return "display_pre_capture_window_members_changed";
        if (check == WindowCheck::after_pixels) return "display_post_capture_window_members_changed";
        return "display_post_mask_window_members_changed";
    case WindowChange::identity:
        if (check == WindowCheck::before_pixels) return "display_pre_capture_window_identity_changed";
        if (check == WindowCheck::after_pixels) return "display_post_capture_window_identity_changed";
        return "display_post_mask_window_identity_changed";
    case WindowChange::geometry:
        if (check == WindowCheck::before_pixels) return "display_pre_capture_window_geometry_changed";
        if (check == WindowCheck::after_pixels) return "display_post_capture_window_geometry_changed";
        return "display_post_mask_window_geometry_changed";
    case WindowChange::none:
        return nullptr;
    }
    return "display_window_validation_failed";
}

using WindowOrder = std::vector<const Window*>;

bool same_window_order(const WindowOrder& first, const WindowOrder& second) {
    const auto handle = [](const Window* window) { return window->identity.hwnd; };
    return std::ranges::equal(first, second, {}, handle, handle);
}

// EnumWindows supplies the privacy set. Read the input order separately and bound the walk in case
// windows move or disappear while following the Z-order links.
bool collect_z_order(const std::vector<Window>& windows, WindowOrder& order) {
    order.clear();
    if (windows.empty()) return true;
    if (windows.size() > window_limit) return false;
    order.reserve(windows.size());
    std::array<bool, window_limit> seen{};
    const auto handle = [](const Window& window) { return window.identity.hwnd; };
    constexpr size_t walk_limit = 4 * window_limit;
    size_t walked = 0;
    for (HWND hwnd = GetTopWindow(nullptr); hwnd && walked < walk_limit;
         hwnd = GetWindow(hwnd, GW_HWNDNEXT), ++walked) {
        const auto window = std::ranges::find(windows, hwnd, handle);
        if (window == windows.end()) continue;
        auto& visited = seen[window - windows.begin()];
        if (visited) break;
        visited = true;
        order.push_back(&*window);
        if (order.size() == windows.size()) return true;
    }
    order.clear();
    return false;
}

struct WindowScan {
    const RECT& display;
    std::vector<Window>& windows;
    DWORD own_pid;
    const std::vector<HWND>& decorative_overlays;
};

RECT bounded_mask(const RECT& display, const RECT& base, MaskRect relative, int padding) {
    const auto left = int64_t(base.left) + relative.x, top = int64_t(base.top) + relative.y;
    const auto x = [&](int64_t value) { return static_cast<LONG>(std::clamp<int64_t>(value, display.left, display.right)); };
    const auto y = [&](int64_t value) { return static_cast<LONG>(std::clamp<int64_t>(value, display.top, display.bottom)); };
    return {x(left - padding), y(top - padding), x(left + relative.w + padding), y(top + relative.h + padding)};
}

BOOL CALLBACK collect_window(HWND hwnd, LPARAM lp) {
    auto& scan = *reinterpret_cast<WindowScan*>(lp);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
    DWORD pid = 0;
    const DWORD thread = GetWindowThreadProcessId(hwnd, &pid);
    RECT bounds{};
    if (!thread || !pid || !GetWindowRect(hwnd, &bounds)) return IsWindow(hwnd) ? FALSE : TRUE;
    if (bounds.left >= bounds.right || bounds.top >= bounds.bottom) return TRUE;
    const bool owned = pid == scan.own_pid;
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (owned && !scan.decorative_overlays.empty() &&
        std::find(scan.decorative_overlays.begin(), scan.decorative_overlays.end(), hwnd) != scan.decorative_overlays.end()) {
        constexpr LONG_PTR kRequired = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        if ((ex & kRequired) == kRequired) return TRUE;
    }
    constexpr int own_padding = 16;
    RECT extent = owned ? bounded_mask(scan.display, bounds,
        {0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top}, own_padding) : bounds;
    RECT intersection{};
    if (!IntersectRect(&intersection, &extent, &scan.display)) return TRUE;
    DWORD cloaked = 0;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) return IsWindow(hwnd) ? FALSE : TRUE;
    if (cloaked) return TRUE;
    if (scan.windows.size() >= window_limit) return FALSE;
    RECT opaque_rect{};
    const bool opaque_occluder = !owned && compute_opaque_occluder_rect(hwnd, scan.display, ex, opaque_rect);
    scan.windows.push_back({{hwnd, pid, bounds}, thread, owned, extent, ex, opaque_occluder, opaque_rect});
    return TRUE;
}

bool collect(const RECT& display, std::vector<Window>& windows, const std::vector<HWND>& decorative_overlays) {
    windows.clear();
    windows.reserve(window_limit);
    WindowScan scan{display, windows, GetCurrentProcessId(), decorative_overlays};
    return EnumWindows(collect_window, reinterpret_cast<LPARAM>(&scan)) != FALSE;
}

bool is_transient_mask_error(const std::string& detail) {
    return detail == "invalid_hwnd" || detail == "window_rect_failed" || detail == "window_geometry_changed";
}

void log_mask_failure_once(const char* stage, HWND hwnd, const std::string& detail) {
    static std::atomic<int> logs{0};
    if (logs.fetch_add(1, std::memory_order_relaxed) >= 16) return;
    wchar_t wcls[64]{};
    char cls[64] = "unknown";
    const int alive = (hwnd && IsWindow(hwnd)) ? 1 : 0;
    if (alive && GetClassNameW(hwnd, wcls, static_cast<int>(std::size(wcls))) > 0) {
        WideCharToMultiByte(CP_UTF8, 0, wcls, -1, cls, static_cast<int>(std::size(cls)), nullptr, nullptr);
    }
    std::fprintf(stderr, "wpin display mask failure stage=%s alive=%d class=%s err=%s\n",
                 stage ? stage : "unknown", alive, cls, detail.empty() ? "unknown" : detail.c_str());
    std::fflush(stderr);
}

bool gather_masks(const RECT& display, const std::vector<Window>& windows, const WindowOrder* z_order,
                  std::vector<RECT>& out, std::atomic<uint32_t>* window_index_for_test,
                  std::string& out_detail, HWND* out_failed_hwnd) {
    out.clear();
    out_detail.clear();
    if (out_failed_hwnd) *out_failed_hwnd = nullptr;
    std::vector<MaskRect> local;
    std::string detail;
    uint32_t window_index = 0;
    const bool use_cull = z_order && z_order->size() == windows.size() && occlusion_cull_enabled();
    std::vector<RECT> occluders;
    if (use_cull) occluders.reserve(8);
    const size_t count = use_cull ? z_order->size() : windows.size();
    for (size_t i = 0; i < count; ++i) {
        const auto& window = use_cull ? *(*z_order)[i] : windows[i];
        if (window_index_for_test) window_index_for_test->store(++window_index, std::memory_order_relaxed);
        if (window.owned) {
            out.push_back(window.extent);
        } else {
            bool fully_occluded = false;
            if (use_cull && !occluders.empty()) {
                RECT visible{};
                if (IntersectRect(&visible, &window.identity.bounds, &display)) {
                    fully_occluded = rect_covered_by_union(visible, occluders);
                }
            }
            if (!fully_occluded) {
                if (!find_password_masks(window.identity.hwnd, local, detail)) {
                    out_detail = detail;
                    if (out_failed_hwnd) *out_failed_hwnd = window.identity.hwnd;
                    return false;
                }
                for (auto mask : local) {
                    if (mask.w <= 0 || mask.h <= 0) {
                        out_detail = "invalid_mask_rect";
                        if (out_failed_hwnd) *out_failed_hwnd = window.identity.hwnd;
                        return false;
                    }
                    const auto clipped = bounded_mask(display, window.identity.bounds, mask, 4);
                    if (!IsRectEmpty(&clipped)) out.push_back(clipped);
                }
            }
            if (use_cull && window.opaque_occluder) {
                occluders.push_back(window.opaque_rect);
            }
        }
        if (out.size() > mask_limit) {
            out_detail = "mask_limit_exceeded";
            return false;
        }
    }
    const auto key = [](const RECT& r) { return std::tie(r.left, r.top, r.right, r.bottom); };
    std::sort(out.begin(), out.end(), [&](const RECT& a, const RECT& b) { return key(a) < key(b); });
    return true;
}

struct Bitmap {
    HBITMAP handle = nullptr;
    uint8_t* pixels = nullptr;
    size_t bytes = 0;

    void clear() {
        if (pixels) SecureZeroMemory(pixels, bytes);
        if (handle) DeleteObject(handle);
        handle = nullptr;
        pixels = nullptr;
        bytes = 0;
    }
    ~Bitmap() { clear(); }

    bool copy(const RECT& display, double& captured_s) {
        const int width = display.right - display.left, height = display.bottom - display.top;
        const HDC source = GetDC(nullptr);
        if (!source) return false;
        const HDC dest = CreateCompatibleDC(source);
        if (dest && !handle) {
            BITMAPINFO format{};
            format.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            format.bmiHeader.biWidth = width;
            format.bmiHeader.biHeight = -height;
            format.bmiHeader.biPlanes = 1;
            format.bmiHeader.biBitCount = 32;
            format.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            handle = CreateDIBSection(dest, &format, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (handle) {
                pixels = static_cast<uint8_t*>(bits);
                bytes = static_cast<size_t>(width) * height * 4;
            }
        }
        const HGDIOBJ old = dest && pixels ? SelectObject(dest, handle) : nullptr;
        const bool selected = old && old != HGDI_ERROR;
        bool copied = false;
        if (selected) {
            captured_s = capture_detail::seconds(capture_detail::Clock::now());
            copied = BitBlt(dest, 0, 0, width, height, source, display.left, display.top,
                            SRCCOPY | CAPTUREBLT | NOMIRRORBITMAP) && GdiFlush();
        }
        if (selected) SelectObject(dest, old);
        if (dest) DeleteDC(dest);
        ReleaseDC(nullptr, source);
        return copied;
    }
};

void mask_pixels(uint8_t* pixels, int width, const RECT& mask) {
    for (LONG y = mask.top; y < mask.bottom; ++y) {
        auto* row = pixels + (static_cast<size_t>(y) * width + mask.left) * 4;
        const auto bytes = static_cast<size_t>(mask.right - mask.left) * 4;
        std::memset(row, 0, bytes);
        for (size_t i = 3; i < bytes; i += 4) row[i] = 255;
    }
}

struct DisplayScale {
    void prepare(int width, int dw) {
        if (source_width == width && x0.size() == static_cast<size_t>(dw)) return;
        x0.resize(dw);
        x1.resize(dw);
        wx.resize(dw);
        const int max_x = (width - 1) * 4;
        for (int x = 0; x < dw; ++x) {
            const int64_t num = static_cast<int64_t>(x) * 2 * width + width - dw;
            const int64_t denom = 2 * static_cast<int64_t>(dw);
            // 7-bit fractional weight in [0, 128] so 255 * 128 + 64 <= 32704 fits int16_t.
            const int64_t pos = std::clamp<int64_t>(num * 128 / denom, 0, static_cast<int64_t>(width - 1) * 128);
            const int off = static_cast<int>(pos >> 7) * 4;
            x0[x] = off;
            x1[x] = std::min(max_x, off + 4);
            wx[x] = static_cast<uint16_t>(pos & 127);
        }
        source_width = width;
    }

    void resample(const uint8_t* source, int width, int height, std::vector<uint8_t>& pixels, int dw, int dh) {
        pixels.resize(static_cast<size_t>(dw) * dh * 4);
        if (width <= 0 || height <= 0 || dw <= 0 || dh <= 0) return;
        prepare(width, dw);
        const size_t src_stride = static_cast<size_t>(width) * 4;
#if defined(__SSE2__) || defined(_M_X64)
        const __m128i zero = _mm_setzero_si128();
        const __m128i bias = _mm_set1_epi16(64);
        const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        const __m128i w128 = _mm_set1_epi16(128);
#endif
        for (int y = 0; y < dh; ++y) {
            const int64_t num = static_cast<int64_t>(y) * 2 * height + height - dh;
            const int64_t denom = 2 * static_cast<int64_t>(dh);
            const int64_t pos = std::clamp<int64_t>(num * 128 / denom, 0, static_cast<int64_t>(height - 1) * 128);
            const int y0 = static_cast<int>(pos >> 7);
            const int y1 = std::min(height - 1, y0 + 1);
            const uint16_t wy = static_cast<uint16_t>(pos & 127);
            const uint16_t iwy = static_cast<uint16_t>(128 - wy);
            const auto* row0 = source + static_cast<size_t>(y0) * src_stride;
            const auto* row1 = source + static_cast<size_t>(y1) * src_stride;
            auto* dest = pixels.data() + static_cast<size_t>(y) * dw * 4;
            int x = 0;
#if defined(__SSE2__) || defined(_M_X64)
            const __m128i vwy = _mm_set1_epi16(static_cast<short>(wy));
            const __m128i viwy = _mm_set1_epi16(static_cast<short>(iwy));
            for (; x + 1 < dw; x += 2) {
                uint32_t u00a, u01a, u10a, u11a, u00b, u01b, u10b, u11b;
                std::memcpy(&u00a, row0 + x0[x], 4);
                std::memcpy(&u01a, row0 + x1[x], 4);
                std::memcpy(&u10a, row1 + x0[x], 4);
                std::memcpy(&u11a, row1 + x1[x], 4);
                std::memcpy(&u00b, row0 + x0[x + 1], 4);
                std::memcpy(&u01b, row0 + x1[x + 1], 4);
                std::memcpy(&u10b, row1 + x0[x + 1], 4);
                std::memcpy(&u11b, row1 + x1[x + 1], 4);

                const __m128i p00 = _mm_unpacklo_epi8(
                    _mm_unpacklo_epi32(_mm_cvtsi32_si128(static_cast<int>(u00a)), _mm_cvtsi32_si128(static_cast<int>(u00b))), zero);
                const __m128i p01 = _mm_unpacklo_epi8(
                    _mm_unpacklo_epi32(_mm_cvtsi32_si128(static_cast<int>(u01a)), _mm_cvtsi32_si128(static_cast<int>(u01b))), zero);
                const __m128i p10 = _mm_unpacklo_epi8(
                    _mm_unpacklo_epi32(_mm_cvtsi32_si128(static_cast<int>(u10a)), _mm_cvtsi32_si128(static_cast<int>(u10b))), zero);
                const __m128i p11 = _mm_unpacklo_epi8(
                    _mm_unpacklo_epi32(_mm_cvtsi32_si128(static_cast<int>(u11a)), _mm_cvtsi32_si128(static_cast<int>(u11b))), zero);

                const __m128i fxa = _mm_set1_epi16(static_cast<short>(wx[x]));
                const __m128i fxb = _mm_set1_epi16(static_cast<short>(wx[x + 1]));
                const __m128i vfx = _mm_unpacklo_epi64(fxa, fxb);
                const __m128i vifx = _mm_sub_epi16(w128, vfx);

                const __m128i top = _mm_srli_epi16(
                    _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(p00, vifx), _mm_mullo_epi16(p01, vfx)), bias), 7);
                const __m128i bot = _mm_srli_epi16(
                    _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(p10, vifx), _mm_mullo_epi16(p11, vfx)), bias), 7);
                const __m128i res = _mm_srli_epi16(
                    _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(top, viwy), _mm_mullo_epi16(bot, vwy)), bias), 7);
                const __m128i packed = _mm_or_si128(_mm_packus_epi16(res, res), alpha_mask);
                _mm_storel_epi64(reinterpret_cast<__m128i*>(dest + x * 4), packed);
            }
#endif
            for (; x < dw; ++x) {
                const auto* p00 = row0 + x0[x];
                const auto* p01 = row0 + x1[x];
                const auto* p10 = row1 + x0[x];
                const auto* p11 = row1 + x1[x];
                const int fx = wx[x];
                const int ifx = 128 - fx;
                auto* out = dest + x * 4;
                for (int c = 0; c < 3; ++c) {
                    const int top = (p00[c] * ifx + p01[c] * fx + 64) >> 7;
                    const int bot = (p10[c] * ifx + p11[c] * fx + 64) >> 7;
                    out[c] = static_cast<uint8_t>((top * iwy + bot * wy + 64) >> 7);
                }
                out[3] = 255;
            }
        }
    }

    int source_width = 0;
    std::vector<int> x0;
    std::vector<int> x1;
    std::vector<uint16_t> wx;
};

}  // namespace

struct DxgiCapture {
    Microsoft::WRL::ComPtr<ID3D11Device> dev;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> dup;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    HMONITOR bound_monitor = nullptr;
    RECT bound_rect{};
    int width = 0;
    int height = 0;
    bool has_frame = false;
    bool failed_permanently = false;
    int consecutive_failures = 0;
    int slow_frames = 0;
    std::vector<uint8_t> raw;
    std::vector<uint8_t> work;

    void clear() {
        dup.Reset();
        staging.Reset();
        ctx.Reset();
        dev.Reset();
        bound_monitor = nullptr;
        bound_rect = {};
        width = 0;
        height = 0;
        has_frame = false;
        if (!raw.empty()) SecureZeroMemory(raw.data(), raw.size());
        if (!work.empty()) SecureZeroMemory(work.data(), work.size());
        raw.clear();
        work.clear();
    }

    void reset_for_new_target() {
        clear();
        failed_permanently = false;
        consecutive_failures = 0;
        slow_frames = 0;
    }

    ~DxgiCapture() { clear(); }

    static bool disabled_by_env() {
        wchar_t v[2]{};
        return GetEnvironmentVariableW(L"WPIN_DISPLAY_NO_DXGI", v, 2) == 1 && v[0] == L'1';
    }

    bool init(HMONITOR mon, const RECT& display) {
        clear();
        if (failed_permanently || disabled_by_env() || !mon) return false;
        Microsoft::WRL::ComPtr<IDXGIFactory1> fac;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) { failed_permanently = true; return false; }
        Microsoft::WRL::ComPtr<IDXGIAdapter1> found_adapter;
        Microsoft::WRL::ComPtr<IDXGIOutput> found_output;
        for (UINT ai = 0; !found_output; ++ai) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> ad;
            if (FAILED(fac->EnumAdapters1(ai, &ad))) break;
            for (UINT oi = 0; ; ++oi) {
                Microsoft::WRL::ComPtr<IDXGIOutput> out;
                if (FAILED(ad->EnumOutputs(oi, &out))) break;
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(out->GetDesc(&od)) && od.AttachedToDesktop &&
                    od.Monitor == mon && EqualRect(&od.DesktopCoordinates, &display)) {
                    found_adapter = ad;
                    found_output = out;
                    break;
                }
            }
        }
        if (!found_adapter || !found_output) return false;
        Microsoft::WRL::ComPtr<IDXGIOutput1> out1;
        if (FAILED(found_output.As(&out1))) return false;
        D3D_FEATURE_LEVEL fl{};
        if (FAILED(D3D11CreateDevice(found_adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                     nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx))) {
            return false;
        }
        const HRESULT dup_hr = out1->DuplicateOutput(dev.Get(), &dup);
        if (FAILED(dup_hr)) {
            clear();
            if (dup_hr == DXGI_ERROR_UNSUPPORTED || dup_hr == E_INVALIDARG ||
                dup_hr == E_ACCESSDENIED || ++consecutive_failures >= 2) {
                failed_permanently = true;
            }
            return false;
        }
        DXGI_OUTDUPL_DESC dd{};
        dup->GetDesc(&dd);
        const int w = display.right - display.left;
        const int h = display.bottom - display.top;
        if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY ||
            static_cast<int>(dd.ModeDesc.Width) != w || static_cast<int>(dd.ModeDesc.Height) != h) {
            clear();
            failed_permanently = true;
            return false;
        }
        bound_monitor = mon;
        bound_rect = display;
        width = w;
        height = h;
        consecutive_failures = 0;
        return true;
    }

    bool copy(HMONITOR mon, const RECT& display, double& captured_s, uint8_t*& out_pixels) {
        out_pixels = nullptr;
        if (disabled_by_env() || failed_permanently) return false;
        const int w = display.right - display.left;
        const int h = display.bottom - display.top;
        if (w <= 0 || h <= 0) return false;
        const auto copy_started = capture_detail::Clock::now();
        if (!dup || bound_monitor != mon || !EqualRect(&bound_rect, &display)) {
            if (!init(mon, display)) return false;
        }
        for (int dx_try = 0; dx_try < 2; ++dx_try) {
            DXGI_OUTDUPL_FRAME_INFO fi{};
            Microsoft::WRL::ComPtr<IDXGIResource> res;
            captured_s = capture_detail::seconds(capture_detail::Clock::now());
            HRESULT hr = dup->AcquireNextFrame(dx_try == 0 ? 0 : 16, &fi, &res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                if (has_frame && raw.size() == static_cast<size_t>(w) * h * 4) {
                    out_pixels = raw.data();
                    return true;
                }
                if (dx_try == 0) {
                    captured_s = capture_detail::seconds(capture_detail::Clock::now());
                    hr = dup->AcquireNextFrame(16, &fi, &res);
                }
                if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
            }
            if (FAILED(hr)) {
                clear();
                if (++consecutive_failures >= 2) failed_permanently = true;
                return false;
            }
            struct FrameGuard {
                IDXGIOutputDuplication* d;
                ~FrameGuard() { if (d) d->ReleaseFrame(); }
            } guard{dup.Get()};
            if (fi.LastPresentTime.QuadPart == 0 && !has_frame) {
                if (dx_try == 0) continue;
                return false;
            }
            Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
            if (FAILED(res.As(&tex))) { clear(); return false; }
            D3D11_TEXTURE2D_DESC td{};
            tex->GetDesc(&td);
            if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
                static_cast<int>(td.Width) != w || static_cast<int>(td.Height) != h) {
                clear();
                failed_permanently = true;
                return false;
            }
            if (!staging) {
                D3D11_TEXTURE2D_DESC sd = td;
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                sd.MiscFlags = 0;
                if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) {
                    clear();
                    return false;
                }
            }
            ctx->CopyResource(staging.Get(), tex.Get());
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                clear();
                return false;
            }
            const size_t row_bytes = static_cast<size_t>(w) * 4;
            const size_t total_bytes = row_bytes * h;
            raw.resize(total_bytes);
            if (mapped.RowPitch == row_bytes) {
                std::memcpy(raw.data(), mapped.pData, total_bytes);
            } else {
                const auto* src = static_cast<const uint8_t*>(mapped.pData);
                auto* dst = raw.data();
                for (int y = 0; y < h; ++y) {
                    std::memcpy(dst + static_cast<size_t>(y) * row_bytes,
                                src + static_cast<size_t>(y) * mapped.RowPitch, row_bytes);
                }
            }
            ctx->Unmap(staging.Get(), 0);
            const bool was_warm = has_frame;
            has_frame = true;
            consecutive_failures = 0;
            out_pixels = raw.data();
            const double copy_ms = capture_detail::elapsed_ms(copy_started);
            if ((was_warm && copy_ms > 120.0) || (!was_warm && copy_ms > 300.0)) {
                if (++slow_frames >= 1 && was_warm) {
                    // DXGI is stalling behind GPU composition (e.g. Chrome on iGPU);
                    // return this already-copied frame and fall back to faster GDI next frame.
                    failed_permanently = true;
                } else if (slow_frames >= 2) {
                    failed_permanently = true;
                }
            } else {
                slow_frames = 0;
            }
            return true;
        }
        return false;
    }
};

struct SingleDisplayCapturer::Impl {
    HMONITOR target = nullptr;
    Monitor bound;
    Desktop desktop;
    Bitmap bitmap;
    DxgiCapture dxgi;
    capture_detail::ImageHistory history;
    DisplayScale scale;
    std::vector<uint8_t> scaled_bgra;
    std::vector<Window> initial, before_pixels, observed;
    WindowOrder before_order, observed_order;
    std::vector<RECT> masks, observed_masks;
    uint32_t sequence = 0;
    int max_edge = 1280;
    float jpeg_quality = 0.72f;
    std::mutex overlay_mu;
    std::vector<HWND> decorative_overlays;
    std::atomic<const char*> capture_stage{"not_started"};
    std::atomic<uint32_t> capture_window_index{0};
};

SingleDisplayCapturer::SingleDisplayCapturer() : impl_(std::make_unique<Impl>()) {}
SingleDisplayCapturer::~SingleDisplayCapturer() = default;

bool SingleDisplayCapturer::set_target(HMONITOR monitor) {
    release_capture_resources();
    impl_->target = nullptr;
    Monitor current;
    Desktop desktop;
    if (desktop_failure(desktop) || !monitor_info(monitor, current)) return false;
    impl_->target = monitor;
    impl_->bound = std::move(current);
    impl_->desktop = desktop;
    impl_->dxgi.reset_for_new_target();
    uia_guard::set_multi_window_mode(true);
    return true;
}

bool SingleDisplayCapturer::target_bounds(RECT& out) const {
    return !target_failure(out);
}

const char* SingleDisplayCapturer::target_failure(RECT& out) const {
    out = {};
    if (!impl_->target) return "display_target_not_bound";
    Desktop desktop;
    if (const auto* reason = desktop_failure(desktop)) return reason;
    Monitor current;
    if (desktop != impl_->desktop) {
        impl_->target = nullptr;
        return "display_session_changed";
    }
    if (!monitor_info(impl_->target, current) || current != impl_->bound) {
        impl_->target = nullptr;
        return "display_monitor_geometry_or_identity_changed";
    }
    out = current.bounds;
    return nullptr;
}

bool SingleDisplayCapturer::authorized_desktop_is_active() const {
    return !authorized_desktop_failure();
}

const char* SingleDisplayCapturer::authorized_desktop_failure() const {
    Desktop desktop;
    if (const auto* reason = desktop_failure(desktop)) return reason;
    return desktop == impl_->desktop ? nullptr : "display_session_changed";
}

void SingleDisplayCapturer::set_max_edge(int pixels) {
    const int edge = std::max(0, pixels);
    if (impl_->max_edge != edge) impl_->history.clear();
    impl_->max_edge = edge;
}

void SingleDisplayCapturer::set_jpeg_quality(float quality) {
    if (std::isfinite(quality)) impl_->jpeg_quality = std::clamp(quality, 0.30f, 0.95f);
}

void SingleDisplayCapturer::set_decorative_pointer_overlay(HWND hwnd) {
    std::lock_guard lock(impl_->overlay_mu);
    impl_->decorative_overlays.clear();
    if (hwnd) impl_->decorative_overlays.push_back(hwnd);
}

void SingleDisplayCapturer::set_decorative_overlays(const std::vector<HWND>& hwnds) {
    std::lock_guard lock(impl_->overlay_mu);
    impl_->decorative_overlays.clear();
    impl_->decorative_overlays.reserve(hwnds.size());
    for (HWND h : hwnds) {
        if (h) impl_->decorative_overlays.push_back(h);
    }
}

void SingleDisplayCapturer::release_capture_resources() {
    impl_->dxgi.clear();
    impl_->bitmap.clear();
    impl_->history.clear();
}

bool is_transient_display_race(const char* reason) {
    if (!reason) return false;
    return std::strcmp(reason, "display_pre_capture_window_members_changed") == 0 ||
           std::strcmp(reason, "display_pre_capture_window_identity_changed") == 0 ||
           std::strcmp(reason, "display_pre_capture_window_geometry_changed") == 0 ||
           std::strcmp(reason, "display_post_capture_window_members_changed") == 0 ||
           std::strcmp(reason, "display_post_capture_window_identity_changed") == 0 ||
           std::strcmp(reason, "display_post_capture_window_geometry_changed") == 0 ||
           std::strcmp(reason, "display_post_mask_window_members_changed") == 0 ||
           std::strcmp(reason, "display_post_mask_window_identity_changed") == 0 ||
           std::strcmp(reason, "display_post_mask_window_geometry_changed") == 0 ||
           std::strcmp(reason, "display_window_masks_changed") == 0;
}

const char* SingleDisplayCapturer::capture_stage_for_test() const {
    return impl_->capture_stage.load(std::memory_order_acquire);
}

uint32_t SingleDisplayCapturer::capture_window_index_for_test() const {
    return impl_->capture_window_index.load(std::memory_order_relaxed);
}

bool SingleDisplayCapturer::capture_frame(CapturedFrame& out, bool encode_jpeg, bool keep_bgra,
                                          bool record_stage_for_test) {
    out = {};
    const auto preflight_started = capture_detail::Clock::now();
    auto* const window_index_for_test = record_stage_for_test ? &impl_->capture_window_index : nullptr;
    const auto record_stage = [&](const char* stage) {
        if (!record_stage_for_test) return;
        window_index_for_test->store(0, std::memory_order_relaxed);
        impl_->capture_stage.store(stage, std::memory_order_release);
    };
    const auto hold = [&](const char* reason, bool keep_dxgi = false) {
        out = {};
        out.privacy_held = true;
        out.hold_reason = reason;
        record_stage("release_held_resources");
        if (keep_dxgi) {
            // Preserve the D3D11 duplication across transient window churn while still
            // invalidating cached frame bytes so the next frame must be freshly acquired.
            impl_->dxgi.has_frame = false;
            if (!impl_->dxgi.raw.empty()) SecureZeroMemory(impl_->dxgi.raw.data(), impl_->dxgi.raw.size());
            if (!impl_->dxgi.work.empty()) SecureZeroMemory(impl_->dxgi.work.data(), impl_->dxgi.work.size());
            impl_->bitmap.clear();
            impl_->history.clear();
        } else {
            release_capture_resources();
        }
        return false;
    };
    RECT display{};
    record_stage("target_preflight");
    if (const auto* reason = target_failure(display)) return hold(reason);
    auto& initial = impl_->initial;
    auto& before_pixels = impl_->before_pixels;
    auto& observed = impl_->observed;
    auto& before_order = impl_->before_order;
    auto& observed_order = impl_->observed_order;
    auto& masks = impl_->masks;
    auto& observed_masks = impl_->observed_masks;

    // Retry strictly transient window/mask churn (e.g. Chrome launching or updating
    // tabs/tooltips) without weakening any pre/post privacy or Z-order verification.
    bool input_order_confirmed = false;
    bool used_dxgi = false;
    uint8_t* captured_pixels = nullptr;
    double captured_s = 0.0;
    std::chrono::steady_clock::time_point pixels_started{};
    std::chrono::steady_clock::time_point pixels_finished{};
    const char* race_reason = nullptr;
    const auto retry_deadline = preflight_started + std::chrono::milliseconds(750);
    uia_guard::set_multi_window_mode(true);
    for (int attempt = 0; attempt < 8; ++attempt) {
        race_reason = nullptr;
        record_stage("snapshot_overlays");
        std::vector<HWND> overlays;
        {
            std::lock_guard lock(impl_->overlay_mu);
            overlays = impl_->decorative_overlays;
        }
        record_stage("collect_initial_windows");
        if (!collect(display, initial, overlays)) return hold("display_window_enumeration_failed");
        WindowOrder initial_order;
        const bool have_initial_order = collect_z_order(initial, initial_order);
        record_stage("scan_pre_capture_masks");
        std::string mask_err;
        HWND failed_hwnd = nullptr;
        if (!gather_masks(display, initial, have_initial_order ? &initial_order : nullptr, masks,
                          window_index_for_test, mask_err, &failed_hwnd)) {
            if (is_transient_mask_error(mask_err) || (failed_hwnd && !IsWindow(failed_hwnd))) {
                race_reason = "display_window_masks_changed";
            } else {
                log_mask_failure_once("pre", failed_hwnd, mask_err);
                return hold("display_window_privacy_check_failed");
            }
        }
        if (!race_reason) {
            RECT checked{};
            record_stage("recheck_before_pixels");
            if (const auto* reason = target_failure(checked)) return hold(reason);
            if (!EqualRect(&display, &checked)) return hold("display_monitor_geometry_changed");
            if (!collect(display, before_pixels, overlays)) return hold("display_pre_capture_window_enumeration_failed");
            if (const auto* reason = window_change_reason(window_change(initial, before_pixels), WindowCheck::before_pixels)) {
                race_reason = reason;
            } else {
                input_order_confirmed = collect_z_order(before_pixels, before_order);
                record_stage("capture_pixels");
                pixels_started = capture_detail::Clock::now();
                captured_s = 0.0;
                captured_pixels = nullptr;
                used_dxgi = impl_->dxgi.copy(impl_->target, display, captured_s, captured_pixels);
                if (!used_dxgi) {
                    if (!impl_->bitmap.copy(display, captured_s)) return hold("display_capture_failed");
                    captured_pixels = impl_->bitmap.pixels;
                }
                pixels_finished = capture_detail::Clock::now();
                record_stage("recheck_after_pixels");
                if (!collect(display, observed, overlays)) return hold("display_post_capture_window_enumeration_failed");
                if (const auto* reason = window_change_reason(window_change(initial, observed), WindowCheck::after_pixels)) {
                    race_reason = reason;
                } else {
                    input_order_confirmed = input_order_confirmed && collect_z_order(observed, observed_order) &&
                                            same_window_order(before_order, observed_order);
                    if (const auto* reason = target_failure(checked)) return hold(reason);
                    if (!EqualRect(&display, &checked)) return hold("display_monitor_geometry_changed");
                    record_stage("scan_post_capture_masks");
                    if (!gather_masks(display, observed, input_order_confirmed ? &observed_order : nullptr,
                                      observed_masks, window_index_for_test, mask_err, &failed_hwnd)) {
                        if (is_transient_mask_error(mask_err) || (failed_hwnd && !IsWindow(failed_hwnd))) {
                            race_reason = "display_window_masks_changed";
                        } else {
                            log_mask_failure_once("post", failed_hwnd, mask_err);
                            return hold("display_post_capture_window_privacy_check_failed");
                        }
                    } else {
                        record_stage("validate_masks_and_windows");
                        if (!collect(display, observed, overlays)) return hold("display_post_mask_window_enumeration_failed");
                        if (const auto* reason = window_change_reason(window_change(initial, observed), WindowCheck::after_masks)) {
                            race_reason = reason;
                        } else if (!std::ranges::equal(masks, observed_masks, [](const auto& a, const auto& b) { return EqualRect(&a, &b); })) {
                            race_reason = "display_window_masks_changed";
                        } else {
                            input_order_confirmed = input_order_confirmed && collect_z_order(observed, observed_order) &&
                                                    same_window_order(before_order, observed_order);
                            if (const auto* reason = target_failure(checked)) return hold(reason);
                            if (!EqualRect(&display, &checked)) return hold("display_monitor_geometry_changed");
                            break;
                        }
                    }
                }
            }
        }
        if (race_reason && is_transient_display_race(race_reason) && attempt < 7 &&
            capture_detail::Clock::now() < retry_deadline) {
            static constexpr DWORD kBackoffMs[] = {6, 8, 10, 12, 16, 16, 16};
            record_stage("retry_window_change");
            Sleep(kBackoffMs[attempt]);
            continue;
        }
        RECT check_after{};
        const bool transient_only = race_reason && is_transient_display_race(race_reason) && !target_failure(check_after);
        return hold(race_reason ? race_reason : "display_window_validation_failed", transient_only);
    }
    RECT checked{};
    out.timing.privacy_ms = capture_detail::elapsed_ms(preflight_started, pixels_started) +
                            capture_detail::elapsed_ms(pixels_finished);
    out.timing.capture_ms = capture_detail::elapsed_ms(pixels_started, pixels_finished);

    record_stage("apply_masks");
    const int width = display.right - display.left, height = display.bottom - display.top;
    out.win_x = display.left;
    out.win_y = display.top;
    out.win_w = out.width = width;
    out.win_h = out.height = height;
    if (impl_->max_edge > 0 && std::max(width, height) > impl_->max_edge) {
        const double factor = static_cast<double>(impl_->max_edge) / std::max(width, height);
        out.width = std::max(16, static_cast<int>(width * factor / 2) * 2);
        out.height = std::max(16, static_cast<int>(height * factor / 2) * 2);
    }
    uint8_t* final_pixels = captured_pixels;
    if (used_dxgi && !masks.empty()) {
        // Keep dxgi.raw pristine for unchanged-frame reuse while masking a working copy.
        impl_->dxgi.work.assign(captured_pixels, captured_pixels + static_cast<size_t>(width) * height * 4);
        final_pixels = impl_->dxgi.work.data();
    }
    for (auto mask : masks) {
        OffsetRect(&mask, -display.left, -display.top);
        mask_pixels(final_pixels, width, mask);
        const auto left = mask.left * out.width / width, top = mask.top * out.height / height;
        const auto right = (mask.right * out.width + width - 1) / width;
        const auto bottom = (mask.bottom * out.height + height - 1) / height;
        out.password_masks.push_back({static_cast<int>(left), static_cast<int>(top),
                                      static_cast<int>(right - left), static_cast<int>(bottom - top)});
    }
    const bool scaled = out.width != width || out.height != height;
    if (scaled) {
        impl_->scale.resample(final_pixels, width, height, impl_->scaled_bgra, out.width, out.height);
        final_pixels = impl_->scaled_bgra.data();
        for (const auto& mask : out.password_masks)
            mask_pixels(final_pixels, out.width, {mask.x, mask.y, mask.x + mask.w, mask.y + mask.h});
    } else {
        if (used_dxgi && final_pixels == impl_->dxgi.raw.data()) {
            impl_->dxgi.work.assign(captured_pixels, captured_pixels + static_cast<size_t>(width) * height * 4);
            final_pixels = impl_->dxgi.work.data();
        }
        const size_t total_bytes = static_cast<size_t>(width) * height * 4;
        for (size_t i = 3; i < total_bytes; i += 4) final_pixels[i] = 255;
    }
    if (input_order_confirmed) {
        for (const auto* window : observed_order) if (!window->owned) out.visible_windows.push_back(window->identity);
    }
    out.password_masked = !out.password_masks.empty();
    out.dpi_scale = impl_->bound.dpi_x / 96.0;
    out.captured_s = captured_s;
    out.capture_backend = used_dxgi ? "Display-DXGI" : "Display-GDI";
    record_stage("prepare_frame");
    impl_->history.prepare(out, final_pixels, encode_jpeg, impl_->jpeg_quality);
    if (encode_jpeg && out.jpeg.empty()) return hold("display_jpeg_failed");
    record_stage("verify_final_target");
    const auto verify_started = capture_detail::Clock::now();
    if (const auto* reason = target_failure(checked)) return hold(reason);
    if (!EqualRect(&display, &checked)) return hold("display_monitor_geometry_changed");
    out.timing.privacy_ms += capture_detail::elapsed_ms(verify_started);
    out.seq = ++impl_->sequence;
    record_stage("store_frame");
    if (scaled) impl_->history.store(out, impl_->scaled_bgra, keep_bgra);
    else impl_->history.store(out, final_pixels, keep_bgra);
    record_stage("frame_ready");
    return true;
}

}  // namespace wpin::client
#endif
