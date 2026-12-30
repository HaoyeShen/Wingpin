#include "wpin_session.hpp"
#include "wpin_capture_apartment.hpp"
#include "wpin_display_capture.hpp"
#include "wpin_live_audio.hpp"
#include "ecu_commands.hpp"
#include "ecu_fast.hpp"
#include "ecu_planner.hpp"
#ifdef WPIN_HAS_RTC
#include "wpin_visual_media.hpp"
#endif

#include "ecu_crypto.hpp"
#include "ecu_json.hpp"
#include "ecu_win.hpp"
#include "ecu_ws.hpp"

#ifdef _WIN32

#include <winsock2.h>
#include <ws2tcpip.h>
#include <timeapi.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <cstring>
#include <filesystem>
#include <cmath>
#include <utility>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <tuple>

namespace fs = std::filesystem;

namespace wpin::client {
namespace {

// Scope the timer request to the live single-window capture worker. Do not
// change process-wide power policy or request a sub-millisecond system timer.
bool use_window_tuning() {
    wchar_t value[2]{};
    return !(GetEnvironmentVariableW(L"WPIN_R28_WINDOW_TIMING", value, 2) == 1 && value[0] == L'1');
}

class WindowTimer {
public:
    explicit WindowTimer(bool enabled) : active_(enabled && timeBeginPeriod(1) == TIMERR_NOERROR) {}
    WindowTimer(const WindowTimer&) = delete;
    WindowTimer& operator=(const WindowTimer&) = delete;
    ~WindowTimer() { if (active_) timeEndPeriod(1); }
private:
    bool active_;
};

double steady_s(std::chrono::steady_clock::time_point at = std::chrono::steady_clock::now()) {
    return std::chrono::duration<double>(at.time_since_epoch()).count();
}

void append_be64(std::string& out, uint64_t v) {
    for (int i = 7; i >= 0; --i) out.push_back(static_cast<char>((v >> (i * 8)) & 0xFF));
}

void append_be32(std::string& out, uint32_t v) {
    for (int i = 3; i >= 0; --i) out.push_back(static_cast<char>((v >> (i * 8)) & 0xFF));
}

void append_be_double(std::string& out, double d) {
    uint64_t u = 0;
    std::memcpy(&u, &d, sizeof(u));
    append_be64(out, u);
}

std::string child_endpoint(HANDLE child, int port) {
    if (!child || port < 1 || port > 65535) return {};
    FILETIME birth{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(child, &birth, &exit, &kernel, &user)) return {};
    const DWORD pid = GetProcessId(child);
    const auto started = (static_cast<uint64_t>(birth.dwHighDateTime) << 32) | birth.dwLowDateTime;
    if (!pid || !started) return {};
    return std::to_string(port) + " " + std::to_string(pid) + " " + std::to_string(started);
}

bool has_start_receipt(const fs::path& path) {
    ecu::win::Handle file(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    return file && GetFileInformationByHandle(file.h, &info) && info.nNumberOfLinks == 1 &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
        info.nFileSizeLow == 0 && info.nFileSizeHigh == 0 && ecu::win::current_user_only(file.h);
}

std::string encode_client_ws(ecu::ws::Opcode op, std::string_view payload) {
    std::string out;
    out.push_back(static_cast<char>(0x80 | static_cast<uint8_t>(op)));
    const size_t n = payload.size();
    if (n < 126) {
        out.push_back(static_cast<char>(0x80 | n));
    } else if (n <= 0xFFFF) {
        out.push_back(static_cast<char>(0x80 | 126));
        out.push_back(static_cast<char>((n >> 8) & 0xFF));
        out.push_back(static_cast<char>(n & 0xFF));
    } else {
        out.push_back(static_cast<char>(0x80 | 127));
        append_be64(out, static_cast<uint64_t>(n));
    }
    const std::string mask_hex = ecu::crypto::random_hex(4);
    uint8_t mask[4] = {0x37, 0xFA, 0x21, 0x3D};
    for (int i = 0; i < 4 && (i * 2 + 1) < static_cast<int>(mask_hex.size()); ++i) {
        mask[i] = static_cast<uint8_t>(std::strtoul(mask_hex.substr(i * 2, 2).c_str(), nullptr, 16));
    }
    out.append(reinterpret_cast<const char*>(mask), 4);
    for (size_t i = 0; i < n; ++i) {
        out.push_back(static_cast<char>(static_cast<uint8_t>(payload[i]) ^ mask[i & 3]));
    }
    return out;
}

InputMode parse_mode(const std::string& m) {
    if (m == "dry-run") return InputMode::DryRun;
    if (m == "auto") return InputMode::Auto;
    if (m == "drive") return InputMode::Drive;
    if (m == "guide") return InputMode::Guide;
    return InputMode::Background;
}

ecu::json::Value control_to_json(const NativeControl& c) {
    ecu::json::Value o = ecu::json::Value::object();
    o["n"] = c.n;
    o["id"] = c.id;
    o["role"] = c.role;
    o["title"] = c.title;
    o["enabled"] = c.enabled;
    o["x"] = c.x;
    o["y"] = c.y;
    o["w"] = c.w;
    o["h"] = c.h;
    return o;
}

}  // namespace

struct ClientSession::Impl {
    ClientSession* owner = nullptr;
    mutable std::mutex mu;
    std::mutex send_mu;
    SessionConfig cfg;
    HWND target = nullptr;
    DWORD target_pid = 0;
    HWND input_window = nullptr;
    DWORD input_pid = 0;
    HMONITOR display = nullptr;
    RECT display_bounds{};
    std::wstring display_device;
    std::string target_app;
    HANDLE hub_proc = nullptr;
    int hub_port = 0;
    SOCKET ws = INVALID_SOCKET;
    std::atomic_bool running{false};
    std::atomic_bool connected{false};
    std::atomic_bool paused{false};
    std::atomic_bool pending_forced_frame{false};
    std::atomic_bool stop_pending{false};
    std::atomic_bool display_frame_held{true};
    int transient_hold_streak = 0;
    std::chrono::steady_clock::time_point transient_hold_since{};
    uint64_t display_capture_attempts = 0;
    uint64_t display_capture_completions = 0;
    std::string display_capture_last_transient;
    std::string hold_reason;
    std::string status = "未连接";
    uint32_t last_seq = 0;
    uint32_t rejected_encoded_seq_for_test = 0;
    bool edge_before_verify = false;
    std::function<void(uint32_t)> frame_edge;
    void notify_frame_edge_for_test(uint32_t seq, bool before_verify) {
        if (!cfg.record_frame_backend_for_test) return;
        std::function<void(uint32_t)> callback;
        {
            std::lock_guard lock(mu);
            // The normal transition needs an empty pipeline. The deliberate race
            // is injected after encoding and before validating this specific frame.
            if (!frame_edge || edge_before_verify != before_verify || (!before_verify && last_seq != seq)) return;
            callback = std::exchange(frame_edge, {});
        }
        callback(seq);
    }
    int last_w = 0, last_h = 0;
    double last_capture_ms = 0.0;
    double last_action_ms = 0.0;
    std::string capture_backend = "PrintWindow";
    const bool lease_enabled = ecu::win::environment("WPIN_DIRECT_DIB") != "0";
    const bool lab_bg_dib = ecu::win::environment("WPIN_LAB_BG_DIB") != "0";
    const bool lab_bg_timer = ecu::win::environment("WPIN_LAB_BG_TIMER") != "0";
    std::shared_ptr<const uint8_t> preview_dib;
    std::vector<uint8_t> preview_bgra;
    struct FrameMapping {
        uint32_t seq;
        int width, height;
        RECT bounds;
        double captured_at;
        std::vector<MaskRect> masks;
        std::vector<DisplayWindowIdentity> windows;
        std::optional<FrameDiagnostics> diagnostics;
    };
    std::deque<FrameMapping> sent_frames;

    bool live_allowed = false;
    struct LiveRun {
        uint64_t generation = 0;
        std::string id;
        LiveOptions options;
        bool pending = false;
        bool on = false;
        bool flush_output = false;
    };
    std::optional<LiveRun> live;
    std::string live_note;
    std::string live_transcript;
    uint64_t live_reply_audio_frames = 0;
    std::deque<std::string> live_audio_in;
    uint64_t live_serial = 0;
    LiveAudio live_audio;
    uint64_t live_devices = 0;
    ULONGLONG live_begin = 0, live_last_image = 0;
    ULONGLONG live_send_wait = 0;
    std::string live_sent_id;
    enum class FrameRequest { none, immediate, after_posted_input };
    std::mutex capture_wait_mu;
    std::condition_variable capture_wake;
    FrameRequest frame_request = FrameRequest::none; // Guarded by capture_wait_mu while running.
    // Schedule diagnostics and the experimental deadline are guarded by capture_wait_mu.
    double forced_requested_s = 0.0;
    double prior_capture_started_s = 0.0;
    double prior_capture_finished_s = 0.0;
    bool prior_capture_periodic = false;

    SingleWindowCapturer capturer;
    SingleDisplayCapturer display_capturer;
    WindowExecutor executor;
    InputArbiter arbiter;
    ControlSnapshot last_controls;

    std::thread rx_thread;
    std::thread cap_thread;

    bool send_raw(ecu::ws::Opcode op, std::string_view payload) {
        std::lock_guard lock(send_mu);
        if (ws == INVALID_SOCKET) return false;
        const auto wire = encode_client_ws(op, payload);
        if (ecu::ws::send_all(ws, wire)) return true;
        // A partial WebSocket write leaves this stream unusable.
        shutdown(ws, SD_BOTH);
        return false;
    }

    bool send_env(const std::string& type, ecu::json::Value data) {
        ecu::json::Value env = ecu::json::Value::object();
        env["type"] = type;
        env["id"] = "cli_" + ecu::crypto::random_hex(8);
        env["ts"] = steady_s();
        env["data"] = std::move(data);
        return send_raw(ecu::ws::Opcode::Text, ecu::json::dump(env));
    }

    bool spawn_hub(std::string& err) {
        const fs::path hub_exe = ecu::win::executable_dir() / L"ecu-hub.exe";
        if (!fs::exists(hub_exe)) {
            err = "未找到 ecu-hub.exe";
            return false;
        }
        const fs::path marker = ecu::win::app_dir() / L"app-endpoint";
        const auto ready = marker.parent_path() / (L"ready-" + ecu::win::wide(ecu::crypto::random_hex(12)));
        std::wstring cmd = L"\"" + hub_exe.native() + L"\" serve --host 127.0.0.1 --port " +
                           std::to_wstring(cfg.port) + L" --ready-file \"" + ready.native() + L"\"";
        if (cfg.drive_allowed && (cfg.mode == "drive" || cfg.mode == "auto")) cmd += L" --drive-allowed";
        if (display) cmd += L" --display-allowed";
        if (!cfg.provider.empty()) {
            if (cfg.provider.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_:/.") !=
                std::string::npos) {
                err = "模型名称包含不支持的字符";
                return false;
            }
            cmd += L" --app-provider " + ecu::win::wide(cfg.provider);
        }
        // Pass owner token exclusively via environment (never command line).
        constexpr std::wstring_view token_key = L"EX_C_USE_OWNER_TOKEN=";
        std::vector<std::wstring> entries;
        wchar_t* const inherited = GetEnvironmentStringsW();
        if (!inherited) { err = "读取子进程环境失败"; return false; }
        for (const wchar_t* next = inherited; *next; next += wcslen(next) + 1) {
            const std::wstring_view value(next);
            if (value.size() >= token_key.size() &&
                CompareStringOrdinal(value.data(), static_cast<int>(token_key.size()),
                                     token_key.data(), static_cast<int>(token_key.size()), TRUE) == CSTR_EQUAL)
                continue;
            entries.emplace_back(value);
        }
        FreeEnvironmentStringsW(inherited);
        entries.emplace_back(std::wstring(token_key) + ecu::win::wide(cfg.owner_token));
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
        });
        std::vector<wchar_t> env;
        for (const auto& entry : entries) {
            env.insert(env.end(), entry.begin(), entry.end());
            env.push_back(L'\0');
        }
        env.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
        cmd_mut.push_back(L'\0');
        const BOOL ok = CreateProcessW(hub_exe.c_str(), cmd_mut.data(), nullptr, nullptr, FALSE,
                                       CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env.data(), nullptr, &si, &pi);
        if (!ok) {
            err = "启动 ecu-hub.exe 失败";
            return false;
        }
        CloseHandle(pi.hThread);
        hub_proc = pi.hProcess;

