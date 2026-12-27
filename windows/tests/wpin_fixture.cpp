#ifndef _WIN32
int main() { return 0; }
#else
#include <windows.h>
#include <shellapi.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr int kBtnStep1 = 101;
constexpr int kBtnStep2 = 102;
constexpr int kBtnStep3 = 103;
constexpr int kBtnReset = 104;
constexpr int kEditNote = 201;
constexpr int kEditSecret = 202;
constexpr int kTimerAnim = 1;

HWND g_status = nullptr;
HWND g_secret = nullptr;
int g_stage = 0;
int g_tick = 0;
bool g_show_secret = false;
std::wstring g_state_file;
std::wstring g_cmd_file;
std::string g_last_cmd;
double g_last_click_s = 0.0;

void write_snapshot(const std::wstring& path, const std::string& snapshot) {
    if (FILE* f = _wfopen(path.c_str(), L"wb")) {
        fwrite(snapshot.data(), 1, snapshot.size(), f);
        fclose(f);
    }
}

class StateWriter {
public:
    explicit StateWriter(std::wstring path)
        : path_(std::move(path)), worker_([this] { run(); }) {}

    ~StateWriter() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        worker_.join();
    }

    void submit(std::string snapshot) {
        {
            std::lock_guard lock(mutex_);
            pending_.push_back(std::move(snapshot));
        }
        wake_.notify_one();
    }

private:
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            wake_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
            if (pending_.empty()) return;
            std::string snapshot = std::move(pending_.front());
            pending_.pop_front();
            lock.unlock();
            write_snapshot(path_, snapshot);
            lock.lock();
        }
    }

    const std::wstring path_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<std::string> pending_;
    bool stopping_ = false;
    std::thread worker_;
};

std::optional<StateWriter> g_state_writer;

double now_s() {
    using clock = std::chrono::steady_clock;
    return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
}

struct PrintCall {
    double started_s;
    double finished_s;
    UINT message;
    unsigned flags;
    unsigned depth;
    int stage;
};

std::vector<PrintCall> g_print_calls;
unsigned g_print_depth = 0;
unsigned g_print_dropped = 0;

void write_print_trace() {
    if (g_print_calls.capacity() == 0) return;
    const auto path = g_state_file + L".print.csv";
    if (FILE* file = _wfopen(path.c_str(), L"wb")) {
        fputs("started_s,finished_s,message,flags,depth,stage,dropped\n", file);
        for (const auto& call : g_print_calls) {
            fprintf(file, "%.9f,%.9f,%u,%u,%u,%d,%u\n", call.started_s, call.finished_s,
                    call.message, call.flags, call.depth, call.stage, g_print_dropped);
        }
        fclose(file);
    }
}

void write_state(HWND hwnd) {
    if (g_state_file.empty()) return;
    RECT wr{};
    GetWindowRect(hwnd, &wr);
    const wchar_t* state_write_mode = g_state_writer ? L"async" : L"sync";
    wchar_t buf[512]{};
    swprintf(buf, std::size(buf),
             L"{\"pid\":%lu,\"hwnd\":%llu,\"stage\":%d,\"done\":%s,\"secret\":%s,\"last_click_s\":%.6f,"
             L"\"x\":%ld,\"y\":%ld,\"w\":%ld,\"h\":%ld,\"state_write_mode\":\"%s\"}\n",
             GetCurrentProcessId(), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(hwnd)),
             g_stage, (g_stage == 3 ? L"true" : L"false"), (g_show_secret ? L"true" : L"false"),
             g_last_click_s, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, state_write_mode);
    const int n = WideCharToMultiByte(CP_UTF8, 0, buf, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return;
    std::string snapshot(static_cast<size_t>(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, buf, -1, snapshot.data(), n, nullptr, nullptr) != n) {
        return;
    }
    snapshot.pop_back();
    if (g_state_writer) g_state_writer->submit(std::move(snapshot));
    else write_snapshot(g_state_file, snapshot);
}

void update_label() {
    if (!g_status) return;
    wchar_t text[128]{};
    if (g_stage == 3) swprintf(text, std::size(text), L"DONE 3/3");
    else swprintf(text, std::size(text), L"READY %d/3", g_stage);
    SetWindowTextW(g_status, text);
}

