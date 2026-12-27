#pragma once

#include "ecu_json.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ecu::live {

struct LiveCallbacks {
    std::function<void(const std::string& type, const ecu::json::Value& data)> emit;
    std::function<bool(const std::vector<std::string>& lines, std::string& detail_out)> act_lines;
    std::function<void(const std::string& op, const std::string& text, std::string& reply_out)> task_op;
    std::function<bool()> privacy_held;
#ifdef _WIN32
    std::function<bool(uint64_t)> frame_current;
    // Never block the socket reader on a command ACK or confirmation.
    std::function<void(std::string, uint64_t, std::string, std::shared_ptr<std::atomic_bool>,
                       std::function<void(bool)>)> run_tool;
#endif
    // 24 kHz, mono, signed little-endian PCM16. Only sent on explicit opt-in.
    std::function<void(const uint8_t*, size_t)> voice;
    std::function<std::string()> latest_jpeg_b64;
};

/// Native C++20/ObjC++ Live collaboration session controller.
/// Supports `fake:*`, `gemini-live:*` (BidiGenerateContent WebSocket),
/// and `openai-realtime:*` / `qwen-realtime:*` WebSockets over NSURLSessionWebSocketTask.
class LiveController {
public:
    explicit LiveController(LiveCallbacks cb);
    ~LiveController();

    LiveController(const LiveController&) = delete;
    LiveController& operator=(const LiveController&) = delete;

    /// Starts or switches a Live session; emits `live.state` asynchronously or synchronously.
#ifdef _WIN32
    void start(const std::string& provider_spec, bool speak, const std::string& live_id = "", bool control = false);
#else
    void start(const std::string& provider_spec, bool speak, const std::string& live_id = "");
#endif

    /// Stops any active Live session and emits `live.state` with `on: false`.
    void stop(bool notify = true, const std::string& error_reason = "");

    /// Feeds incoming binary media frame (0x01 JPEG or 0x04 Live PCM16 audio) to an active session.
#ifdef _WIN32
    void push_media(uint8_t kind, const uint8_t* payload, size_t len, uint64_t seq = 0, bool changed = true);
    void request_fresh_image();
#else
    void push_media(uint8_t kind, const uint8_t* payload, size_t len);
#endif

    // Called after a privacy transition, outside the session's state lock.
    void discard_pending_media();
    bool is_active() const;
    std::string active_provider() const;

private:
    struct Impl;
    // NSURLSession callbacks lock a weak reference and verify the generation.
    std::shared_ptr<Impl> impl_;
};

}  // namespace ecu::live