        // An instance-specific receipt is written only after the endpoint is published.
        std::error_code remove_error;
        for (int i = 0; i < 375; ++i) {
            if (WaitForSingleObject(hub_proc, 0) == WAIT_OBJECT_0) break;
            if (has_start_receipt(ready)) {
                fs::remove(ready, remove_error);
                if (auto txt = ecu::win::read_private(marker, 256, false); txt && !txt->empty()) {
                    std::istringstream input(*txt);
                    int port = 0;
                    if ((input >> port) && port > 0 && port <= 65535 &&
                        (cfg.port == 0 || cfg.port == port) && *txt == child_endpoint(hub_proc, port)) {
                        hub_port = port;
                        return true;
                    }
                }
                break;
            }
            Sleep(8);
        }
        fs::remove(ready, remove_error);
        err = "等待 ecu-hub 监听端口超时";
        return false;
    }

    bool connect_ws(std::string& err) {
        if (!ecu::win::winsock()) {
            err = "Winsock 初始化失败";
            return false;
        }
        SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
        if (s == INVALID_SOCKET) {
            err = "创建 Socket 失败";
            return false;
        }
        int nodelay = 1;
        const DWORD send_timeout_ms = 250;
        const DWORD handshake_timeout_ms = 2000;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        if (setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&send_timeout_ms),
                       sizeof(send_timeout_ms)) != 0 ||
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&handshake_timeout_ms),
                       sizeof(handshake_timeout_ms)) != 0) {
            closesocket(s);
            err = "无法设定本机会话的超时。";
            return false;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<u_short>(hub_port));
        if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            closesocket(s);
            err = "连接本地 ecu-hub WebSocket 失败";
            return false;
        }

        const std::string key = "dGhlIHNhbXBsZSBub25jZQ==";
        std::ostringstream req;
        req << "GET /v1/session HTTP/1.1\r\n"
            << "Host: 127.0.0.1:" << hub_port << "\r\n"
            << "Upgrade: websocket\r\n"
            << "Connection: Upgrade\r\n"
            << "Sec-WebSocket-Key: " << key << "\r\n"
            << "Sec-WebSocket-Version: 13\r\n\r\n";
        const std::string req_s = req.str();
        if (!ecu::ws::send_all(s, req_s)) {
            closesocket(s);
            err = "发送 WebSocket 握手失败";
            return false;
        }
        std::string resp;
        char buf[2048];
        size_t hdr_end = std::string::npos;
        while ((hdr_end = resp.find("\r\n\r\n")) == std::string::npos) {
            const int n = recv(s, buf, sizeof(buf), 0);
            if (n <= 0) {
                closesocket(s);
                err = "WebSocket 握手响应中断";
                return false;
            }
            resp.append(buf, static_cast<size_t>(n));
            if (resp.size() > 16384) {
                closesocket(s);
                err = "WebSocket 响应头过长";
                return false;
            }
        }
        if (resp.find("101 ") == std::string::npos) {
            closesocket(s);
            err = "ecu-hub 拒绝了 WebSocket 升级";
            return false;
        }
        ws = s;

        const std::string nonce = ecu::crypto::random_hex(24);
        const std::string proof = ecu::crypto::hmac_sha256_hex(cfg.owner_token, "ex_c_use owner app\n" + nonce);
        ecu::json::Value data = ecu::json::Value::object();
        const std::string mode_wire = (cfg.mode == "auto") ? "background" : cfg.mode;
        data["mode"] = mode_wire;
        ecu::json::Value modes = ecu::json::Value::array();
        modes.as_array().push_back("dry-run");
        if (!display) modes.as_array().push_back("background");
        modes.as_array().push_back("drive");
        modes.as_array().push_back("guide");
        data["modes"] = std::move(modes);
        data["capture"] = display ? "screen" : "app";
        data["platform"] = "windows";
        if (!display) data["target_app"] = target_app;
        data["drive_consent"] = (cfg.drive_allowed && (cfg.mode == "auto" || cfg.mode == "drive"));
        data["confirmations"] = cfg.confirmations;
        data["max_consecutive_refusals"] = cfg.max_refusals;
        ecu::json::Value caps = ecu::json::Value::array();
        if (!display) caps.as_array().push_back("native.accessibility");
        if (cfg.mode == "auto") caps.as_array().push_back("input.auto");
        data["capabilities"] = std::move(caps);
        data["owner_nonce"] = nonce;
        data["owner_proof"] = proof;
        return send_env("session.create", std::move(data));
    }

    void request_frame(FrameRequest request = FrameRequest::immediate) {
        std::lock_guard lock(capture_wait_mu);
        if (request == FrameRequest::after_posted_input && (paused.load() || arbiter.is_stopped())) return;
        pending_forced_frame.store(true);
        if (cfg.record_frame_backend_for_test && !display && (frame_request == FrameRequest::none ||
            (frame_request != FrameRequest::after_posted_input && request == FrameRequest::after_posted_input)))
            forced_requested_s = steady_s();
        if (frame_request != FrameRequest::after_posted_input) frame_request = request;
        capture_wake.notify_one();
    }

    const char* display_hold_reason() const {
        MONITORINFOEXW details{};
        details.cbSize = sizeof(details);
        if (!GetMonitorInfoW(display, reinterpret_cast<MONITORINFO*>(&details)) ||
            display_device != details.szDevice || !EqualRect(&display_bounds, &details.rcMonitor))
            return "display_geometry_unavailable";
        return display_capturer.authorized_desktop_failure();
    }

    bool target_is_available() const {
        if (display) return !display_hold_reason();
        DWORD pid = 0;
        return target && GetWindowThreadProcessId(target, &pid) && pid == target_pid &&
               IsWindowVisible(target) && !IsIconic(target);
    }

    void revoke_live_locked(std::string reason = {}) {
        if (live) live_audio.revoke();
        live.reset();
        live_audio_in.clear();
        if (!reason.empty()) live_note = std::move(reason);
    }

    void handle_live_event(std::string_view type, const ecu::json::Value& data) {
        const auto text = [&](const char* key) {
            const auto* field = data.get(key);
            return field ? field->as_string_or("") : std::string{};
        };
        std::lock_guard lock(mu);
        if (!live || paused.load() || !hold_reason.empty() || text("live_id") != live->id) return;
        if (type == "live.state") {
            const auto* on = data.get("on");
            const auto* rate = data.get("audio_rate");
            const auto* kind = data.get("audio_kind");
            if (on && on->as_bool() && rate && rate->as_int() == live_wire_rate && kind && kind->as_int() == 4) {
                live->on = true;
                live->pending = false;
                live_note.clear();
            } else {
                const auto error = text("error");
                revoke_live_locked(error.empty() ? "实时协作已结束。" : error);
            }
        } else if (type == "live.transcript" && live->on && text("role") == "agent") {
            const auto part = text("text");
            const auto* final = data.get("final");
            if (final && final->as_bool()) live_transcript = part;
            else if (live_transcript.size() + part.size() <= 8192) live_transcript += part;
        } else if (type == "live.activity" && live->on) {
            if (const auto* interrupted = data.get("interrupted"); interrupted && interrupted->as_bool()) {
                live_audio_in.clear();
                live->flush_output = true;
                live_transcript.clear();
            }
        }
        capture_wake.notify_one();
    }

    void queue_live_voice(std::string_view payload) {
        std::lock_guard lock(mu);
        if (!live || !live->on || !live->options.speak || paused.load() || !hold_reason.empty() ||
            payload.size() < 15 || payload.size() > 96013 || static_cast<uint8_t>(payload.front()) != 3) return;
        ++live_reply_audio_frames;
        if (live_audio_in.size() == 8) live_audio_in.pop_front();
        live_audio_in.emplace_back(payload);
        capture_wake.notify_one();
    }

    void service_live() {
        std::optional<LiveRun> requested;
        std::deque<std::string> output;
        {
            std::lock_guard lock(mu);
            if (!running.load() || !connected.load() || paused.load() || !hold_reason.empty() || !target_is_available())
                revoke_live_locked();
            requested = live;
            if (live) live->flush_output = false;
            output.swap(live_audio_in);
        }
        if (!requested || live_devices != requested->generation) {
            if (live_devices) live_audio.stop();
            live_devices = 0;
            if (!live_sent_id.empty()) {
                auto stop = ecu::json::Value::object();
                stop["live_id"] = std::exchange(live_sent_id, "");
                if (connected.load()) send_env("live.stop", std::move(stop));
            }
            if (!requested) return;
            live_devices = requested->generation;
            live_begin = GetTickCount64();
            live_send_wait = 0;
            std::lock_guard lock(mu);
            if (!live || live->generation != live_devices || paused.load() || !target_is_available()) return;
            if (requested->options.provider != "fake:loopback")
                live_audio.start_microphone(requested->options.microphone, live_devices);
        }
        const auto now = GetTickCount64();
        const bool fixture = requested->options.provider == "fake:loopback";
        const auto mic = live_audio.microphone_status().state;
        if (!fixture && (mic == LiveAudioState::NoDevice || mic == LiveAudioState::Failed ||
                         (mic != LiveAudioState::Running && now - live_begin > 5000))) {
            std::lock_guard lock(mu);
            if (live && live->generation == live_devices) revoke_live_locked("麦克风不可用。");
            return;
        }
        if (live_sent_id.empty() && (fixture || mic == LiveAudioState::Running)) {
            std::lock_guard lock(mu);
            if (!live || live->generation != live_devices || paused.load() || !hold_reason.empty()) return;
            auto start = ecu::json::Value::object();
            start["provider"] = requested->options.provider;
            start["speak"] = requested->options.speak;
            start["allow_control"] = requested->options.allow_control;
            start["live_id"] = requested->id;
            if (!send_env("live.start", std::move(start))) {
                revoke_live_locked("无法连接实时协作服务。");
                return;
            }
            live_sent_id = requested->id;
            live_send_wait = now;
        } else if (!requested->on && live_send_wait && now - live_send_wait > 23000) {
            std::lock_guard lock(mu);
            if (live && live->generation == live_devices) revoke_live_locked("实时协作连接超时。");
            return;
        }

        if (requested->flush_output) live_audio.stop_model_playback();
        if (requested->on && requested->options.speak && !fixture) {
            std::lock_guard lock(mu);
            if (live && live->generation == live_devices && !paused.load() && hold_reason.empty() && target_is_available()) {
                if (live_audio.playback_status().state == LiveAudioState::Stopped)
                    live_audio.start_model_playback(live_devices);
                if (!requested->flush_output) {
                    for (const auto& packet : output) live_audio.queue_model_frame(live_devices, packet);
                }
            }
        }
        for (int count = 0; count < 4; ++count) {
            std::string packet;
            if (!live_audio.try_read_microphone(live_devices, packet)) break;
            if (!requested->on) continue;
            std::lock_guard lock(mu);
            if (!live || !live->on || live->generation != live_devices || paused.load() ||
                !hold_reason.empty() || !target_is_available()) break;
            if (!send_raw(ecu::ws::Opcode::Binary, packet)) {
                revoke_live_locked("实时协作音频连接已断开。");
                break;
            }
        }
    }

#ifdef WPIN_HAS_RTC
#include "wpin_visual_session.inc"
#endif

    enum class FrameResult { unavailable, unchanged, changed };

    FrameResult push_frame(bool force, HRESULT capture_apartment, const CaptureScheduleTrace& schedule) {
        if (!running.load() || !connected.load() || paused.load()) return FrameResult::unavailable;
        const auto t0 = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(mu);
            if (display) {
                display_capturer.set_max_edge(cfg.max_edge);
                display_capturer.set_jpeg_quality(cfg.jpeg_quality);
            } else {
                capturer.set_max_edge(cfg.max_edge);
                capturer.set_jpeg_quality(cfg.jpeg_quality);
                static const bool density = ecu::win::environment("WPIN_LAB_DENSITY") == "1";
                capturer.set_live_density(density && live && live->on);
            }
        }
        bool realtime = false, bypass = false;
