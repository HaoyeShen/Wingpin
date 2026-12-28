#pragma once
#ifdef _WIN32
#include <windows.h>
#include <windowsx.h>
#include <algorithm>
#include <string>

namespace wpin_inst_ui {

struct DialogState {
    std::wstring title;
    std::wstring body;
    bool yes_no = false;
    bool danger = false;
    bool zh = true;
    int width = 416;
    int height = 196;
    RECT ok_rc{};
    RECT cancel_rc{};
    POINT hover{-1, -1};
    int result = IDCANCEL;
    bool done = false;
    HFONT font_title = nullptr;
    HFONT font_body = nullptr;
    HFONT font_btn = nullptr;
};

inline void paint_dialog(HWND hwnd, HDC dc, DialogState& st) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    HBRUSH bg = CreateSolidBrush(RGB(13, 22, 38));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);

    HPEN border_pen = CreatePen(PS_SOLID, 1, RGB(46, 68, 102));
    HGDIOBJ old_pen = SelectObject(dc, border_pen);
    HGDIOBJ old_brush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    RoundRect(dc, 0, 0, w, h, 24, 24);

    // Accent dot
    HBRUSH dot_br = CreateSolidBrush(st.danger ? RGB(224, 79, 110) : RGB(38, 138, 242));
    SelectObject(dc, dot_br);
    SelectObject(dc, GetStockObject(NULL_PEN));
    Ellipse(dc, 20, 22, 31, 33);
    DeleteObject(dot_br);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(240, 246, 255));
    HGDIOBJ old_font = SelectObject(dc, st.font_title);
    RECT title_rc{40, 14, w - 20, 42};
    DrawTextW(dc, st.title.c_str(), -1, &title_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // Divider
    HPEN div_pen = CreatePen(PS_SOLID, 1, RGB(34, 51, 79));
    SelectObject(dc, div_pen);
    MoveToEx(dc, 18, 48, nullptr);
    LineTo(dc, w - 18, 48);
    DeleteObject(div_pen);

    // Body
    SelectObject(dc, st.font_body);
    SetTextColor(dc, RGB(194, 210, 232));
    RECT body_rc{22, 60, w - 22, h - 58};
    DrawTextW(dc, st.body.c_str(), -1, &body_rc, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

    auto draw_btn = [&](const RECT& r, const wchar_t* label, bool primary) {
        const bool hov = PtInRect(&r, st.hover) != FALSE;
        COLORREF fill = primary
            ? (st.danger ? (hov ? RGB(236, 92, 122) : RGB(214, 64, 96))
                         : (hov ? RGB(52, 152, 255) : RGB(24, 122, 226)))
            : (hov ? RGB(42, 58, 84) : RGB(30, 43, 66));
        COLORREF stroke = primary ? RGB(92, 178, 255) : RGB(62, 84, 118);
        HBRUSH b = CreateSolidBrush(fill);
        HPEN p = CreatePen(PS_SOLID, 1, stroke);
        SelectObject(dc, b);
        SelectObject(dc, p);
        RoundRect(dc, r.left, r.top, r.right, r.bottom, 14, 14);
        SelectObject(dc, st.font_btn);
        SetTextColor(dc, RGB(248, 251, 255));
        RECT tr = r;
        DrawTextW(dc, label, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        DeleteObject(b);
        DeleteObject(p);
    };

    const int btn_y = h - 46;
    const int btn_h = 30;
    if (st.yes_no) {
        st.cancel_rc = {w - 188, btn_y, w - 108, btn_y + btn_h};
        st.ok_rc = {w - 98, btn_y, w - 18, btn_y + btn_h};
        draw_btn(st.cancel_rc, st.zh ? L"否" : L"No", false);
        draw_btn(st.ok_rc, st.zh ? L"是" : L"Yes", true);
    } else {
        st.cancel_rc = {0, 0, 0, 0};
        st.ok_rc = {w - 102, btn_y, w - 18, btn_y + btn_h};
        draw_btn(st.ok_rc, st.zh ? L"知道了" : L"OK", true);
    }

    SelectObject(dc, old_font);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(border_pen);
}

inline LRESULT CALLBACK dialog_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<DialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            if (st) paint_dialog(hwnd, dc, *st);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (st) {
                st->hover = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (st) {
                POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                if (PtInRect(&st->ok_rc, pt)) {
                    st->result = st->yes_no ? IDYES : IDOK;
                    st->done = true;
                    return 0;
                }
                if (st->yes_no && PtInRect(&st->cancel_rc, pt)) {
                    st->result = IDNO;
                    st->done = true;
                    return 0;
                }
                if (pt.y <= 48) {
                    ReleaseCapture();
                    SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
                }
            }
            return 0;
        case WM_KEYDOWN:
            if (st) {
                if (wp == VK_RETURN) {
                    st->result = st->yes_no ? IDYES : IDOK;
                    st->done = true;
                    return 0;
                }
                if (wp == VK_ESCAPE) {
                    st->result = st->yes_no ? IDNO : IDOK;
                    st->done = true;
                    return 0;
                }
            }
            return 0;
        case WM_CLOSE:
            if (st) {
                st->result = st->yes_no ? IDNO : IDOK;
                st->done = true;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

inline int show_dialog(HWND owner, const wchar_t* title, const wchar_t* body, bool yes_no, bool danger, bool zh) {
    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = dialog_proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"WingpinInstallerDialog";
        RegisterClassW(&wc);
        registered = true;
    }
    DialogState st;
    st.title = title ? title : L"Wingpin";
    st.body = body ? body : L"";
    st.yes_no = yes_no;
    st.danger = danger;
    st.zh = zh;
    st.font_title = CreateFontW(-16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    st.font_body = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    st.font_btn = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");

    RECT area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    int x = (area.left + area.right - st.width) / 2;
    int y = (area.top + area.bottom - st.height) / 2;
    if (owner && IsWindowVisible(owner)) {
        RECT r{};
        if (GetWindowRect(owner, &r)) {
            x = (r.left + r.right - st.width) / 2;
            y = (r.top + r.bottom - st.height) / 2;
        }
    }

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"WingpinInstallerDialog",
                                st.title.c_str(), WS_POPUP, x, y, st.width, st.height, owner, nullptr, inst, nullptr);
    if (!hwnd) {
        DeleteObject(st.font_title); DeleteObject(st.font_body); DeleteObject(st.font_btn);
        return yes_no ? IDNO : IDOK;
    }
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));
    HRGN rgn = CreateRoundRectRgn(0, 0, st.width + 1, st.height + 1, 24, 24);
    SetWindowRgn(hwnd, rgn, TRUE);
    const bool reenable = owner && IsWindowEnabled(owner);
    if (reenable) EnableWindow(owner, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (reenable && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    DestroyWindow(hwnd);
    DeleteObject(st.font_title);
    DeleteObject(st.font_body);
    DeleteObject(st.font_btn);
    return st.result;
}

}  // namespace wpin_inst_ui
#endif
