// Unified Wingpin-styled modal dialog and floating popup menu (replaces native MessageBoxW / TrackPopupMenu).

struct PopupMenuItem {
    UINT id = 0;
    std::string label;
    bool checked = false;
    bool enabled = true;
    bool separator = false;
};

namespace wpin_popup_detail {

inline float popup_scale(HMONITOR mon) {
    UINT dx = 96, dy = 96;
    if (mon && SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)))
        return std::max(0.5f, static_cast<float>(dx) / 96.0f);
    return 1.0f;
}

inline int popup_px(float v, float scale) {
    return std::max(1, static_cast<int>(std::lround(v * scale)));
}

inline int utf8_display_cols(std::string_view text) {
    int cols = 0;
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) { ++cols; ++i; }
        else if ((c & 0xE0) == 0xC0) { cols += 1; i += 2; }
        else if ((c & 0xF0) == 0xE0) { cols += 2; i += 3; }
        else { cols += 2; i += 4; }
    }
    return cols;
}

inline int estimate_wrapped_lines(std::string_view body, int cols_per_line) {
    int lines = 0;
    size_t pos = 0;
    while (pos <= body.size()) {
        const size_t nl = body.find('\n', pos);
        const std::string_view seg = (nl == std::string_view::npos) ? body.substr(pos) : body.substr(pos, nl - pos);
        const int cols = utf8_display_cols(seg);
        lines += std::max(1, (cols + cols_per_line - 1) / cols_per_line);
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return lines;
}

struct DialogCtx {
    AppState* app = nullptr;
    HWND hwnd = nullptr;
    Surface surf;
    float scale = 1.0f;
    std::string title;
    std::string body;
    bool confirm_cancel = false;
    bool danger = false;
    int width = 420;
    int height = 196;
    Point hover{-1, -1};
    Rect ok_rect{};
    Rect cancel_rect{};
    int result = IDCANCEL;
    bool done = false;
};

void render_dialog(DialogCtx& ctx) {
    if (!ctx.hwnd || !ctx.app) return;
    const auto p = dashboard_palette(ctx.app->dark_effective);
    const auto L = ctx.app->lang;
    const float w = static_cast<float>(ctx.width);
    const float h = static_cast<float>(ctx.height);
    CommandList cl;
    cl.settings_background({0, 0, w, h}, p.dark);
    cl.rect({0.5f, 0.5f, w - 1.0f, h - 1.0f}, 18.0f, Color::rgba(0, 0, 0, 0), 1.2f, p.cardBorder);

    // Header badge + title
    const Color accent = ctx.danger ? p.danger : p.accentPrimary;
    cl.circle(26.0f, 28.0f, 5.5f, accent);
    cl.text({40.0f, 14.0f, w - 58.0f, 28.0f}, ctx.title, 16.0f, p.textPrimary, 700, 0);
    cl.line({18.0f, 48.0f}, {w - 18.0f, 48.0f}, 1.0f, p.cardBorder);

    // Body text
    cl.text({22.0f, 58.0f, w - 44.0f, h - 118.0f}, ctx.body, 13.5f, p.textSecondary, 500, 0, true);

    // Footer buttons
    const float btn_y = h - 48.0f;
    const float btn_h = 32.0f;
    auto draw_btn = [&](Rect r, const char* label, bool primary, bool danger) {
        const bool hov = r.contains(ctx.hover.x, ctx.hover.y);
        const float rad = 10.0f;
        if (primary) {
            const Color top = danger ? Color::hex(p.dark ? 0xE04F6E : 0xD93657)
                                     : Color::hex(hov ? 0x268AF2 : 0x1072D8);
            const Color bot = danger ? Color::hex(p.dark ? 0xB52E4A : 0xAF2643)
                                     : Color::hex(0x095CB6);
            cl.gradient_rect(r, rad, top, bot, 0.8f, Color::rgba(1, 1, 1, hov ? 0.45f : 0.24f));
            cl.text(r, label, 13.0f, Color::rgba(1, 1, 1, 0.98f), 600, 1);
        } else {
            const Color fill = p.dark ? Color::hex(hov ? 0x283548 : 0x1E293B)
                                      : Color::hex(hov ? 0xE2E8F0 : 0xF1F5F9);
            const Color border = hov ? p.accentPrimary : p.cardBorder;
            cl.rect(r, rad, fill, 1.0f, border);
            cl.text(r, label, 13.0f, p.textPrimary, 550, 1);
        }
    };

    if (ctx.confirm_cancel) {
        ctx.cancel_rect = {w - 190.0f, btn_y, 80.0f, btn_h};
        ctx.ok_rect = {w - 100.0f, btn_y, 82.0f, btn_h};
        draw_btn(ctx.cancel_rect, tr(L, "取消", "Cancel"), false, false);
        draw_btn(ctx.ok_rect, tr(L, "确定", "Confirm"), true, ctx.danger);
    } else {
        ctx.cancel_rect = {0, 0, 0, 0};
        ctx.ok_rect = {w - 104.0f, btn_y, 86.0f, btn_h};
        draw_btn(ctx.ok_rect, tr(L, "知道了", "OK"), true, ctx.danger);
    }
    ctx.surf.render(cl, nullptr);
}

LRESULT CALLBACK dialog_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* ctx = reinterpret_cast<DialogCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            if (ctx) render_dialog(*ctx);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (ctx) {
                ctx->hover = {static_cast<float>(GET_X_LPARAM(lp)) / ctx->scale,
                              static_cast<float>(GET_Y_LPARAM(lp)) / ctx->scale};
                render_dialog(*ctx);
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (ctx) {
                const float x = static_cast<float>(GET_X_LPARAM(lp)) / ctx->scale;
                const float y = static_cast<float>(GET_Y_LPARAM(lp)) / ctx->scale;
                if (ctx->ok_rect.contains(x, y)) {
                    ctx->result = IDOK;
                    ctx->done = true;
                    return 0;
                }
                if (ctx->confirm_cancel && ctx->cancel_rect.contains(x, y)) {
                    ctx->result = IDCANCEL;
                    ctx->done = true;
                    return 0;
                }
                if (y <= 48.0f) {
                    ReleaseCapture();
                    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                }
            }
            return 0;
        case WM_KEYDOWN:
            if (ctx) {
                if (wp == VK_RETURN) {
                    ctx->result = IDOK;
                    ctx->done = true;
                    return 0;
                }
                if (wp == VK_ESCAPE) {
                    ctx->result = ctx->confirm_cancel ? IDCANCEL : IDOK;
                    ctx->done = true;
                    return 0;
                }
            }
            return 0;
        case WM_CLOSE:
            if (ctx) {
                ctx->result = ctx->confirm_cancel ? IDCANCEL : IDOK;
                ctx->done = true;
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

struct MenuCtx {
    AppState* app = nullptr;
    HWND hwnd = nullptr;
    Surface surf;
    float scale = 1.0f;
    std::vector<PopupMenuItem> items;
    std::vector<Rect> item_rects;
    int width = 224;
    int height = 40;
    Point hover{-1, -1};
    UINT choice = 0;
    bool done = false;
};

void render_menu(MenuCtx& ctx) {
    if (!ctx.hwnd || !ctx.app) return;
    const auto p = dashboard_palette(ctx.app->dark_effective);
    const float w = static_cast<float>(ctx.width);
    const float h = static_cast<float>(ctx.height);
    CommandList cl;
    cl.settings_background({0, 0, w, h}, p.dark);
    cl.rect({0.5f, 0.5f, w - 1.0f, h - 1.0f}, 14.0f, Color::rgba(0, 0, 0, 0), 1.1f, p.cardBorder);

    for (size_t i = 0; i < ctx.items.size() && i < ctx.item_rects.size(); ++i) {
        const auto& item = ctx.items[i];
        const Rect& r = ctx.item_rects[i];
        if (item.separator) {
            cl.line({r.x + 8.0f, r.y + r.h * 0.5f}, {r.x + r.w - 8.0f, r.y + r.h * 0.5f}, 1.0f, p.cardBorder);
            continue;
        }
        const bool hov = item.enabled && r.contains(ctx.hover.x, ctx.hover.y);
        if (hov) {
            cl.rect(r, 8.0f, p.dark ? Color::rgba(0.23f, 0.51f, 0.96f, 0.28f) : Color::rgba(0.15f, 0.39f, 0.92f, 0.14f),
                    0.8f, Color::rgba(p.accentPrimary.r, p.accentPrimary.g, p.accentPrimary.b, 0.45f));
        }
        if (item.checked) {
            cl.circle(r.x + 12.0f, r.y + r.h * 0.5f, 3.2f, p.accentPrimary);
        }
        Color ink = item.enabled ? p.textPrimary : p.textMuted;
        if (!item.enabled) ink.a *= 0.65f;
        cl.text({r.x + 22.0f, r.y, r.w - 30.0f, r.h}, item.label, 12.5f, ink, item.checked ? 650 : 500, 0, false, true);
    }
    ctx.surf.render(cl, nullptr);
}

LRESULT CALLBACK menu_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* ctx = reinterpret_cast<MenuCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            if (ctx) render_menu(*ctx);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (ctx) {
                ctx->hover = {static_cast<float>(GET_X_LPARAM(lp)) / ctx->scale,
                              static_cast<float>(GET_Y_LPARAM(lp)) / ctx->scale};
                render_menu(*ctx);
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (ctx) {
                const float x = static_cast<float>(GET_X_LPARAM(lp)) / ctx->scale;
                const float y = static_cast<float>(GET_Y_LPARAM(lp)) / ctx->scale;
                for (size_t i = 0; i < ctx->items.size() && i < ctx->item_rects.size(); ++i) {
                    if (!ctx->items[i].separator && ctx->items[i].enabled && ctx->item_rects[i].contains(x, y)) {
                        ctx->choice = ctx->items[i].id;
                        ctx->done = true;
                        return 0;
                    }
                }
                ctx->done = true;
            }
            return 0;
        case WM_KEYDOWN:
            if (ctx && wp == VK_ESCAPE) {
                ctx->done = true;
                return 0;
            }
            return 0;
        case WM_ACTIVATE:
            if (ctx && LOWORD(wp) == WA_INACTIVE) {
                ctx->done = true;
            }
            return 0;
        case WM_CLOSE:
            if (ctx) ctx->done = true;
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

}  // namespace wpin_popup_detail

int wpin_dialog(AppState& s, HWND owner, std::string_view title, std::string_view body,
                bool confirm_cancel, bool danger = false) {
    static bool registered = false;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = wpin_popup_detail::dialog_wnd_proc;
        wc.hInstance = inst;
        wc.lpszClassName = L"WingpinModalDialog";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        registered = true;
    }

    wpin_popup_detail::DialogCtx ctx;
    ctx.app = &s;
    ctx.title = std::string(title);
    ctx.body = std::string(body);
    ctx.confirm_cancel = confirm_cancel;
    ctx.danger = danger;

    HMONITOR mon = owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
                         : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    ctx.scale = wpin_popup_detail::popup_scale(mon);

    const int body_cols = wpin_popup_detail::utf8_display_cols(body);
    ctx.width = body_cols > 140 ? 450 : 416;
    const int cols_per_line = (ctx.width - 44) / 7;
    const int lines = std::clamp(wpin_popup_detail::estimate_wrapped_lines(body, cols_per_line), 2, 12);
    ctx.height = std::clamp(138 + lines * 22, 188, 390);
    const int pw = wpin_popup_detail::popup_px(static_cast<float>(ctx.width), ctx.scale);
    const int ph = wpin_popup_detail::popup_px(static_cast<float>(ctx.height), ctx.scale);

    RECT area{};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) area = mi.rcWork;
    else SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);

    const int pad = wpin_popup_detail::popup_px(12.0f, ctx.scale);
    int x = (area.left + area.right - pw) / 2;
    int y = (area.top + area.bottom - ph) / 2;
    if (owner && IsWindowVisible(owner)) {
        RECT r{};
        if (GetWindowRect(owner, &r)) {
            x = std::clamp<int>((r.left + r.right - pw) / 2, area.left + pad, std::max<int>(area.left + pad, area.right - pw - pad));
            y = std::clamp<int>((r.top + r.bottom - ph) / 2, area.top + pad, std::max<int>(area.top + pad, area.bottom - ph - pad));
        }
    }

    ctx.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"WingpinModalDialog",
                               ecu::win::wide(ctx.title).c_str(), WS_POPUP,
                               x, y, pw, ph, owner, nullptr, inst, nullptr);
    if (!ctx.hwnd) return confirm_cancel ? IDCANCEL : IDOK;

    SetWindowLongPtrW(ctx.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ctx));
    protect_window(ctx.hwnd);
    const int rad = wpin_popup_detail::popup_px(18.0f, ctx.scale) * 2;
    HRGN rgn = CreateRoundRectRgn(0, 0, pw + 1, ph + 1, rad, rad);
    if (rgn && !SetWindowRgn(ctx.hwnd, rgn, TRUE)) DeleteObject(rgn);
    ctx.surf.set_window_dpi_scale(ctx.scale);
    ctx.surf.init(ctx.hwnd, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), false, false, false);
    wpin_popup_detail::render_dialog(ctx);

    const bool reenable_owner = owner && IsWindowEnabled(owner);
    if (reenable_owner) EnableWindow(owner, FALSE);
    ShowWindow(ctx.hwnd, SW_SHOW);
    SetForegroundWindow(ctx.hwnd);
    SetFocus(ctx.hwnd);

    MSG msg{};
    while (!ctx.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (reenable_owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    DestroyWindow(ctx.hwnd);
    return ctx.result;
}

UINT wpin_popup_menu(AppState& s, HWND owner, POINT screen_pt, const std::vector<PopupMenuItem>& items) {
    if (items.empty()) return 0;
    static bool registered = false;
    const HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = wpin_popup_detail::menu_wnd_proc;
        wc.hInstance = inst;
        wc.lpszClassName = L"WingpinPopupMenu";
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassW(&wc);
        registered = true;
    }

    wpin_popup_detail::MenuCtx ctx;
    ctx.app = &s;
    ctx.items = items;

    HMONITOR mon = MonitorFromPoint(screen_pt, MONITOR_DEFAULTTONEAREST);
    ctx.scale = wpin_popup_detail::popup_scale(mon);

    int max_cols = 18;
    float y = 8.0f;
    for (const auto& item : items) {
        if (item.separator) {
            ctx.item_rects.push_back({8.0f, y, 0.0f, 9.0f});
            y += 9.0f;
        } else {
            max_cols = std::max(max_cols, wpin_popup_detail::utf8_display_cols(item.label));
            ctx.item_rects.push_back({6.0f, y, 0.0f, 30.0f});
            y += 30.0f;
        }
    }
    ctx.width = std::clamp(58 + max_cols * 8, 220, 360);
    ctx.height = static_cast<int>(std::ceil(y + 8.0f));
    for (size_t i = 0; i < ctx.item_rects.size(); ++i) {
        ctx.item_rects[i].w = static_cast<float>(ctx.width) - ctx.item_rects[i].x * 2.0f;
    }
    const int pw = wpin_popup_detail::popup_px(static_cast<float>(ctx.width), ctx.scale);
    const int ph = wpin_popup_detail::popup_px(static_cast<float>(ctx.height), ctx.scale);

    RECT area{};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) area = mi.rcWork;
    else SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);

    const int pad = wpin_popup_detail::popup_px(8.0f, ctx.scale);
    const int x = std::clamp<int>(screen_pt.x, area.left + pad, std::max<int>(area.left + pad, area.right - pw - pad));
    int py = screen_pt.y;
    if (py + ph > area.bottom - pad) py = screen_pt.y - ph;
    py = std::clamp<int>(py, area.top + pad, std::max<int>(area.top + pad, area.bottom - ph - pad));

    ctx.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"WingpinPopupMenu", L"",
                               WS_POPUP, x, py, pw, ph, owner, nullptr, inst, nullptr);
    if (!ctx.hwnd) return 0;

    SetWindowLongPtrW(ctx.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&ctx));
    protect_window(ctx.hwnd);
    const int rad = wpin_popup_detail::popup_px(14.0f, ctx.scale) * 2;
    HRGN rgn = CreateRoundRectRgn(0, 0, pw + 1, ph + 1, rad, rad);
    if (rgn && !SetWindowRgn(ctx.hwnd, rgn, TRUE)) DeleteObject(rgn);
    ctx.surf.set_window_dpi_scale(ctx.scale);
    ctx.surf.init(ctx.hwnd, static_cast<uint32_t>(pw), static_cast<uint32_t>(ph), false, false, false);
    wpin_popup_detail::render_menu(ctx);

    ShowWindow(ctx.hwnd, SW_SHOW);
    SetForegroundWindow(ctx.hwnd);
    SetFocus(ctx.hwnd);

    MSG msg{};
    while (!ctx.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DestroyWindow(ctx.hwnd);
    return ctx.choice;
}