#ifdef WPIN_HAS_RTC
        {
            std::lock_guard lock(mu);
            realtime = !visual_epoch.empty();
            bypass = realtime && direct_visual;
            if (realtime && visual_epoch != visual_worker_epoch) return FrameResult::unavailable;
        }
#endif
        CapturedFrame f;
        bool ok = false;
        const bool measure_display = display && cfg.record_frame_backend_for_test;
        if (measure_display) {
            std::lock_guard lock(mu);
            ++display_capture_attempts;
        }
        if (FAILED(capture_apartment)) {
            f.hold_reason = "capture_com_mta_unavailable";
        } else if (display) {
            const auto* before = display_hold_reason();
            if (before) {
                f.hold_reason = before;
                display_capturer.release_capture_resources();
            } else if (display_capturer.capture_frame(f, true, true, measure_display)) {
                const auto* after = display_hold_reason();
                if (after) {
                    f = {};
                    f.hold_reason = after;
                    display_capturer.release_capture_resources();
                } else ok = true;
            }
        } else {
            using DibMode = SingleWindowCapturer::DibMode;
            const auto mode = ((bypass || (!realtime && lab_bg_dib)) && lease_enabled) ? DibMode::DirectLarge : DibMode::Copy;
            ok = target_is_available() &&
                 capturer.capture_frame(f, !realtime || bypass, true, cfg.record_frame_backend_for_test, mode) &&
                 target_is_available();
        }
        if (measure_display) {
            std::lock_guard lock(mu);
            ++display_capture_completions;
        }
        if (!running.load() || !connected.load() || paused.load()) return FrameResult::unavailable;
        const auto t1 = std::chrono::steady_clock::now();
        const double cap_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
        // Keep legacy selection and the MF fallback. Extend x264 only to
        // ordinary small windows where the new path has been measured.
        const bool small = f.width > 0 && f.height > 0 && f.width <= 480 && f.height <= 320;
        f.timing.prefer_software_codecs = !display && realtime &&
            (cfg.low_latency_window || (small && use_window_tuning()));
#endif
        if (cfg.record_frame_backend_for_test) {
            f.timing.source_started_s = steady_s(t0);
            f.timing.source_ready_s = steady_s(t1);
            if (!display) f.timing.schedule = schedule;
        }
        if (!ok || f.privacy_held) {
            const std::string reason = f.hold_reason.empty() ? "privacy_hold" : f.hold_reason;
            const bool transient_race = display && (
                reason == "display_pre_capture_window_members_changed" ||
                reason == "display_pre_capture_window_identity_changed" ||
                reason == "display_pre_capture_window_geometry_changed" ||
                reason == "display_post_capture_window_members_changed" ||
                reason == "display_post_capture_window_identity_changed" ||
                reason == "display_post_capture_window_geometry_changed" ||
                reason == "display_post_mask_window_members_changed" ||
                reason == "display_post_mask_window_identity_changed" ||
                reason == "display_post_mask_window_geometry_changed" ||
                reason == "display_window_masks_changed");
            if (measure_display && transient_race) {
                std::lock_guard lock(mu);
                display_capture_last_transient = reason;
            }
            if (transient_race) {
                if (transient_hold_streak == 0) transient_hold_since = t1;
                const auto transient_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    t1 - transient_hold_since).count();
                if (transient_hold_streak < 24 && transient_elapsed_ms < 1200) {
                    ++transient_hold_streak;
                    if (transient_hold_streak == 1 || transient_hold_streak == 10 || transient_hold_streak == 24) {
                        std::fprintf(stderr, "wpin display transient race streak=%d elapsed_ms=%lld reason=%s\n",
                                     transient_hold_streak, static_cast<long long>(transient_elapsed_ms), reason.c_str());
                        std::fflush(stderr);
                    }
                    if (force) pending_forced_frame.store(true);
                    return FrameResult::unavailable;
                }
            }
            if (display && !display_frame_held.exchange(true)) executor.release_all_held();
            std::fprintf(stderr, "wpin capture held reason=%s streak=%d\n",
                         reason.c_str(), transient_hold_streak);
            std::fflush(stderr);
            bool state_changed = false;
            {
                std::lock_guard lock(mu);
                state_changed = hold_reason != reason;
                hold_reason = reason;
                preview_bgra.clear();
                preview_dib.reset();
                sent_frames.clear();
                if (live) revoke_live_locked("隐私保护已暂停实时协作。");
#ifdef WPIN_HAS_RTC
                if (!visual_epoch.empty()) invalidate_visual_locked("隐私保护已暂停实时视觉。");
#endif
            }
            if (state_changed) {
                ecu::json::Value st = ecu::json::Value::object();
                st["frames_held"] = reason;
                if (!display) st["drive_consent"] = false;
                send_env("client.state", std::move(st));
            }
            return FrameResult::unavailable;
        }
        transient_hold_streak = 0;
        transient_hold_since = {};
        const bool display_input_blocked = display && f.visible_windows.empty();
        const bool display_gate_changed = display && display_frame_held.exchange(display_input_blocked) != display_input_blocked;
        if (display_input_blocked && display_gate_changed) executor.release_all_held();
        bool cleared_hold = false;
        {
            std::lock_guard lock(mu);
            cleared_hold = !hold_reason.empty();
            hold_reason.clear();
            if (display_input_blocked) sent_frames.clear();
            last_capture_ms = cap_ms;
            capture_backend = f.capture_backend;
            if (!f.dib_bgra) {
                preview_dib.reset();
                last_seq = f.seq;
                last_w = f.width;
                last_h = f.height;
                if (realtime && !bypass) preview_bgra = f.bgra;
                else preview_bgra = std::move(f.bgra);
            }
        }
        const auto result = f.changed ? FrameResult::changed : FrameResult::unchanged;
#ifdef WPIN_HAS_RTC
        if (realtime) {
            if (!running.load() || !connected.load() || paused.load() || !target_is_available())
                return FrameResult::unavailable;
            if (bypass) {
                if (!publish_visual(visual_worker_epoch, &f)) {
                    if (lease_enabled) capturer.release_capture_resources();
                    return FrameResult::unavailable;
                }
            } else {
                visual_media.submit(std::move(f));
            }
            return result;
        }
        if (visual_transport_held) {
            if (!update_transport_hold(false)) return FrameResult::unavailable;
            force = true;
        }
