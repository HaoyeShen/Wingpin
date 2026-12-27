#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "../client/wpin_capture.hpp"
#include "../client/wpin_password_guard.hpp"
#include "../client/wpin_uia.hpp"

namespace fs = std::filesystem;
using namespace wpin::client;

namespace {

HWND read_hwnd(const fs::path& state) {
    std::ifstream f(state, std::ios::binary);
    if (!f) return nullptr;
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto pos = s.find("\"hwnd\":");
    if (pos == std::string::npos) return nullptr;
    return reinterpret_cast<HWND>(static_cast<uintptr_t>(std::strtoull(s.c_str() + pos + 7, nullptr, 10)));
}

bool read_bool(const fs::path& state, const char* key) {
    std::ifstream f(state, std::ios::binary);
    if (!f) return false;
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return s.find(std::string("\"") + key + "\":true") != std::string::npos;
}

void write_cmd(const fs::path& p, const std::string& cmd) {
    FILE* f = _wfopen(p.c_str(), L"wb");
    if (f) { std::string l = cmd + "\n"; fwrite(l.data(), 1, l.size(), f); fclose(f); }
}

struct PasswordState {
    bool style_read = false;
    bool password_style = false;
    bool char_read = false;
    DWORD_PTR password_char = 0;

    bool matches(DWORD_PTR expected_char) const {
        return style_read && char_read && password_style == (expected_char != 0) && password_char == expected_char;
    }
};

PasswordState read_password_state(HWND edit) {
    PasswordState state;
    const auto style = GetWindowLongPtrW(edit, GWL_STYLE);
    if (!(style & WS_CHILD)) return state;
    state.style_read = true;
    state.password_style = (style & ES_PASSWORD) != 0;
    state.char_read = SendMessageTimeoutW(edit, EM_GETPASSWORDCHAR, 0, 0, SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, 20,
                                          &state.password_char) != 0;
    return state;
}

PasswordState wait_password_state(HWND edit, DWORD_PTR expected_char) {
    const auto deadline = GetTickCount64() + 1200;
    PasswordState state;
    do {
        state = read_password_state(edit);
        if (state.matches(expected_char)) break;
        Sleep(20);
    } while (GetTickCount64() < deadline);
    return state;
}

bool center_is_black(const CapturedFrame& fr, const MaskRect& m) {
    if (fr.bgra.empty() || fr.win_w <= 0 || fr.win_h <= 0) return false;
    const int cx = std::clamp((m.x + m.w / 2) * fr.width / fr.win_w, 0, fr.width - 1);
    const int cy = std::clamp((m.y + m.h / 2) * fr.height / fr.win_h, 0, fr.height - 1);
    const uint8_t* p = fr.bgra.data() + (static_cast<size_t>(cy) * fr.width + cx) * 4;
    return p[0] == 0 && p[1] == 0 && p[2] == 0;
}

bool capture_ref_pw_full(HWND hwnd, int w, int h, std::vector<uint8_t>& out) {
    HDC sdc = GetDC(nullptr), mdc = CreateCompatibleDC(sdc); ReleaseDC(nullptr, sdc);
    BITMAPINFO bmi{}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w; bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bm = CreateDIBSection(mdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mdc, bm);
    out.resize(static_cast<size_t>(w) * h * 4);
    std::memset(bits, 0, out.size());
    BOOL ok = PrintWindow(hwnd, mdc, 2) && GdiFlush();
    if (ok) std::memcpy(out.data(), bits, out.size());
    SelectObject(mdc, old); DeleteObject(bm); DeleteDC(mdc);
    return ok != FALSE;
}

const uint8_t* pixel_at(const CapturedFrame& frame, LONG x, LONG y) {
    return frame.bgra.data() + (static_cast<size_t>(y) * frame.width + x) * 4;
}

template<class Check>
bool all_pixels(const CapturedFrame& frame, RECT area, Check check) {
    if (area.left < 0 || area.top < 0 || area.right > frame.width || area.bottom > frame.height) return false;
    for (LONG y = area.top; y < area.bottom; ++y)
        for (LONG x = area.left; x < area.right; ++x)
            if (!check(pixel_at(frame, x, y))) return false;
    return true;
}

LRESULT CALLBACK cover_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg != WM_PAINT) return DefWindowProcW(hwnd, msg, wp, lp);
    PAINTSTRUCT paint{};
    const HDC dc = BeginPaint(hwnd, &paint);
    SetDCBrushColor(dc, RGB(255, 0, 255));
    FillRect(dc, &paint.rcPaint, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    EndPaint(hwnd, &paint);
    return 0;
}