void apply_cmd(HWND hwnd, const std::string& cmd) {
    const auto sep = cmd.find(':');
    const std::string verb = sep == std::string::npos ? cmd : cmd.substr(0, sep);
    if (verb == "reset") {
        g_stage = 0;
        update_label();
        InvalidateRect(hwnd, nullptr, TRUE);
    } else if (verb == "secret_on") {
        g_show_secret = true;
        if (!g_secret) {
            g_secret = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"SyntheticSecret123",
                                       WS_CHILD | WS_VISIBLE | ES_PASSWORD | ES_AUTOHSCROLL,
                                       26, 210, 320, 32, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditSecret)),
                                       GetModuleHandleW(nullptr), nullptr);
        } else {
            ShowWindow(g_secret, SW_SHOW);
        }
    } else if (verb == "secret_off") {
        g_show_secret = false;
        if (g_secret) ShowWindow(g_secret, SW_HIDE);
    } else if (verb == "note_password_on" || verb == "note_password_off") {
        // The fixture's UI thread owns the Edit for this security test transition.
        if (const HWND note = GetDlgItem(hwnd, kEditNote)) {
            const WPARAM password_char = verb == "note_password_on" ? L'*' : 0;
            SendMessageW(note, EM_SETPASSWORDCHAR, password_char, 0);
        }
    } else if (verb == "move") {
        RECT r{};
        GetWindowRect(hwnd, &r);
        SetWindowPos(hwnd, nullptr, r.left + 80, r.top + 40, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    } else if (verb == "quit") {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return;
    }
    write_state(hwnd);
}