#endif
        if (cleared_hold) {
            ecu::json::Value st = ecu::json::Value::object();
            st["frames_held"] = ecu::json::Value();
            send_env("client.state", std::move(st));
            force = true;
        }
        // Supply a recent, fully rechecked frame even for a static window.
        // The cloud sender independently applies its per-provider cadence.
        {
            std::lock_guard lock(mu);
            if (live && live->on && !display) {
                const auto tick = GetTickCount64();
                if (tick - live_last_image >= 400) force = true;
                if (force || f.changed) live_last_image = tick;
            } else live_last_image = 0;
        }
        if (force || f.changed || display_gate_changed) {
            if (!send_captured_frame(f, cap_ms)) {
                if (lease_enabled && f.dib_bgra) capturer.release_capture_resources();
                return FrameResult::unavailable;
            }
            pending_forced_frame.store(false);
        }
        return result;
    }

    bool window_masks_current(const RECT& original, const std::vector<MaskRect>& expected) const {
        auto same_target = [&] {
            RECT bounds{};
            return !display && target_is_available() && GetWindowRect(target, &bounds) &&
                   EqualRect(&original, &bounds);
        };
        std::vector<MaskRect> current;
        std::string detail;
        if (!same_target() || !find_password_masks(target, current, detail) || !same_target() ||
            current.size() != expected.size()) return false;
        auto key = [](const MaskRect& r) { return std::tie(r.x, r.y, r.w, r.h); };
        std::sort(current.begin(), current.end(), [&](const auto& a, const auto& b) { return key(a) < key(b); });
        return std::equal(current.begin(), current.end(), expected.begin(),
                          [&](const auto& a, const auto& b) { return key(a) == key(b); });
    }

    void reject_encoded_window(uint32_t seq) {
        {
            std::lock_guard lock(mu);
            if (cfg.record_frame_backend_for_test) rejected_encoded_seq_for_test = seq;
            hold_reason = "post_encode_privacy_changed";
            preview_bgra.clear();
            preview_dib.reset();
            sent_frames.clear();
            if (live) revoke_live_locked("隐私保护已暂停实时协作。");
#ifdef WPIN_HAS_RTC
            if (!visual_epoch.empty()) invalidate_visual_locked("隐私保护已暂停实时视觉。");
#endif
        }
        auto st = ecu::json::Value::object();
        st["frames_held"] = "post_encode_privacy_changed";
        st["drive_consent"] = false;
        send_env("client.state", std::move(st));
        request_frame();
    }

    bool send_captured_frame(const CapturedFrame& f, double capture_ms = 0) {
        if (f.privacy_held || !f.hold_reason.empty() || f.jpeg.empty()) return false;
        double send_check_ms = 0;
        // Send metadata first so Hub matches dims + changed_rect + display geometry to seq.
        ecu::json::Value meta = ecu::json::Value::object();
        meta["seq"] = static_cast<int64_t>(f.seq);
        meta["width"] = f.width;
        meta["height"] = f.height;
        meta["captured"] = f.captured_s;
        // A timing hint, never a replacement for the capture timestamp.
        // Slow UIA providers can spend seconds in mandatory password checks.
        if (capture_ms >= 600)
            meta["capture_cost_ms"] = static_cast<int64_t>(std::min(capture_ms, 5000.0));
        // Only the guarded single-window capture path can attest a Live image.
        if (!display) {
            bool check_live = false;
            {
                std::lock_guard lock(mu);
                check_live = live.has_value();
#ifdef WPIN_HAS_RTC
                check_live = check_live || !visual_epoch.empty();
#endif
            }
            const double verification_started = cfg.record_frame_backend_for_test ? steady_s() : 0;
            if (!f.source_masks || (check_live && !window_masks_current(
                    {f.win_x, f.win_y, f.win_x + f.win_w, f.win_y + f.win_h}, *f.source_masks))) {
                // The direct capture loop invalidates the pool on publication failure.
                reject_encoded_window(f.seq);
                return false;
            }
            if (verification_started) send_check_ms = (steady_s() - verification_started) * 1000.0;
            meta["window_privacy_verified"] = check_live;
            if (check_live && f.timing.lab_density) meta["live_sparse"] = f.live_sparse;
        }
        meta["scale"] = f.dpi_scale;
        ecu::json::Value disp = ecu::json::Value::object();
        disp["x"] = f.win_x;
        disp["y"] = f.win_y;
        disp["width"] = f.win_w;
        disp["height"] = f.win_h;
        meta["display"] = std::move(disp);
        if (f.changed_rect[2] > 0 && f.changed_rect[3] > 0) {
            ecu::json::Value cr = ecu::json::Value::array();
            for (int v : f.changed_rect) cr.as_array().push_back(v);
            meta["changed_rect"] = std::move(cr);
        }
        {
            std::lock_guard lock(mu);
            if (!running.load() || !connected.load() || !hold_reason.empty() || paused.load() ||
                !target_is_available()) return false;
            // A leased image becomes visible only after post-encode validation, in the same session.
            if (f.dib_bgra) {
                const bool bg_dib_ok = lab_bg_dib && lease_enabled && !display && !arbiter.is_stopped();
#ifdef WPIN_HAS_RTC
                const bool visual_dib_ok = direct_visual && !visual_epoch.empty() &&
                    visual_epoch == visual_worker_epoch && !visual_cancel.load() && !arbiter.is_stopped();
                if (!visual_dib_ok && !(bg_dib_ok && visual_epoch.empty())) return false;
#else
                if (!bg_dib_ok) return false;
#endif
                preview_bgra.clear();
                preview_dib = f.dib_bgra;
                last_seq = f.seq;
                last_w = f.width;
                last_h = f.height;
            }
            std::optional<FrameDiagnostics> diagnostics;
            if (cfg.record_frame_backend_for_test)
                diagnostics.emplace(FrameDiagnostics{f.capture_backend, f.timing, steady_s()});
            if (diagnostics) {
                diagnostics->timing.jpeg_payload_bytes = f.jpeg.size();
                diagnostics->timing.send_privacy_ms = send_check_ms;
            }
            sent_frames.push_back({f.seq, f.width, f.height,
                                   {f.win_x, f.win_y, f.win_x + f.win_w, f.win_y + f.win_h},
                                   f.captured_s,
                                   (display || (live && live->options.allow_control)) ? f.password_masks : std::vector<MaskRect>{},
                                   display ? f.visible_windows : std::vector<DisplayWindowIdentity>{},
                                   std::move(diagnostics)});
            if (sent_frames.size() > 64) sent_frames.pop_front();
        }
        if (!send_env("media.frame.meta", std::move(meta))) return false;

        // Send >BdI 13-byte header + raw JPEG binary WebSocket frame.
        std::string bin;
        bin.reserve(13 + f.jpeg.size());
        bin.push_back(0x01);
        append_be_double(bin, f.captured_s);
        append_be32(bin, f.seq);
        bin.append(reinterpret_cast<const char*>(f.jpeg.data()), f.jpeg.size());
        if (!running.load() || !connected.load() || paused.load() || !target_is_available()) return false;
#ifdef WPIN_HAS_RTC
        if (f.dib_bgra) {
            std::lock_guard lock(mu);
            const bool bg_dib_ok = lab_bg_dib && lease_enabled && !display && visual_epoch.empty();
            const bool visual_dib_ok = direct_visual && !visual_epoch.empty() &&
                visual_epoch == visual_worker_epoch && !visual_cancel.load();
            if ((!visual_dib_ok && !bg_dib_ok) || arbiter.is_stopped() || !hold_reason.empty() ||
                paused.load() || !running.load() || !connected.load() || !target_is_available()) return false;
        }
#endif
        return send_raw(ecu::ws::Opcode::Binary, bin);
    }

    std::optional<POINT> display_point(const FrameMapping& frame, int64_t x, int64_t y) const {
        if (!frame.seq || !target_is_available() || !EqualRect(&frame.bounds, &display_bounds) ||
            x < 0 || y < 0 || x >= frame.width || y >= frame.height) return std::nullopt;
        const auto protected_pixel = [&](const MaskRect& rect) {
            return x >= rect.x && y >= rect.y && x < static_cast<int64_t>(rect.x) + rect.w &&
                   y < static_cast<int64_t>(rect.y) + rect.h;
        };
        if (std::any_of(frame.masks.begin(), frame.masks.end(), protected_pixel)) return std::nullopt;
        return POINT{
            frame.bounds.left + static_cast<LONG>(x * (frame.bounds.right - frame.bounds.left) / frame.width),
            frame.bounds.top + static_cast<LONG>(y * (frame.bounds.bottom - frame.bounds.top) / frame.height)
        };
    }

    bool within_display_rect(HWND root, const RECT& bounds) const {
        return rect_within_shared_display(root, bounds, display_bounds, display);
    }

    const DisplayWindowIdentity* observed_display_window(const FrameMapping& frame, HWND hwnd,
                                                           const char** reason_out = nullptr) const {
        const auto fail = [&](const char* r) -> const DisplayWindowIdentity* {
            if (reason_out) *reason_out = r;
            return nullptr;
        };
        if (!hwnd) return fail("no_window");
        if (!frame.seq || !EqualRect(&frame.bounds, &display_bounds)) return fail("frame_missing");
        const HWND root = GetAncestor(hwnd, GA_ROOT);
        DWORD pid = 0;
        RECT bounds{};
        if (!root || !GetWindowThreadProcessId(root, &pid) || !pid || pid == GetCurrentProcessId() ||
            root == GetDesktopWindow()) return fail("invalid_window");
        if (!IsWindowVisible(root) || IsIconic(root)) return fail("window_hidden");
        if (!GetWindowRect(root, &bounds) || !within_display_rect(root, bounds)) return fail("window_outside_display");
        bool saw_hwnd = false;
        for (const auto& item : frame.windows) {
            if (item.hwnd == root && item.pid == pid) {
                saw_hwnd = true;
                if (EqualRect(&item.bounds, &bounds)) return &item;
            }
        }
        return fail(saw_hwnd ? "window_bounds_changed" : "window_not_in_frame");
    }

    const DisplayWindowIdentity* observed_display_hit(const FrameMapping& frame, POINT point) const {
        const auto* current = observed_display_window(frame, WindowFromPoint(point));
        const auto recorded = std::find_if(frame.windows.begin(), frame.windows.end(), [&](const auto& item) {
            return PtInRect(&item.bounds, point);
        });
        // The first rectangular hit is conservative around transparent corners.
        // Never redirect a click to a different window after a stacking change.
        return current && recorded != frame.windows.end() && &*recorded == current ? current : nullptr;
    }

    bool display_input_is_clear(const DisplayWindowIdentity& window, RECT action) const {
        std::vector<MaskRect> masks;
        std::string error;
        if (!find_password_masks(window.hwnd, masks, error)) return false;
        RECT current{};
        if (!target_is_available() || !GetWindowRect(window.hwnd, &current) || !EqualRect(&current, &window.bounds))
            return false;
        for (const auto& mask : masks) {
            const RECT protected_area{current.left + mask.x, current.top + mask.y,
                                      current.left + mask.x + mask.w, current.top + mask.y + mask.h};
            RECT overlap{};
            if (IntersectRect(&overlap, &action, &protected_area)) return false;
        }
        return true;
    }

    void select_display_window(const DisplayWindowIdentity& window) {
        if (input_window == window.hwnd && input_pid == window.pid) return;
        executor.set_target(window.hwnd, window.pid);
        input_window = window.hwnd;
        input_pid = window.pid;
    }

    InputReceipt execute_display_action(const ecu::commands::ParsedCommand& command, const FrameMapping& frame,
                                        InputMode mode) {
        const auto& verb = command.verb;
        const auto arg = [&](const char* key) {
            const auto* field = command.args.get(key);
            return field && field->is_int() ? field->as_int() : int64_t{-1};
        };
        const auto text = [&](const char* key) {
            const auto* field = command.args.get(key);
            return field ? field->as_string_or("") : std::string{};
        };
        if (verb == "release") {
            const auto key = text("key");
            if (key != "all") return executor.execute_key(key, mode, false, true);
            executor.release_all_held();
            return {true, false, "input", "released"};
        }
        if (verb == "wait") {
            Sleep(static_cast<DWORD>(std::clamp<int64_t>(arg("ms"), 0, 5000)));
            return {true, false, "none", "waited"};
        }
        if (verb == "open") {
            if (mode == InputMode::DryRun || mode == InputMode::Guide)
                return {true, false, "dry_run", "simulated open"};
            if (mode != InputMode::Drive)
                return {false, false, "none", "display_input_requires_consent"};
            const auto app = text("target").empty() ? text("app") : text("target");
            if (app.empty() || app.size() > 512) return {false, false, "none", "invalid_open_target"};
            if (app.find("..") != std::string::npos || app.find_first_of("|&;<>`$") != std::string::npos)
                return {false, false, "none", "invalid_open_target"};
            for (unsigned char ch : app) {
                if (ch < 0x20 || ch == 0x7F) return {false, false, "none", "invalid_open_target"};
            }
            const int wlen = MultiByteToWideChar(CP_UTF8, 0, app.c_str(), -1, nullptr, 0);
            if (wlen <= 1) return {false, false, "none", "invalid_open_target"};
            std::wstring wide(static_cast<size_t>(wlen - 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, app.c_str(), -1, wide.data(), wlen);
            HINSTANCE ret = ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<intptr_t>(ret) <= 32)
                return {false, false, "shell_execute", "open_failed"};
            return {true, false, "shell_execute", "opened"};
        }
        const bool pointer = verb == "click" || verb == "double" || verb == "move" ||
                             verb == "scroll" || verb == "drag";
        const bool keyboard = verb == "type" || verb == "press" || verb == "hold";
        if (!pointer && !keyboard)
            return {false, false, "none", "unsupported_display_command"};
        if (mode == InputMode::DryRun || mode == InputMode::Guide)
            return {true, false, "dry_run", "simulated"};
        if (mode != InputMode::Drive)
            return {false, false, "none", "display_input_requires_consent"};
        if (display_frame_held.load())
            return {false, false, "none", "stale_target: no verified display window order"};

        if (pointer) {
            const bool drag = verb == "drag";
            const auto first = display_point(frame, arg(drag ? "x1" : "x"), arg(drag ? "y1" : "y"));
            const auto second = drag ? display_point(frame, arg("x2"), arg("y2")) : first;
            if (!first || !second)
                return {false, false, "none", "stale_target: point is outside the authorized visible area"};
            const auto* window = observed_display_hit(frame, *first);
            if (!window || (drag && observed_display_hit(frame, *second) != window))
                return {false, false, "none", "stale_target: no visible target window at this point"};
            const RECT action{std::min(first->x, second->x), std::min(first->y, second->y),
                              std::max(first->x, second->x) + 1, std::max(first->y, second->y) + 1};
            if (!display_input_is_clear(*window, action))
                return {false, false, "none", "stale_target: protected or unverified window area"};
            select_display_window(*window);
            const auto x = first->x - window->bounds.left, y = first->y - window->bounds.top;
            if (verb == "click" || verb == "double") {
                const int count = verb == "double" ? 2 : static_cast<int>(std::clamp<int64_t>(arg("count"), 1, 3));
                return executor.execute_click(x, y, text("button"), count, mode);
            }
            if (verb == "move") return executor.execute_move(x, y, mode);
            if (verb == "scroll") {
                const auto delta = [&](const char* key) { return static_cast<int>(std::clamp<int64_t>(arg(key), -1200, 1200)); };
                return executor.execute_scroll(x, y, delta("dx"), delta("dy"), mode);
            }
            return executor.execute_drag(x, y, second->x - window->bounds.left,
                                         second->y - window->bounds.top, mode);
        }

        const char* obs_why = nullptr;
        const auto* window = observed_display_window(frame, GetForegroundWindow(), &obs_why);
        if (!window) {
            return {false, false, "none",
                    std::string("stale_target: no observed foreground window on the shared display (") +
                        (obs_why ? obs_why : "unknown") + ")"};
        }
        GUITHREADINFO gui{};
        gui.cbSize = sizeof(gui);
        RECT focus{};
        DWORD pid = 0;
        bool focus_valid = GetGUIThreadInfo(0, &gui) && gui.hwndActive == window->hwnd;
        if (focus_valid) {
            if (gui.hwndFocus) {
                focus_valid = GetWindowThreadProcessId(gui.hwndFocus, &pid) != 0 && pid == window->pid &&
                              GetAncestor(gui.hwndFocus, GA_ROOT) == window->hwnd &&
                              GetWindowRect(gui.hwndFocus, &focus) != 0;
            } else {
                focus = window->bounds;
            }
        }
        if (!focus_valid || !display_input_is_clear(*window, focus))
            return {false, false, "none", "stale_target: focus is protected or has changed"};
        select_display_window(*window);
        if (verb == "type") return executor.execute_type(text("text"), mode);
        if (verb == "hold") return executor.execute_key(text("key"), mode, true);
        std::string combo;
        if (const auto* keys = command.args.get("keys"); keys && keys->is_array()) {
            for (const auto& key : keys->as_array()) {
                if (!combo.empty()) combo.push_back('+');
                combo += key.as_string_or("");
            }
        }
        return executor.execute_key(combo, mode);
    }

    void handle_command_batch(const ecu::json::Value& data) {
        const auto* cmds = data.get("cmds");
        if (!cmds || !cmds->is_array()) return;
        std::string default_mode;
        bool can_drive = false;
        {
            std::lock_guard lock(mu);
            default_mode = cfg.mode;
            can_drive = cfg.drive_allowed && (cfg.mode == "drive" || cfg.mode == "auto");
        }
        const std::string batch_mode = data.get("mode") ? data.get("mode")->as_string_or(default_mode) : default_mode;

        ecu::json::Value results = ecu::json::Value::array();
        const auto t_start = std::chrono::steady_clock::now();
        auto refresh_after_batch = FrameRequest::none;
        for (const auto& cmd : cmds->as_array()) {
            if (!cmd.is_object()) continue;
            const std::string cid = cmd.get("cmd_id") ? cmd.get("cmd_id")->as_string_or("") : "";
            const auto* route = cmd.get("mode");
            const InputMode mode = parse_mode(route ? route->as_string_or(batch_mode) : batch_mode);
            const auto* line = cmd.get("line");
            const auto parsed = line && line->is_string() ? ecu::commands::parse_line(line->as_string()) : std::nullopt;
            const auto* command = parsed ? std::get_if<ecu::commands::ParsedCommand>(&*parsed) : nullptr;
            const std::string verb = command ? command->verb : "";
            const auto arg = [&](const char* key) {
                const auto* v = command ? command->args.get(key) : nullptr;
                return v && v->is_int() ? v->as_int() : int64_t{0};
            };
            const auto str = [&](const char* key) {
                const auto* v = command ? command->args.get(key) : nullptr;
                return v ? v->as_string_or("") : std::string{};
            };
            InputReceipt r{false, false, "none", "unsupported_command"};
            const auto* sequence = cmd.get("frame_seq");
            if (!sequence) sequence = data.get("frame_seq");
            const uint64_t seq = sequence && sequence->is_int() && sequence->as_int() > 0
                ? static_cast<uint64_t>(sequence->as_int()) : 0;
            bool hold = false;
            FrameMapping mapping{};
            {
                std::lock_guard lock(mu);
                hold = !hold_reason.empty();
                if (const auto* grant = cmd.get("live_grant")) {
                    hold |= !live || !live->on || !live->options.allow_control ||
                            live->id != grant->as_string_or("") || display || mode != InputMode::Background ||
                            cfg.mode != "background" || !seq;
                }
#ifdef WPIN_HAS_RTC
                if (const auto* via = cmd.get("video_epoch")) {
                    hold |= !visual_ready || via->as_string_or("") != visual_epoch;
                } else if (!visual_epoch.empty()) hold = true;
#endif
                for (const auto& frame : sent_frames) if (frame.seq == seq) { mapping = frame; break; }
            }
            RECT current{};
            if (cmd.contains("live_grant") && (!mapping.seq || steady_s() - mapping.captured_at >= 4.0 ||
                !GetWindowRect(target, &current) || !EqualRect(&current, &mapping.bounds))) hold = true;
            const auto absolute = [&](int64_t x, int64_t y) -> std::optional<POINT> {
                if (!mapping.seq || x < 0 || y < 0 || x >= mapping.width || y >= mapping.height ||
                    !GetWindowRect(target, &current) || !EqualRect(&current, &mapping.bounds)) return {};
                return POINT{static_cast<LONG>(x * (current.right - current.left) / mapping.width),
                             static_cast<LONG>(y * (current.bottom - current.top) / mapping.height)};
            };
            if (const auto* grant = cmd.get("live_grant"); grant && !hold) {
                // Keyboard focus is not a pixel. If any password field exists,
                // reject Live keyboard actions instead of guessing the focus.
                std::vector<MaskRect> current_masks;
                std::string reason;
                if (!command || !find_password_masks(target, current_masks, reason) ||
                    !GetWindowRect(target, &current) || !EqualRect(&current, &mapping.bounds)) {
                    hold = true;
                } else if (verb == "click" || verb == "scroll") {
                    auto x = arg("x"), y = arg("y");
                    auto pt = absolute(x, y);
                    const auto masked = [](const auto& masks, int64_t px, int64_t py) {
                        return std::any_of(masks.begin(), masks.end(), [&](const auto& m) {
                            return px >= m.x && py >= m.y && px < int64_t(m.x) + m.w && py < int64_t(m.y) + m.h;
                        });
                    };
                    hold = !pt || masked(mapping.masks, x, y) || masked(current_masks, pt->x, pt->y);
                } else {
                    hold = (verb != "type" && verb != "press") || !current_masks.empty() || !mapping.masks.empty();
                }
                std::lock_guard lock(mu);
                hold |= !live || !live->on || live->id != grant->as_string_or("") ||
                        !live->options.allow_control || !hold_reason.empty();
            }
            const auto element = [&]() -> const NativeControl* {
                const auto* ref = cmd.get("element");
                const auto* table = ref ? ref->get("table") : nullptr;
                const auto* n = ref ? ref->get("n") : nullptr;
                if (!table || !n || !n->is_int() || table->as_string_or("") != last_controls.table_id ||
                    n->as_int() != arg("n")) return nullptr;
                for (const auto& control : last_controls.controls) {
                    if (control.n == n->as_int() && control.enabled && !control.password) return &control;
                }
                return nullptr;
            };
            const bool eligible = !paused.load() && !arbiter.is_stopped() && !hold && target_is_available() &&
                                  (mode != InputMode::Drive || can_drive);
            const bool driving = eligible && (mode == InputMode::Drive || (mode == InputMode::Auto && can_drive));
            executor.set_auto_drive_allowed(can_drive);
            if (driving) arbiter.arm_takeover_detection(true);
            if (!eligible) {
                r = {false, true, "none", "paused_or_stopped"};
            } else if (!command) r.detail = "invalid_command";
            else if (cmd.get("browser_guard")) r.detail = "stale_target: browser address verification unavailable";
            else if (display) r = execute_display_action(*command, mapping, mode);
            else if (command->is_coord_verb() || verb == "point_at") {
                const auto p = absolute(arg(verb == "drag" ? "x1" : "x"), arg(verb == "drag" ? "y1" : "y"));
                if (!p) r.detail = "stale_target: frame geometry changed";
                else if (verb == "click" || verb == "double")
                    r = executor.execute_click(p->x, p->y, str("button"), static_cast<int>(arg("count")), mode);
                else if (verb == "move") r = executor.execute_move(p->x, p->y, mode);
                else if (verb == "scroll")
                    r = executor.execute_scroll(p->x, p->y, static_cast<int>(arg("dx")), static_cast<int>(arg("dy")), mode);
                else if (verb == "drag") {
                    const auto end = absolute(arg("x2"), arg("y2"));
                    if (end) {
                        const auto* rate = cmd.get("drag_hz");
                        const int hz = rate && rate->is_int() ? static_cast<int>(std::clamp<int64_t>(rate->as_int(), 24, 240)) : 60;
                        r = executor.execute_drag(p->x, p->y, end->x, end->y, mode, hz);
                    } else r.detail = "stale_target: drag endpoint is outside the shared window";
                } else if (verb == "point_at") {
                    if (owner->on_pointer) owner->on_pointer(current.left + p->x, current.top + p->y, false);
                    r = {true, false, "overlay", "point shown"};
                }
            } else if (command->is_element_ref()) {
                const auto* ctl = element();
                if (!ctl) r.detail = "stale_table";
                else if (verb == "el_point") {
                    if (GetWindowRect(target, &current)) {
                        if (owner->on_pointer)
                            owner->on_pointer(current.left + ctl->x + ctl->w / 2, current.top + ctl->y + ctl->h / 2, false);
                        r = {true, false, "overlay", "point shown"};
                    }
                } else if (mode == InputMode::DryRun || mode == InputMode::Guide) r = {true, false, "dry_run", "simulated"};
                else if (verb == "el_press") { r.ok = background_press_control(target, *ctl, r.detail); r.via = "uia"; }
                else if (verb == "el_type") { r.ok = background_type_control(target, *ctl, str("text"), r.detail); r.via = "uia"; }
                else if (verb == "el_focus") { r.ok = background_focus_control(target, *ctl, r.detail); r.via = "uia"; }
            } else if (verb == "type") r = executor.execute_type(str("text"), mode);
            else if (verb == "press" || verb == "hold" || verb == "release") {
                if (verb == "release" && str("key") == "all") {
                    executor.release_all_held();
                    r = {true, false, "input", "released"};
                } else if (verb == "press") {
                    std::string combo;
                    if (const auto* keys = command->args.get("keys"); keys && keys->is_array()) {
                        for (const auto& key : keys->as_array()) {
                            if (!combo.empty()) combo.push_back('+');
                            combo += key.as_string_or("");
                        }
                    }
                    if (!combo.empty()) r = executor.execute_key(combo, mode, false, false);
                    else r = {false, false, "none", "unknown key"};
                } else r = executor.execute_key(str("key"), mode, verb == "hold", verb == "release");
            } else if (verb == "wait") {
                Sleep(static_cast<DWORD>(std::clamp<int64_t>(arg("ms"), 0, 5000)));
                r = {true, false, "none", "waited"};
            }

            executor.set_auto_drive_allowed(false);
            if (driving && executor.held_keys().empty()) arbiter.arm_takeover_detection(false);
            ecu::json::Value rv = ecu::json::Value::object();
            rv["cmd_id"] = cid;
            rv["ok"] = r.ok;
            rv["at"] = steady_s();
            auto observed = ecu::json::Value::object();
            observed["via"] = r.via;
            if (r.interrupted) observed["interrupted"] = true;
            rv["observed"] = std::move(observed);
            if (!r.ok && !r.detail.empty()) rv["error"] = r.detail;
            const auto* feedback = cmd.get("feedback_frame");
            const bool wants_feedback = feedback && feedback->as_bool();
            const bool skip_feedback = feedback && feedback->is_bool() && !feedback->as_bool();
            if (wants_feedback) rv["feedback_after"] = *rv.get("at");
            if (!skip_feedback && r.ok && !r.interrupted && verb != "move" &&
                (r.via == "post_message" || (display && (r.via == "send_input" || r.via == "shell_execute" || r.via == "uia")))) {
                refresh_after_batch = FrameRequest::after_posted_input;
            } else if (!skip_feedback && refresh_after_batch == FrameRequest::none &&
                       (wants_feedback || (r.ok && verb != "move" && (r.via == "uia" || r.via == "send_input")))) {
                refresh_after_batch = FrameRequest::immediate;
            }
            results.as_array().push_back(std::move(rv));
        }
        {
            std::lock_guard lock(mu);
            last_action_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_start).count();
        }
        ecu::json::Value resp = ecu::json::Value::object();
        resp["results"] = std::move(results);
        // Send completed input ACK BEFORE waking the capture thread so a transient
        // privacy client.state cannot race ahead of the ACK and trigger a false cancel.
        const bool sent = send_env("computer.command.results", std::move(resp));
        if (sent && refresh_after_batch != FrameRequest::none) request_frame(refresh_after_batch);
    }

    void handle_server_msg(const std::string& json_text) {
        auto msg = ecu::json::parse(json_text);
        if (!msg || !msg->is_object()) return;
        const std::string type = msg->get("type") ? msg->get("type")->as_string_or("") : "";
        const auto* data = msg->get("data");
        if (type == "session.created") {
            connected.store(true);
            {
                std::lock_guard lock(mu);
                status = "已连接";
                if (data) if (const auto* allowed = data->get("live_allowed")) live_allowed = allowed->as_bool();
            }
            request_frame();
        } else if (type == "media.frame.refresh") {
            request_frame();
        } else if (type.starts_with("live.") && data && data->is_object()) {
            handle_live_event(type, *data);
#ifdef WPIN_HAS_RTC
        } else if (type == "video.control.result" && data && data->is_object()) {
            on_video_result(*data);
#endif
        } else if (type == "computer.commands" && data && data->is_object()) {
            handle_command_batch(*data);
        } else if (type == "ax.query" && data && data->is_object()) {
            const std::string qid = data->get("query_id") ? data->get("query_id")->as_string_or("") : "";
            const std::string op = data->get("kind") ? data->get("kind")->as_string_or("")
                                 : (data->get("op") ? data->get("op")->as_string_or("") : "");
            ecu::json::Value resp = ecu::json::Value::object();
            resp["query_id"] = qid;
            if (op == "native_windows") {
                ecu::json::Value arr = ecu::json::Value::array();
                WindowInfo wi;
                if (inspect_window(target, wi)) {
                    ecu::json::Value w = ecu::json::Value::object();
                    w["id"] = static_cast<int64_t>(wi.hwnd & 0xFFFFFFFFULL);
                    w["app"] = wi.app_name;
                    w["app_id"] = wi.app_name;
                    w["title"] = wi.title;
                    w["x"] = wi.x; w["y"] = wi.y; w["w"] = wi.w; w["h"] = wi.h;
                    arr.as_array().push_back(std::move(w));
                }
                resp["native_windows"] = std::move(arr);
            } else {
                HWND query_hwnd = target;
                std::optional<FrameMapping> frame_snap;
                uint64_t frame_seq_out = 0;
                {
                    std::lock_guard lock(mu);
                    frame_seq_out = last_seq;
                    if (display && !sent_frames.empty()) frame_snap = sent_frames.back();
                }
                ecu::json::Value arr = ecu::json::Value::array();
                if (display) {
                    if (!query_hwnd || !IsWindow(query_hwnd)) query_hwnd = GetForegroundWindow();
                    std::string reason;
                    const bool valid_frame = frame_snap.has_value() && frame_snap->width > 0 && frame_snap->height > 0 &&
                                             frame_snap->bounds.right > frame_snap->bounds.left &&
                                             frame_snap->bounds.bottom > frame_snap->bounds.top;
                    if (!valid_frame || !observed_display_window(*frame_snap, query_hwnd)) {
                        last_controls = {};
                        last_controls.table_id = "tbl_w_empty";
                        last_controls.error = "display_window_unavailable";
                    } else if (!InputArbiter::can_send_display_input_to(query_hwnd, reason)) {
                        last_controls = {};
                        last_controls.table_id = "tbl_w_empty";
                        last_controls.error = reason;
                    } else {
                        last_controls = query_controls(query_hwnd, 120);
                        frame_seq_out = frame_snap->seq;
                        RECT wr{};
                        if (last_controls.error.empty() && GetWindowRect(query_hwnd, &wr)) {
                            const int64_t bw = frame_snap->bounds.right - frame_snap->bounds.left;
                            const int64_t bh = frame_snap->bounds.bottom - frame_snap->bounds.top;
                            for (const auto& c : last_controls.controls) {
                                const RECT screen_rc{wr.left + c.x, wr.top + c.y,
                                                     wr.left + c.x + c.w, wr.top + c.y + c.h};
                                RECT clipped{};
                                if (!IntersectRect(&clipped, &screen_rc, &frame_snap->bounds)) continue;
                                NativeControl mapped = c;
                                mapped.x = static_cast<int>((static_cast<int64_t>(clipped.left) - frame_snap->bounds.left) * frame_snap->width / bw);
                                mapped.y = static_cast<int>((static_cast<int64_t>(clipped.top) - frame_snap->bounds.top) * frame_snap->height / bh);
                                const int right = static_cast<int>((static_cast<int64_t>(clipped.right) - frame_snap->bounds.left) * frame_snap->width / bw);
                                const int bottom = static_cast<int>((static_cast<int64_t>(clipped.bottom) - frame_snap->bounds.top) * frame_snap->height / bh);
                                mapped.w = right - mapped.x;
                                mapped.h = bottom - mapped.y;
                                if (mapped.w < 1 || mapped.h < 1) continue;
                                const bool masked = std::any_of(frame_snap->masks.begin(), frame_snap->masks.end(), [&](const auto& m) {
                                    return mapped.x < m.x + m.w && mapped.x + mapped.w > m.x &&
                                           mapped.y < m.y + m.h && mapped.y + mapped.h > m.y;
                                });
                                if (masked) continue;
                                arr.as_array().push_back(control_to_json(mapped));
                            }
                        }
                    }
                } else {
                    last_controls = query_controls(query_hwnd, 120);
                    for (const auto& c : last_controls.controls) arr.as_array().push_back(control_to_json(c));
                }
                resp["table"] = last_controls.table_id;
                resp["selected_window"] = ecu::json::Value::Object{
                    {"id", static_cast<int64_t>(reinterpret_cast<uintptr_t>(query_hwnd) & 0xFFFFFFFFULL)}};
                resp["native_table"] = ecu::json::Value::Object{
                    {"table", last_controls.table_id},
                    {"frame_seq", static_cast<int64_t>(frame_seq_out)},
                    {"elements", arr}};
                resp["elements"] = std::move(arr);
                if (!last_controls.error.empty()) resp["error"] = last_controls.error;
            }
            send_env("ax.result", std::move(resp));
        } else if (type == "confirm.request" && data && data->is_object()) {
            if (executor.held_keys().empty()) arbiter.arm_takeover_detection(false);
            const std::string cid = data->get("confirm_id") ? data->get("confirm_id")->as_string_or("") : "";
            const std::string sum = data->get("summary") ? data->get("summary")->as_string_or("需要确认操作") : "";
            if (owner->on_confirm_request) owner->on_confirm_request(cid, sum);
        } else if (type == "task.updated" && data && data->is_object()) {
            const auto str = [&](const char* key) {
                const auto* item = data->get(key);
                return item ? item->as_string_or("") : std::string{};
            };
            const std::string tid = str("task_id"), state = str("state"), title = str("title");
            std::string notes;
            if (const auto* value = data->get("notes"); value && value->is_array()) {
                for (const auto& row : value->as_array()) {
                    if (!row.is_string()) continue;
                    if (!notes.empty()) notes.push_back('\n');
                    notes += row.as_string();
                }
            }
            if (!tid.empty() && owner->on_task_update) {
                const auto text = notes.empty() ? title : title + "\n" + notes;
                owner->on_task_update(tid, state, text);
            }
            if (!tid.empty() && !notes.empty() && str("reply_kind") == "question" && owner->on_model_question)
                owner->on_model_question(tid, notes);
        } else if (type == "error" && data && data->is_object()) {
            const auto* message = data->get("message");
            if (message && message->is_string() && owner->on_error) owner->on_error(message->as_string());
        } else if (type == "session.stopped" ||
                   (type == "computer.label.updated" && data && data->get("label") &&
                    data->get("label")->as_string_or("") == "Paused")) {
            arbiter.request_stop();
            arbiter.arm_takeover_detection(false);
            const bool already = paused.exchange(true);
            executor.release_all_held();
            {
                std::lock_guard lock(mu);
                status = "已停止";
                revoke_live_locked();
#ifdef WPIN_HAS_RTC
                invalidate_visual_locked();
#endif
            }
            capture_wake.notify_one();
            if (!already && owner->on_emergency_stop) owner->on_emergency_stop("hub_stopped");
        }
    }
};