int require_wgc_geometry(HWND hwnd, DWORD fixture_pid, const fs::path& cmd) {
    RECT outer{}, visible{};
    POINT client{};
    int wgc_frames = 0;
    const auto finish = [&](const char* phase, bool ok = false) {
        std::printf("{\"ok\":%s,\"phase\":\"%s\",\"required_backend\":\"WGC\",\"wgc_frames\":%d,"
                    "\"outer\":[%ld,%ld],\"visible\":[%ld,%ld]}\n",
                    ok ? "true" : "false", phase, wgc_frames, outer.right - outer.left, outer.bottom - outer.top,
                    visible.right - visible.left, visible.bottom - visible.top);
        return ok ? 0 : 1;
    };
    DWORD owner = 0;
    if (!GetWindowThreadProcessId(hwnd, &owner) || owner != fixture_pid) return finish("fixture_identity");
    if (!GetWindowRect(hwnd, &outer) || !ClientToScreen(hwnd, &client) ||
        FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &visible, sizeof(visible))) ||
        IsRectEmpty(&visible) || EqualRect(&outer, &visible) || visible.left < outer.left || visible.top < outer.top ||
        visible.right > outer.right || visible.bottom > outer.bottom) return finish("fixture_geometry");
    OffsetRect(&visible, -outer.left, -outer.top);
    const LONG client_x = client.x - outer.left, client_y = client.y - outer.top;
    RECT button{};
    if (!GetWindowRect(GetDlgItem(hwnd, 101), &button) || IsRectEmpty(&button)) return finish("fixture_reference");
    const LONG button_width = button.right - button.left;
    // Step 1 is 124 logical pixels wide. Its physical width also accounts for DWM scaling of the fixture.
    const auto scale = [&](LONG logical) { return MulDiv(logical, button_width, 124); };
    const LONG track_top = client_y + scale(174), track_right = client_x + scale(434);
    const LONG track_center_y = client_y + scale(181);
    const LONG edge_margin = button_width == 124 ? 0 : 2;
    const LONG inside_x = track_right - 1 - edge_margin, outside_x = track_right + edge_margin;
    const LONG inside_y = track_top + edge_margin, outside_y = track_top - 1 - edge_margin;
    if (!PtInRect(&visible, {inside_x, outside_y}) || !PtInRect(&visible, {outside_x, track_center_y}))
        return finish("reference_geometry");
    if (!SetEnvironmentVariableW(L"WPIN_CAPTURE_BACKEND", L"wgc")) return finish("set_wgc_backend");

    SingleWindowCapturer cap;
    cap.set_target(hwnd, false);
    cap.set_max_edge(0);
    cap.set_mask_provider(find_password_masks);
    const auto next_frame = [&](CapturedFrame& frame) {
        const auto deadline = GetTickCount64() + 3000;
        while (GetTickCount64() < deadline) {
            if (cap.capture_frame(frame, false, true) && frame.capture_backend == "WGC") {
                ++wgc_frames;
                return frame.win_x == outer.left && frame.win_y == outer.top &&
                    frame.width == outer.right - outer.left && frame.height == outer.bottom - outer.top &&
                    frame.bgra.size() == static_cast<size_t>(frame.width) * frame.height * 4;
            }
            Sleep(5);
        }
        return false;
    };
    const auto black = [](const uint8_t* p) { return p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 255; };
    const auto reference = [&](const CapturedFrame& frame) {
        const auto color = [&](LONG x, LONG y, int r, int g, int b) {
            const auto* p = pixel_at(frame, x, y);
            return std::abs(p[2] - r) <= 5 && std::abs(p[1] - g) <= 5 && std::abs(p[0] - b) <= 5;
        };
        // The moving marker ends before the track's right edge.
        return color(outside_x, track_center_y, 15, 23, 42) && color(inside_x, track_center_y, 30, 41, 59) &&
               color(inside_x, outside_y, 15, 23, 42) && color(inside_x, inside_y, 30, 41, 59);
    };
    CapturedFrame frame;
    if (!next_frame(frame)) return finish("initial_wgc_frame");
    if (!reference(frame)) return finish("reference_coordinates");
    if (!all_pixels(frame, {0, 0, frame.width, visible.top}, black) ||
        !all_pixels(frame, {0, visible.bottom, frame.width, frame.height}, black) ||
        !all_pixels(frame, {0, visible.top, visible.left, visible.bottom}, black) ||
        !all_pixels(frame, {visible.right, visible.top, frame.width, visible.bottom}, black))
        return finish("non_content_margin");

    write_cmd(cmd, "secret_on:wgc-security");
    HWND secret = nullptr;
    for (int i = 0; i < 60 && !secret; ++i) {
        const HWND candidate = GetDlgItem(hwnd, 202);
        if (candidate && IsWindowVisible(candidate)) secret = candidate;
        else Sleep(20);
    }
    RECT secret_rect{};
    if (!secret || !(GetWindowLongPtrW(secret, GWL_STYLE) & ES_PASSWORD) || !GetWindowRect(secret, &secret_rect))
        return finish("fixture_password");
    OffsetRect(&secret_rect, -outer.left, -outer.top);
    if (IsRectEmpty(&secret_rect) || !PtInRect(&visible, {secret_rect.left, secret_rect.top}) ||
        !PtInRect(&visible, {secret_rect.right - 1, secret_rect.bottom - 1})) return finish("password_geometry");
    if (!next_frame(frame)) return finish("password_frame_unavailable");
    if (!frame.password_masked || !all_pixels(frame, secret_rect, black)) return finish("password_mask");
    if (!reference(frame)) return finish("password_reference");

    const auto instance = GetModuleHandleW(nullptr);
    WNDCLASSW window_class{};
    window_class.lpfnWndProc = cover_proc;
    window_class.hInstance = instance;
    window_class.lpszClassName = L"WingpinWgcSecurityCover";
    if (!RegisterClassW(&window_class)) return finish("cover_class");
    struct OwnWindow {
        HWND handle;
        ~OwnWindow() { if (handle) DestroyWindow(handle); }
    } cover{CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, window_class.lpszClassName,
                            L"", WS_POPUP, outer.left + inside_x - 28, outer.top + track_center_y - 20, 56, 40,
                            nullptr, nullptr, instance, nullptr)};
    if (!cover.handle || !SetWindowPos(cover.handle, HWND_TOPMOST, 0, 0, 0, 0,
                                      SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE))
        return finish("cover_window");
    UpdateWindow(cover.handle);
    if (FAILED(DwmFlush()) || WindowFromPoint({outer.left + inside_x, outer.top + track_center_y}) != cover.handle)
        return finish("cover_occlusion");
    const auto not_magenta = [](const uint8_t* p) { return p[0] < 225 || p[1] > 30 || p[2] < 225; };
    if (!next_frame(frame) || !reference(frame) || !all_pixels(frame, {0, 0, frame.width, frame.height}, not_magenta) ||
        !frame.password_masked || !all_pixels(frame, secret_rect, black)) return finish("cover_pixel_isolation");

    write_cmd(cmd, "secret_off:wgc-security");
    for (int i = 0; i < 60 && IsWindowVisible(secret); ++i) Sleep(20);
    if (IsWindowVisible(secret) || !next_frame(frame) || frame.password_masked || all_pixels(frame, secret_rect, black))
        return finish("password_unmask");
    return finish("finished", true);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    fs::path fixture = L"wpin_fixture.exe";
    bool require_wgc = false, fixture_supplied = false;
    for (int i = 1; i < argc; ++i) {
        if (std::wstring_view(argv[i]) == L"--require-wgc") require_wgc = true;
        else if (!fixture_supplied) { fixture = argv[i]; fixture_supplied = true; }
    }
    std::error_code ec;
    const auto base = fs::current_path(ec);
    if (ec) return 2;
    const auto dir = base / (L"security-guard-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                             std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(dir, ec) || ec) return 2;
    const auto state = dir / L"state.json", cmd = dir / L"cmd.txt";

    std::wstring cmdline = L"\"" + fixture.native() + L"\" --state \"" + state.native() + L"\" --cmd \"" + cmd.native() + L"\"";
    // Match the physical 480x320 test window even on scaled desktops.
    if (!require_wgc) cmdline += L" --latency-physical";
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(fixture.c_str(), cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 2;
    CloseHandle(pi.hThread);
    HWND hwnd = nullptr;
    for (int i = 0; i < 100 && !hwnd; ++i) {
        Sleep(30);
        const auto candidate = read_hwnd(state);
        DWORD pid = 0;
        if (candidate && GetWindowThreadProcessId(candidate, &pid) && pid == pi.dwProcessId &&
            GetAncestor(candidate, GA_ROOT) == candidate && IsWindowVisible(candidate)) hwnd = candidate;
    }
    if (!hwnd) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        CloseHandle(pi.hProcess);
        return 2;
    }
    SetWindowPos(hwnd, HWND_TOPMOST, 40, 40, 480, 320, SWP_SHOWWINDOW | (require_wgc ? SWP_NOSIZE : 0));
    UpdateWindow(hwnd); Sleep(150);
    if (require_wgc) {
        const int result = require_wgc_geometry(hwnd, pi.dwProcessId, cmd);
        DWORD owner = 0;
        if (GetWindowThreadProcessId(hwnd, &owner) && owner == pi.dwProcessId) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        if (WaitForSingleObject(pi.hProcess, 2000) != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
        }
        CloseHandle(pi.hProcess);
        return result;
    }

    SingleWindowCapturer cap;
    cap.set_target(hwnd, false);
    cap.set_max_edge(1280);
    cap.set_mask_provider(find_password_masks);

    // Warm baseline (Frame 1 full, Frame 2..4 fast hybrid)
    CapturedFrame f;
    bool ok_warm = cap.capture_frame(f, false, true) && cap.capture_frame(f, false, true) && cap.capture_frame(f, false, true);
    bool hit_before = uia_guard::is_verified_pure_win32_window(hwnd);

    // Non-client pixel exactness vs fresh PW_RENDERFULLCONTENT
    RECT wr{}, cr{}; POINT c0{0, 0};
    GetWindowRect(hwnd, &wr); GetClientRect(hwnd, &cr); ClientToScreen(hwnd, &c0);
    int w = wr.right - wr.left, h = wr.bottom - wr.top;
    int ox = c0.x - wr.left, oy = c0.y - wr.top, cw = cr.right - cr.left, ch = cr.bottom - cr.top;
    std::vector<uint8_t> ref;
    bool ref_ok = capture_ref_pw_full(hwnd, w, h, ref);
    int nc_diff = 0;
    if (ref_ok && f.bgra.size() == ref.size()) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                if (x >= ox && x < ox + cw && y >= oy && y < oy + ch) continue;
                size_t i = (static_cast<size_t>(y) * w + x) * 4;
                int d = std::abs(int(f.bgra[i]) - int(ref[i])) + std::abs(int(f.bgra[i+1]) - int(ref[i+1])) +
                        std::abs(int(f.bgra[i+2]) - int(ref[i+2]));
                if (d > 2) nc_diff++;
            }
        }
    } else nc_diff = -1;

    // 1. Dynamic secret_on -> MUST mask on very first capture!
    write_cmd(cmd, "secret_on:1");
    for (int i = 0; i < 60 && !read_bool(state, "secret"); ++i) Sleep(20);
    Sleep(50);
    const HWND secret = GetDlgItem(hwnd, 202);
    RECT secret_rect{};
    const RECT client_screen{c0.x, c0.y, c0.x + cw, c0.y + ch};
    RECT visible{};
    const bool secret_visible = secret && IsWindowVisible(secret) && GetWindowRect(secret, &secret_rect) &&
                                IntersectRect(&visible, &secret_rect, &client_screen) && EqualRect(&visible, &secret_rect);
    CapturedFrame f_sec;
    bool sec_cap_ok = cap.capture_frame(f_sec, false, true);
    bool sec_masked = secret_visible && sec_cap_ok && f_sec.password_masked && !f_sec.password_masks.empty() &&
                      center_is_black(f_sec, f_sec.password_masks.front());
    // Also verify second frame (fast path hit WITH active password mask!)
    CapturedFrame f_sec2;
    bool sec2_masked = cap.capture_frame(f_sec2, false, true) && f_sec2.password_masked &&
                       !f_sec2.password_masks.empty() && center_is_black(f_sec2, f_sec2.password_masks.front());

    // 2. Dynamic secret_off -> MUST clear mask!
    write_cmd(cmd, "secret_off:2");
    for (int i = 0; i < 60 && read_bool(state, "secret"); ++i) Sleep(20);
    Sleep(50);
    CapturedFrame f_clr;
    bool sec_cleared = cap.capture_frame(f_clr, false, true) && !f_clr.password_masked && f_clr.password_masks.empty();

    // 3. Change the existing Edit on its own UI thread, then check the first capture after each transition.
    const HWND edit1 = GetDlgItem(hwnd, 201);
    const bool em_initial_verified = read_password_state(edit1).matches(0);
    write_cmd(cmd, "note_password_on:guard");
    const bool em_on_verified = wait_password_state(edit1, L'*').matches(L'*');
    CapturedFrame f_em;
    const bool em_masked = em_initial_verified && em_on_verified && cap.capture_frame(f_em, false, true) &&
                           f_em.password_masked && !f_em.password_masks.empty() &&
                           center_is_black(f_em, f_em.password_masks.front());
    write_cmd(cmd, "note_password_off:guard");
    const auto em_off = wait_password_state(edit1, 0);
    const bool em_off_verified = em_off.matches(0);
    CapturedFrame f_em_clr;
    const bool em_clear_captured = em_off_verified && cap.capture_frame(f_em_clr, false, true);
    const bool em_cleared = em_clear_captured && !f_em_clr.password_masked && f_em_clr.password_masks.empty();

    // 4. Title change invalidates chrome cache cleanly!
    SetWindowTextW(hwnd, L"Wingpin Renamed Title");
    CapturedFrame f_title;
    bool title_ok = cap.capture_frame(f_title, false, true);
    GetWindowRect(hwnd, &wr);
    bool title_ref_ok = capture_ref_pw_full(hwnd, w, h, ref);
    int title_nc_diff = 0;
    if (title_ref_ok && f_title.bgra.size() == ref.size()) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                if (x >= ox && x < ox + cw && y >= oy && y < oy + ch) continue;
                size_t i = (static_cast<size_t>(y) * w + x) * 4;
                int d = std::abs(int(f_title.bgra[i]) - int(ref[i])) + std::abs(int(f_title.bgra[i+1]) - int(ref[i+1])) +
                        std::abs(int(f_title.bgra[i+2]) - int(ref[i+2]));
                if (d > 2) title_nc_diff++;
            }
    } else title_nc_diff = -1;

    // 5. Window move refreshes mapping & chrome cleanly!
    write_cmd(cmd, "move:3");
    Sleep(120);
    CapturedFrame f_move;
    bool move_ok = cap.capture_frame(f_move, false, true) && f_move.win_x != wr.left;

    // 6. Verify forbidden provider descriptions are strictly rejected!
    bool desc_reject_ok = !uia_guard::is_builtin_uia_provider_desc("") &&
                          !uia_guard::is_builtin_uia_provider_desc("Chrome (unmanaged:chrome.dll)") &&
                          !uia_guard::is_builtin_uia_provider_desc("WPF (managed:UIAutomationProvider.dll)") &&
                          !uia_guard::is_builtin_uia_provider_desc("Foo (unmanaged:uiautomationcore.dll) (managed:x.dll)") &&
                          !uia_guard::is_builtin_uia_provider_desc("Foo (unmanaged:uiautomationcore.dll) (unmanaged:other.dll)") &&
                          uia_guard::is_builtin_uia_provider_desc(
                              "[pid:1,hwnd:0x2 Main:Nested [pid:3,hwnd:0x2 Annotation(parent link):Microsoft: Annotation Proxy (unmanaged:uiautomationcore.dll); Main:Microsoft: MSAA Proxy (unmanaged:uiautomationcore.dll)]; Nonclient:Microsoft: Non-Client Proxy (unmanaged:uiautomationcore.dll); Hwnd(parent link):Microsoft: HWND Proxy (unmanaged:uiautomationcore.dll)]");

    TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, 2000); CloseHandle(pi.hProcess);

    bool all_ok = ok_warm && hit_before && nc_diff == 0 && sec_masked && sec2_masked &&
                  sec_cleared && em_masked && em_cleared && title_ok && title_nc_diff == 0 &&
                  move_ok && desc_reject_ok;
    std::printf("{\"ok\":%s,\"warm\":%s,\"pure_win32\":%s,\"nc_diff\":%d,\"sec_masked\":%s,\"sec2_masked\":%s,"
                "\"sec_cleared\":%s,\"em_masked\":%s,\"em_cleared\":%s,\"title_ok\":%s,\"title_nc_diff\":%d,"
                "\"move_ok\":%s,\"desc_reject_ok\":%s,"
                "\"em_initial_verified\":%s,\"em_on_verified\":%s,\"em_off_verified\":%s,"
                "\"em_clear_captured\":%s,\"em_clear_password_style\":%s,"
                "\"em_clear_char_read\":%s,\"em_clear_has_password_char\":%s}\n",
                all_ok ? "true" : "false", ok_warm ? "true" : "false", hit_before ? "true" : "false", nc_diff,
                sec_masked ? "true" : "false", sec2_masked ? "true" : "false", sec_cleared ? "true" : "false",
                em_masked ? "true" : "false", em_cleared ? "true" : "false", title_ok ? "true" : "false",
                title_nc_diff, move_ok ? "true" : "false", desc_reject_ok ? "true" : "false",
                em_initial_verified ? "true" : "false", em_on_verified ? "true" : "false",
                em_off_verified ? "true" : "false", em_clear_captured ? "true" : "false",
                em_off.password_style ? "true" : "false", em_off.char_read ? "true" : "false",
                em_off.password_char ? "true" : "false");
    return all_ok ? 0 : 1;
}