// One-shot race fixture. Toggle the real Edit after the first query has
// sampled its old state, before the capturer can finish its second scan.
WNDPROC original_edit_proc = nullptr;
LRESULT CALLBACK change_after_read(HWND edit, UINT msg, WPARAM wp, LPARAM lp) {
    const auto original = original_edit_proc;
    const auto result = CallWindowProcW(original, edit, msg, wp, lp);
    if (msg == EM_GETPASSWORDCHAR) {
        SetWindowLongPtrW(edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(original));
        SendMessageW(edit, EM_SETPASSWORDCHAR, L'*', 0);
    }
    return result;
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_APP + 201:  // Test-only password transition on the fixture's UI thread.
            if (wp == 2) {
                if (original_edit_proc) return 0;
                const auto edit = GetDlgItem(hwnd, kEditNote);
                original_edit_proc = reinterpret_cast<WNDPROC>(
                    SetWindowLongPtrW(edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(change_after_read)));
                return original_edit_proc ? 1 : 0;
            }
            SendDlgItemMessageW(hwnd, kEditNote, EM_SETPASSWORDCHAR, wp ? L'*' : 0, 0);
            return 1;
        case WM_PRINT:
        case WM_PRINTCLIENT: {
            if (g_print_calls.capacity() == 0) return DefWindowProcW(hwnd, msg, wp, lp);
            const auto depth = g_print_depth++;
            const int stage = g_stage;
            const auto started_s = now_s();
            const auto result = DefWindowProcW(hwnd, msg, wp, lp);
            const auto finished_s = now_s();
            --g_print_depth;
            if (g_print_calls.size() < g_print_calls.capacity()) {
                g_print_calls.push_back({started_s, finished_s, msg, static_cast<unsigned>(lp), depth, stage});
            } else {
                ++g_print_dropped;
            }
            return result;
        }
        case WM_CREATE: {
            g_status = CreateWindowW(L"STATIC", L"READY 0/3", WS_CHILD | WS_VISIBLE | SS_CENTER,
                                     26, 18, 420, 32, hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
            CreateWindowW(L"BUTTON", L"Step 1", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                          26, 66, 124, 42, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kBtnStep1)),
                          GetModuleHandleW(nullptr), nullptr);
            CreateWindowW(L"BUTTON", L"Step 2", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                          168, 66, 124, 42, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kBtnStep2)),
                          GetModuleHandleW(nullptr), nullptr);
            CreateWindowW(L"BUTTON", L"Step 3", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                          310, 66, 124, 42, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kBtnStep3)),
                          GetModuleHandleW(nullptr), nullptr);
            CreateWindowW(L"BUTTON", L"Reset", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                          310, 126, 124, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kBtnReset)),
                          GetModuleHandleW(nullptr), nullptr);
            CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                            26, 126, 266, 34, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditNote)),
                            GetModuleHandleW(nullptr), nullptr);
            SetTimer(hwnd, kTimerAnim, 33, nullptr);
            write_state(hwnd);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == kBtnStep1) {
                g_stage = 1;
                g_last_click_s = now_s();
            } else if (id == kBtnStep2 && g_stage >= 1) {
                g_stage = 2;
                g_last_click_s = now_s();
            } else if (id == kBtnStep3 && g_stage >= 2) {
                g_stage = 3;
                g_last_click_s = now_s();
            } else if (id == kBtnReset) {
                g_stage = 0;
                g_last_click_s = now_s();
            }
            update_label();
            InvalidateRect(hwnd, nullptr, FALSE);
            write_state(hwnd);
            return 0;
        }
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
            g_last_click_s = now_s();
            write_state(hwnd);
            return 0;
        case WM_TIMER: {
            ++g_tick;
            RECT bar{26, 174, 434, 198};
            InvalidateRect(hwnd, &bar, FALSE);
            if (!g_cmd_file.empty()) {
                FILE* f = _wfopen(g_cmd_file.c_str(), L"rb");
                if (f) {
                    char buf[256]{};
                    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
                    fclose(f);
                    std::string s(buf, n);
                    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
                    if (!s.empty() && s != g_last_cmd) {
                        g_last_cmd = s;
                        apply_cmd(hwnd, s);
                    }
                }
            }
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT cr{};
            GetClientRect(hwnd, &cr);
            HBRUSH bg = CreateSolidBrush(g_stage == 3 ? RGB(22, 101, 52) : g_stage == 2 ? RGB(30, 64, 175)
                                        : g_stage == 1 ? RGB(109, 40, 217) : RGB(15, 23, 42));
            FillRect(hdc, &cr, bg);
            DeleteObject(bg);

            // Moving animation bar for FPS / frame-freshness verification.
            RECT track{26, 174, 434, 198};
            HBRUSH trk = CreateSolidBrush(RGB(30, 41, 59));
            FillRect(hdc, &track, trk);
            DeleteObject(trk);
            const int x = 28 + ((g_tick * 7) % 372);
            RECT dot{x, 176, x + 32, 196};
            HBRUSH accent = CreateSolidBrush(g_stage == 3 ? RGB(74, 222, 128) : RGB(56, 189, 248));
            FillRect(hdc, &dot, accent);
            DeleteObject(accent);

            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdline, int) {
    // Use physical pixels for latency runs, independent of desktop scaling.
    const bool physical = wcsstr(cmdline, L"--latency-physical") != nullptr;
    if (physical) SetProcessDPIAware();
    wchar_t wide[2]{};
    const bool hd = physical && GetEnvironmentVariableW(L"WPIN_BENCH_720P", wide, 2) == 1 && wide[0] == L'1';
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i + 1 < argc; ++i) {
        if (wcscmp(argv[i], L"--state") == 0) g_state_file = argv[i + 1];
        if (wcscmp(argv[i], L"--cmd") == 0) g_cmd_file = argv[i + 1];
    }
    if (argv) LocalFree(argv);
    (void)cmdline;

    wchar_t print_trace[2]{};
    if (!g_state_file.empty() &&
        GetEnvironmentVariableW(L"WPIN_BENCH_FIXTURE_PRINT_TRACE", print_trace,
                                static_cast<DWORD>(std::size(print_trace))) == 1 &&
        print_trace[0] == L'1') {
        g_print_calls.reserve(2048);
    }

    wchar_t async_state[2]{};
    if (!g_state_file.empty() &&
        GetEnvironmentVariableW(L"WPIN_BENCH_FIXTURE_ASYNC_STATE", async_state,
                                static_cast<DWORD>(std::size(async_state))) == 1 &&
        async_state[0] == L'1') {
        g_state_writer.emplace(g_state_file);
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"WingpinIsolatedFixture";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"Wingpin Test Fixture",
                                WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX, 140, 120, hd ? 1280 : 480, hd ? 720 : 320,
                                nullptr, nullptr, inst, nullptr);
    if (!hwnd) return 1;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_state_writer.reset();
    write_print_trace();
    return 0;
}
#endif