ClientSession::ClientSession() : impl_(std::make_unique<Impl>()) { impl_->owner = this; }
ClientSession::~ClientSession() { stop(); }

bool ClientSession::start(HWND target, const SessionConfig& cfg, std::string& error_out) {
    return start_scope(target, nullptr, cfg, error_out);
}

bool ClientSession::start_display(HMONITOR monitor, const SessionConfig& cfg, std::string& error_out) {
    if (!monitor) {
        error_out = "请先选择要共享的屏幕";
        return false;
    }
    return start_scope(nullptr, monitor, cfg, error_out);
}

bool ClientSession::start_scope(HWND target, HMONITOR monitor, const SessionConfig& cfg, std::string& error_out) {
    stop();
    WindowInfo info;
    MONITORINFOEXW display_info{};
    display_info.cbSize = sizeof(display_info);
    if (monitor) {
        const bool safe_mode = cfg.mode == "dry-run" || cfg.mode == "guide";
        if (!safe_mode && (cfg.mode != "drive" || !cfg.drive_allowed)) {
            error_out = "整屏操作需要明确的前台输入授权";
            return false;
        }
        if (!GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO*>(&display_info)) ||
            !impl_->display_capturer.set_target(monitor)) {
            error_out = "所选屏幕已变更或当前会话无法安全捕获";
            return false;
        }
    } else if (!inspect_window(target, info)) {
        error_out = "目标窗口无效或已关闭";
        return false;
    }
    const bool low_latency_window = !monitor && cfg.low_latency_window;
    {
        std::lock_guard lock(impl_->mu);
        impl_->cfg = cfg;
        impl_->cfg.low_latency_window = low_latency_window;
        if (impl_->cfg.owner_token.size() < 32) {
            impl_->cfg.owner_token = ecu::crypto::random_hex(24);
        }
    }
    impl_->target = target;
    impl_->target_pid = info.pid;
    impl_->display = monitor;
    impl_->display_frame_held.store(true);
    impl_->display_bounds = display_info.rcMonitor;
    impl_->display_device = display_info.szDevice;
    impl_->target_app = monitor ? "整个屏幕" : info.app_name;
    impl_->capturer.set_target(target, low_latency_window);
    impl_->capturer.set_max_edge(cfg.max_edge);
    impl_->capturer.set_jpeg_quality(cfg.jpeg_quality);
    impl_->capturer.set_mask_provider(find_password_masks);
    impl_->executor.set_target(target, info.pid);
    impl_->executor.set_display_scope(monitor, display_info.rcMonitor, [this] {
        return !impl_->display_frame_held.load() && impl_->display_capturer.authorized_desktop_is_active();
    });
    impl_->executor.set_arbiter(&impl_->arbiter);
    impl_->executor.on_pointer_feedback = [this](float x, float y, bool click) {
        if (on_pointer) on_pointer(x, y, click);
    };

    if (!impl_->spawn_hub(error_out)) {
        stop();
        return false;
    }
    if (!impl_->connect_ws(error_out)) {
        stop();
        return false;
    }
    impl_->stop_pending.store(false);
    {
        std::lock_guard lock(impl_->capture_wait_mu);
        impl_->frame_request = Impl::FrameRequest::none;
        impl_->pending_forced_frame.store(true);
        impl_->forced_requested_s = 0.0;
        impl_->prior_capture_started_s = 0.0;
        impl_->prior_capture_finished_s = 0.0;
        impl_->prior_capture_periodic = false;
    }
    impl_->running.store(true);
    impl_->paused.store(false);
    impl_->arbiter.start([this](const char* why) { emergency_stop(why); });

#ifdef WPIN_HAS_RTC
    if (!impl_->direct_visual) impl_->visual_control_thread = std::thread([this] {
        while (impl_->visual_control_wake->wait(impl_->running)) impl_->pump_visual_control();
    });
#endif
    impl_->rx_thread = std::thread([this] {
        ecu::ws::FrameDecoder dec;
        char buf[65536];
        while (impl_->running.load() && impl_->ws != INVALID_SOCKET) {
            WSAPOLLFD pfd{impl_->ws, POLLIN, 0};
            const int pr = WSAPoll(&pfd, 1, 50);
            if (pr == 0) continue;
            if (pr < 0) break;
            const int n = recv(impl_->ws, buf, sizeof(buf), 0);
            if (n <= 0) break;
            if (!dec.feed(buf, static_cast<size_t>(n))) break;
            while (auto fr = dec.next_frame()) {
                if (fr->opcode == ecu::ws::Opcode::Close) {
                    impl_->running.store(false);
                    break;
                }
                if (fr->opcode == ecu::ws::Opcode::Ping) {
                    impl_->send_raw(ecu::ws::Opcode::Pong, fr->payload);
                    continue;
                }
                if (fr->opcode == ecu::ws::Opcode::Text) impl_->handle_server_msg(fr->payload);
                else if (fr->opcode == ecu::ws::Opcode::Binary) impl_->queue_live_voice(fr->payload);
            }
        }
        const bool was_connected = impl_->connected.exchange(false);
        impl_->running.store(false);
#ifdef WPIN_HAS_RTC
        impl_->visual_control_wake->signal();
#endif
        impl_->arbiter.request_stop();
        impl_->arbiter.arm_takeover_detection(false);
        impl_->executor.release_all_held();
        {
            std::lock_guard lock(impl_->mu);
            impl_->revoke_live_locked();
#ifdef WPIN_HAS_RTC
            impl_->invalidate_visual_locked();
#endif
            impl_->sent_frames.clear();
            impl_->preview_bgra.clear();
            impl_->preview_dib.reset();
            impl_->status = "已断开";
        }
        impl_->capture_wake.notify_all();
        if (!impl_->paused.exchange(true) && was_connected && on_emergency_stop)
            on_emergency_stop("connection_closed");
    });

    const auto requested_capture_mta = cfg.record_frame_backend_for_test ? cfg.capture_mta_for_test : std::nullopt;
    const bool record_capture_schedule = !monitor && cfg.record_frame_backend_for_test;
    impl_->cap_thread = std::thread([this, low_latency_window, display = monitor != nullptr,
                                     requested_capture_mta, record_capture_schedule] {
        const bool tuned = !display && use_window_tuning();
        const WindowTimer resolution(display || (tuned && (low_latency_window || impl_->lab_bg_timer)));
#ifdef WPIN_HAS_RTC
        std::optional<WindowTimer> visual_timer;
#endif
        // Desktop UIA scans run on an MTA worker that owns no windows.
        // Keep the existing single-window apartment selection for WGC.
        const bool capture_mta = requested_capture_mta ? *requested_capture_mta
            : display || (low_latency_window && !SingleWindowCapturer::is_wgc_available());
        const auto capture_apartment = capture_mta ? capture_detail::initialize_capture_worker_mta() : S_OK;
        using Clock = std::chrono::steady_clock;
        constexpr auto capture_interval = std::chrono::milliseconds(33);
        static constexpr int kDisplayUnchangedMs[] = {6, 12, 18, 26, 36, 48};
        constexpr auto posted_input_retry_interval = std::chrono::milliseconds(4);
        auto next_capture = Clock::now();
        std::optional<Clock::time_point> follow_up;
        double follow_up_requested_s = 0.0;
        bool active_input_retry = false;
        int unchanged_retries = 0;
        int transient_retries = 0;
        while (impl_->running.load()) {
            if (impl_->stop_pending.exchange(false)) {
                follow_up.reset();
                active_input_retry = false;
                unchanged_retries = 0;
                transient_retries = 0;
                impl_->executor.release_all_held();
                if (impl_->display) impl_->display_capturer.release_capture_resources();
                else impl_->capturer.release_capture_resources();
                impl_->send_env("computer.input.nack", ecu::json::Value::object());
            }
#ifdef WPIN_HAS_RTC
            const auto visual_epoch = impl_->prepare_visual_transport();
            if (tuned && !low_latency_window) {
                if (visual_epoch.empty()) visual_timer.reset();
                else if (!visual_timer) visual_timer.emplace(true);
            }
            const bool frame_ready = impl_->visual_frame_ready.exchange(false);
            if (frame_ready) impl_->service_visual(visual_epoch);
#endif
            if (follow_up && (impl_->paused.load() || impl_->arbiter.is_stopped())) {
                follow_up.reset();
                active_input_retry = false;
                unchanged_retries = 0;
                transient_retries = 0;
            }
            Impl::FrameRequest request;
            Clock::time_point started;
            bool refresh, retry_due, capture_due;
            CaptureScheduleTrace schedule;
            {
                std::lock_guard lock(impl_->capture_wait_mu);
                request = std::exchange(impl_->frame_request, Impl::FrameRequest::none);
                const auto requested_s = std::exchange(impl_->forced_requested_s, 0.0);
                started = Clock::now();
                refresh = request != Impl::FrameRequest::none;
                retry_due = follow_up && started >= *follow_up;
                capture_due = refresh || retry_due || started >= next_capture;
                if (capture_due && record_capture_schedule) {
                    schedule.forced_requested_s = refresh ? requested_s : (retry_due ? follow_up_requested_s : 0.0);
                    schedule.prior_capture_started_s = impl_->prior_capture_started_s;
                    schedule.prior_capture_finished_s = impl_->prior_capture_finished_s;
                    schedule.prior_capture_periodic = impl_->prior_capture_periodic;
                    schedule.trigger = refresh ? "forced" : (retry_due ? "retry" : "periodic");
                }
            }
            if (capture_due) {
                follow_up.reset();
                if (request == Impl::FrameRequest::after_posted_input) {
                    active_input_retry = true;
                    unchanged_retries = 0;
                }
                const bool force = refresh || retry_due || impl_->pending_forced_frame.load();
                const auto capture_started = Clock::now();
                const auto capture = impl_->push_frame(force, capture_apartment, schedule);
                const auto capture_finished = Clock::now();
                if (record_capture_schedule) {
                    std::lock_guard lock(impl_->capture_wait_mu);
                    impl_->prior_capture_started_s = steady_s(capture_started);
                    impl_->prior_capture_finished_s = steady_s(capture_finished);
                    impl_->prior_capture_periodic = !refresh && !retry_due;
                }
                const auto elapsed = capture_finished - capture_started;
                // On slow windows or slow full-screen UIA scans (Chrome/Word),
                // avoid immediately re-entering a 33 ms periodic capture loop
                // that starves post-action media.frame.refresh.
                const auto backoff = (elapsed > capture_interval)
                    ? std::min<Clock::duration>(elapsed, std::chrono::milliseconds(display ? 350 : 250))
                    : capture_interval;
                next_capture = capture_finished + backoff;
                if (capture == Impl::FrameResult::changed) {
                    active_input_retry = false;
                    unchanged_retries = 0;
                    transient_retries = 0;
                } else if (capture == Impl::FrameResult::unchanged) {
                    transient_retries = 0;
                    if (active_input_retry && !impl_->paused.load() && !impl_->arbiter.is_stopped()) {
                        if (!display) {
                            if (request == Impl::FrameRequest::after_posted_input) {
                                follow_up = started + posted_input_retry_interval;
                                follow_up_requested_s = schedule.forced_requested_s;
                            }
                            active_input_retry = false;
                        } else if (unchanged_retries < static_cast<int>(std::size(kDisplayUnchangedMs))) {
                            follow_up = capture_finished + std::chrono::milliseconds(kDisplayUnchangedMs[unchanged_retries++]);
                            follow_up_requested_s = schedule.forced_requested_s;
                        } else {
                            active_input_retry = false;
                        }
                    }
                } else if (display && force && impl_->transient_hold_streak > 0 && transient_retries < 32 &&
                           !impl_->paused.load() && !impl_->arbiter.is_stopped()) {
                    const int wait_ms = std::min(30, 8 + transient_retries * 2);
                    ++transient_retries;
                    follow_up = capture_finished + std::chrono::milliseconds(wait_ms);
                    follow_up_requested_s = schedule.forced_requested_s;
                }
            }
#ifdef WPIN_HAS_RTC
            if (impl_->visual_frame_ready.exchange(false) || !frame_ready)
                impl_->service_visual(visual_epoch);
#endif
            impl_->service_live();
            std::unique_lock lock(impl_->capture_wait_mu);
            const auto wake_at = std::min(next_capture, follow_up.value_or(next_capture));
            impl_->capture_wake.wait_until(lock, wake_at, [this, &follow_up] {
#ifdef WPIN_HAS_RTC
                if (impl_->visual_frame_ready.load()) return true;
#endif
                return !impl_->running.load() || impl_->frame_request != Impl::FrameRequest::none ||
                       impl_->stop_pending.load() || (follow_up && impl_->paused.load());
            });
        }
#ifdef WPIN_HAS_RTC
        impl_->visual_media.stop();
        impl_->visual_worker_epoch.clear();
        impl_->visual_transport_held = false;
#endif
        impl_->live_audio.stop();
        impl_->live_devices = 0;
        impl_->live_sent_id.clear();
        if (impl_->display) impl_->display_capturer.release_capture_resources();
        else impl_->capturer.release_capture_resources();
    });
    return true;
}

void ClientSession::stop() {
    impl_->arbiter.request_stop();
    impl_->running.store(false);
    impl_->connected.store(false);
    impl_->live_audio.revoke();
#ifdef WPIN_HAS_RTC
    impl_->visual_control_wake->signal();
    {
        std::lock_guard lock(impl_->mu);
        impl_->invalidate_visual_locked();
    }
#endif
    impl_->capture_wake.notify_all();
    impl_->arbiter.stop();
    impl_->executor.release_all_held();
    if (impl_->ws != INVALID_SOCKET) shutdown(impl_->ws, SD_BOTH);
    if (impl_->rx_thread.joinable()) impl_->rx_thread.join();
    if (impl_->cap_thread.joinable()) impl_->cap_thread.join();
#ifdef WPIN_HAS_RTC
    if (impl_->visual_control_thread.joinable()) impl_->visual_control_thread.join();
    if (impl_->visual_task.joinable()) impl_->visual_task.join();
#endif
    {
        std::lock_guard lock(impl_->capture_wait_mu);
        impl_->frame_request = Impl::FrameRequest::none;
        impl_->forced_requested_s = 0.0;
        impl_->prior_capture_started_s = 0.0;
        impl_->prior_capture_finished_s = 0.0;
        impl_->prior_capture_periodic = false;
    }
    {
        std::lock_guard lock(impl_->send_mu);
        if (impl_->ws != INVALID_SOCKET) closesocket(impl_->ws);
        impl_->ws = INVALID_SOCKET;
    }
    if (impl_->hub_proc) {
        const auto path = ecu::win::app_dir() / L"app-endpoint";
        const auto expected = child_endpoint(impl_->hub_proc, impl_->hub_port);
        ecu::win::Handle marker(CreateFileW(path.c_str(), GENERIC_READ | DELETE | READ_CONTROL,
            FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        char bytes[97]{};
        DWORD count = 0;
        const bool same_marker = !expected.empty() && marker && ecu::win::current_user_only(marker.h) &&
            ReadFile(marker.h, bytes, sizeof(bytes), &count, nullptr) &&
            std::string_view(bytes, count) == expected;
        TerminateProcess(impl_->hub_proc, 0);
        if (WaitForSingleObject(impl_->hub_proc, 2000) == WAIT_OBJECT_0 && same_marker) {
            // Mark the verified file handle for deletion. A replacement stays intact.
            FILE_DISPOSITION_INFO remove{TRUE};
            SetFileInformationByHandle(marker.h, FileDispositionInfo, &remove, sizeof(remove));
        }
        CloseHandle(impl_->hub_proc);
        impl_->hub_proc = nullptr;
    }
    std::lock_guard lock(impl_->mu);
    impl_->status = "已断开";
    impl_->target = nullptr;
    impl_->target_pid = 0;
    impl_->input_window = nullptr;
    impl_->input_pid = 0;
    impl_->display = nullptr;
    impl_->display_bounds = {};
    impl_->display_device.clear();
    impl_->executor.set_display_scope(nullptr);
    impl_->target_app.clear();
    impl_->preview_bgra.clear();
    impl_->preview_dib.reset();
    impl_->sent_frames.clear();
    impl_->revoke_live_locked();
    impl_->live_allowed = false;
    impl_->live_note.clear();
    impl_->live_transcript.clear();
    impl_->live_reply_audio_frames = 0;
    impl_->hold_reason.clear();
    impl_->last_seq = 0;
    impl_->frame_edge = {};
    impl_->rejected_encoded_seq_for_test = 0;
    impl_->last_w = impl_->last_h = 0;
    impl_->last_capture_ms = impl_->last_action_ms = 0;
    impl_->capture_backend.clear();
    impl_->cfg.low_latency_window = false;
    impl_->hub_port = 0;
    impl_->last_controls = {};
    impl_->transient_hold_streak = 0;
    impl_->transient_hold_since = {};
    impl_->display_capture_attempts = impl_->display_capture_completions = 0;
    impl_->display_capture_last_transient.clear();
    impl_->pending_forced_frame.store(false);
    impl_->paused.store(false);
#ifdef WPIN_HAS_RTC
    impl_->visual_note.clear();
    impl_->visual_verified = 0;
#endif
}

bool ClientSession::is_connected() const { return impl_->connected.load(); }
int ClientSession::hub_port() const { return impl_->hub_port; }

void ClientSession::set_mode(const std::string& mode) {
    std::lock_guard lock(impl_->mu);
    impl_->cfg.mode = mode;
}

void ClientSession::set_quality(int max_edge, float jpeg_quality) {
    std::lock_guard lock(impl_->mu);
    impl_->cfg.max_edge = max_edge;
    impl_->cfg.jpeg_quality = jpeg_quality;
}

void ClientSession::set_decorative_pointer_overlay(HWND hwnd) {
    impl_->display_capturer.set_decorative_pointer_overlay(hwnd);
}

void ClientSession::set_decorative_overlays(const std::vector<HWND>& hwnds) {
    impl_->display_capturer.set_decorative_overlays(hwnds);
}

void ClientSession::set_confirmations(bool enabled) {
    std::lock_guard lock(impl_->mu);
    impl_->cfg.confirmations = enabled;
}

void ClientSession::set_max_refusals(int n) {
    n = std::clamp(n, 1, 20);
    {
        std::lock_guard lock(impl_->mu);
        impl_->cfg.max_refusals = n;
    }
    ecu::json::Value d = ecu::json::Value::object();
    d["max_consecutive_refusals"] = n;
    impl_->send_env("session.settings", std::move(d));
}

bool ClientSession::send_task(const std::string& text, const std::string& provider_override) {
    if (!impl_->connected.load() || impl_->paused.load()) return false;
#ifdef WPIN_HAS_RTC
    if (snapshot(false).visual_enabled) {
        std::string error;
        const bool started = start_visual_task(text, provider_override, error);
        if (!started && on_error) on_error(error);
        return started;
    }
#endif
    uint32_t after_seq = 0;
    {
        std::lock_guard lock(impl_->mu);
        after_seq = impl_->last_seq;
    }
    const double after_ts = steady_s();
    impl_->request_frame(Impl::FrameRequest::immediate);
    ecu::json::Value d = ecu::json::Value::object();
    d["text"] = text;
    d["fresh_frame_after"] = after_ts;
    d["fresh_frame_after_seq"] = static_cast<int64_t>(after_seq);
    if (!provider_override.empty()) d["provider"] = provider_override;
    return impl_->send_env("input.text.append", std::move(d));
}

bool ClientSession::send_reply(const std::string& reply_to, const std::string& text) {
    if (!impl_->connected.load() || impl_->paused.load() || reply_to.empty()) return false;
#ifdef WPIN_HAS_RTC
    std::string context, provider;
    {
        std::lock_guard lock(impl_->mu);
        if (impl_->visual_reply_id == reply_to && impl_->visual_ready) {
            context = impl_->visual_reply_context;
            provider = impl_->visual_reply_provider;
        } else if (!impl_->visual_epoch.empty()) return false;
    }
    if (!context.empty()) {
        std::string error;
        return start_visual_task(context + "\n用户回答：" + text, provider, error);
    }
#endif
    ecu::json::Value d = ecu::json::Value::object();
    d["reply_to"] = reply_to;
    d["text"] = text;
    return impl_->send_env("input.text.append", std::move(d));
}

bool ClientSession::start_live(const LiveOptions& options, std::string& error) {
    const auto vendor = options.provider.substr(0, options.provider.find(':'));
    if ((vendor != "gemini-live" && vendor != "gemini-duplex" && vendor != "openai-realtime" &&
         vendor != "qwen-realtime" && options.provider != "fake:loopback") ||
        (options.microphone.empty() && options.provider != "fake:loopback")) {
        error = "请选择实时模型和麦克风。";
        return false;
    }
    std::lock_guard lock(impl_->mu);
    if (impl_->display || !impl_->live_allowed || !impl_->connected.load() || impl_->paused.load() ||
        !impl_->target_is_available() || !impl_->hold_reason.empty() || !impl_->last_seq) {
        error = "请先连接可用的单窗口共享。";
        return false;
    }
#ifdef WPIN_HAS_RTC
    if (!impl_->visual_epoch.empty()) {
        error = "请先关闭实时视觉控制。";
        return false;
    }
#endif
    if (impl_->live) {
        error = "实时协作已经启动。";
        return false;
    }
    if (options.allow_control && (impl_->cfg.mode != "background" || vendor == "gemini-duplex" ||
        options.provider == "fake:loopback")) {
        error = "协作操控仅支持单窗口后台共享与支持工具的模型。";
        return false;
    }
    const auto serial = ++impl_->live_serial;
    impl_->live = Impl::LiveRun{serial, "live_" + ecu::crypto::random_hex(12), options, true, false, false};
    impl_->live_note.clear();
    impl_->live_transcript.clear();
    impl_->live_reply_audio_frames = 0;
    impl_->capture_wake.notify_all();
    return true;
}

void ClientSession::stop_live() {
    std::lock_guard lock(impl_->mu);
    impl_->revoke_live_locked();
    impl_->capture_wake.notify_all();
}

bool ClientSession::direct_visual_for_test() const {
#ifdef WPIN_HAS_RTC
    return impl_->direct_visual;
#else
    return false;
#endif
}

double ClientSession::combined_cpu_ms_for_test() const {
    if (!impl_->cfg.record_frame_backend_for_test || !impl_->hub_proc) return -1;
    double total = 0;
    for (auto process : {GetCurrentProcess(), impl_->hub_proc}) {
        FILETIME created{}, exited{}, system{}, user{};
        if (!GetProcessTimes(process, &created, &exited, &system, &user)) return -1;
        for (auto time : {system, user})
            total += ((uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime) / 10000.0;
    }
    return total;
}

bool ClientSession::realtime_visual_available() {
#ifdef WPIN_HAS_RTC
    return true;
#else
    return false;
#endif
}

bool ClientSession::set_realtime_visual(bool enabled, std::string& error) {
#ifdef WPIN_HAS_RTC
    std::lock_guard lock(impl_->mu);
    if (!enabled) {
        impl_->invalidate_visual_locked();
        impl_->visual_note.clear();
        impl_->request_frame();
        return true;
    }
    if (!impl_->visual_epoch.empty()) return true;
    const bool mode_ok = impl_->display
        ? (impl_->cfg.mode == "drive" && impl_->cfg.drive_allowed)
        : (impl_->cfg.mode == "background" || impl_->cfg.mode == "auto" ||
           (impl_->cfg.mode == "drive" && impl_->cfg.drive_allowed));
    if (!impl_->connected.load() || impl_->paused.load() || !impl_->target_is_available() ||
        !impl_->hold_reason.empty() || !mode_ok ||
        !impl_->last_seq || impl_->live || impl_->visual_task_running.load()) {
        error = "请先连接可共享的窗口或屏幕（前台操作需已授权），并结束实时协作。";
        return false;
    }
    impl_->visual_epoch = "video_" + ecu::crypto::random_hex(16);
    impl_->visual_verified = 0;
    impl_->visual_ready = false;
    impl_->visual_latest = {};
    impl_->visual_latest_at = 0;
    impl_->visual_cancel.store(false);
    impl_->visual_note = impl_->direct_visual ? "正在建立本机 JPEG 直连。" : "正在建立本机 H.264 WebRTC 连接。";
    impl_->request_frame();
    return true;
#else
    if (!enabled) return true;
    error = "当前构建未启用 WebRTC。";
    return false;
#endif
}

bool ClientSession::start_visual_task(std::string text, std::string provider, std::string& error) {
#ifdef WPIN_HAS_RTC
    if (impl_->visual_task_running.load()) {
        error = "请先结束当前实时视觉任务。";
        return false;
    }
    if (impl_->visual_task.joinable()) impl_->visual_task.join();
    std::lock_guard lock(impl_->mu);
    if (!impl_->visual_ready || !impl_->connected.load() || impl_->paused.load() || !impl_->hold_reason.empty()) {
        error = "实时视觉正在等待可验证的画面。";
        return false;
    }
    if (provider.empty()) provider = impl_->cfg.provider;
    const auto vendor = provider.substr(0, provider.find(':'));
    if (vendor != "openai" && vendor != "ollama" && vendor != "openrouter" &&
        vendor != "deepseek" && vendor != "openai-compatible" && vendor != "fake") {
        error = "请选择支持实时视觉的任务模型。";
        return false;
    }
    if (text.find_first_not_of(" \r\n\t") == std::string::npos) {
        error = "请输入任务内容。";
        return false;
    }
    impl_->visual_reply_id.clear();
    impl_->visual_reply_context.clear();
    impl_->visual_cancel.store(false);
    impl_->visual_task_running.store(true);
    const auto id = "video-" + std::to_string(++impl_->visual_task_serial);
    const auto epoch = impl_->visual_epoch;
    const uint32_t min_seq = impl_->last_seq;
    const double min_at = steady_s();
    impl_->request_frame(Impl::FrameRequest::immediate);
    impl_->visual_task = std::thread([this, id, epoch, min_seq, min_at, text = std::move(text), provider = std::move(provider)]() mutable {
        impl_->run_visual_task(id, std::move(text), std::move(provider), epoch, min_seq, min_at);
    });
    return true;
#else
    (void)text;
    (void)provider;
    error = "当前构建未启用 WebRTC。";
    return false;
#endif
}

bool ClientSession::visual_step_for_test(const std::string& line, std::string& error) {
#ifdef WPIN_HAS_RTC
    std::string epoch;
    uint64_t seq = 0;
    {
        std::lock_guard lock(impl_->mu);
        epoch = impl_->visual_epoch;
        seq = impl_->visual_latest.seq;
    }
    if (!seq) { error = "missing_frame"; return false; }
    return impl_->send_visual_action(line, seq, epoch, error);
#else
    (void)line;
    error = "no_webrtc";
    return false;
#endif
}

void ClientSession::approve_confirm(const std::string& confirm_id, bool allow) {
    ecu::json::Value d = ecu::json::Value::object();
    d["confirm_id"] = confirm_id;
    d["approved"] = allow;
    impl_->send_env("confirm.reply", std::move(d));
}

void ClientSession::emergency_stop(const char* reason) {
    impl_->arbiter.request_stop();
    impl_->arbiter.arm_takeover_detection(false);
    impl_->paused.store(true);
    impl_->live_audio.revoke();
    impl_->stop_pending.store(true);
    {
        std::lock_guard lock(impl_->mu);
        impl_->status = std::string("已急停: ") + (reason ? reason : "user_stop");
        impl_->revoke_live_locked();
#ifdef WPIN_HAS_RTC
        impl_->invalidate_visual_locked();
#endif
    }
    impl_->capture_wake.notify_all();
    if (on_emergency_stop) on_emergency_stop(reason ? reason : "user_stop");
}

bool ClientSession::at_frame_edge_for_test(bool before_verify, std::function<void(uint32_t)> callback) {
    std::lock_guard lock(impl_->mu);
    if (!impl_->cfg.record_frame_backend_for_test || impl_->frame_edge || !impl_->running.load()) return false;
    impl_->edge_before_verify = before_verify;
    impl_->frame_edge = std::move(callback);
    return true;
}

std::optional<FrameDiagnostics> ClientSession::frame_diagnostics_for_test(uint64_t seq) const {
    std::lock_guard lock(impl_->mu);
    const auto& frames = impl_->sent_frames;
    const auto match = std::find_if(frames.rbegin(), frames.rend(), [&](const auto& frame) {
        return frame.seq == seq;
    });
    return match == frames.rend() ? std::nullopt : match->diagnostics;
}

SessionSnapshot ClientSession::snapshot(bool include_preview) const {
    SessionSnapshot s;
    std::lock_guard lock(impl_->mu);
    s.connected = impl_->connected.load();
    s.paused = impl_->paused.load();
    s.privacy_held = !impl_->hold_reason.empty();
    s.hold_reason = impl_->hold_reason;
    s.status = impl_->status;
    s.target_app = impl_->target_app;
    s.last_seq = impl_->last_seq;
    s.rejected_encoded_seq_for_test = impl_->rejected_encoded_seq_for_test;
    s.width = impl_->last_w;
    s.height = impl_->last_h;
    s.last_capture_ms = impl_->last_capture_ms;
    s.last_action_ms = impl_->last_action_ms;
    s.capture_backend = impl_->capture_backend;
    s.display_capture_attempts = impl_->display_capture_attempts;
    s.display_capture_completions = impl_->display_capture_completions;
    s.display_capture_last_transient = impl_->display_capture_last_transient;
    if (impl_->cfg.record_frame_backend_for_test && impl_->display) {
        s.display_capture_stage = impl_->display_capturer.capture_stage_for_test();
        s.display_capture_window_index = impl_->display_capturer.capture_window_index_for_test();
    }
    s.low_latency_window = s.connected && impl_->cfg.low_latency_window;
    s.live_allowed = impl_->live_allowed;
    s.live_connecting = impl_->live && impl_->live->pending;
    s.live_active = impl_->live && impl_->live->on;
    s.live_note = impl_->live_note;
    s.live_transcript = impl_->live_transcript;
    s.live_reply_audio_frames = impl_->live_reply_audio_frames;
#ifdef WPIN_HAS_RTC
    s.visual_enabled = !impl_->visual_epoch.empty();
    s.visual_ready = impl_->visual_ready;
    s.visual_note = impl_->visual_note;
    s.visual_verified_frames = impl_->visual_verified;
#endif
    if (include_preview && s.connected && !s.paused && !s.privacy_held) {
        if (impl_->preview_dib) {
            const auto* bytes = impl_->preview_dib.get();
            s.last_preview_bgra.assign(bytes, bytes + size_t(s.width) * s.height * 4);
        } else s.last_preview_bgra = impl_->preview_bgra;
    }
    return s;
}

}  // namespace wpin::client

#endif
