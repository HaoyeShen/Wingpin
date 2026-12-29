#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace ecu::planner {

// No wire strings, action parameters, labels, provider data or session IDs
// may enter telemetry. Map both old clients and new structured hints here.
enum class Refusal {
    none, stale_target, window_changed, bounds, table, sequence, geometry, region,
    focus, identity, disabled, guard, scope, route, privacy, blocked, interrupted,
    invalid_command, empty_output, model_error, no_frame, unconfirmed, takeover
};

inline const char* refusal_code(Refusal c) {
    switch (c) {
        case Refusal::none: return "none";
        case Refusal::stale_target: return "stale_target";
        case Refusal::window_changed: return "stale_target.window";
        case Refusal::bounds: return "stale_target.bounds";
        case Refusal::table: return "stale_table";
        case Refusal::sequence: return "stale_frame.sequence";
        case Refusal::geometry: return "stale_frame.geometry";
        case Refusal::region: return "stale_target.region";
        case Refusal::focus: return "stale_target.focus";
        case Refusal::identity: return "stale_target.identity";
        case Refusal::disabled: return "element_disabled";
        case Refusal::guard: return "address_guard";
        case Refusal::scope: return "off_target";
        case Refusal::route: return "route_refused";
        case Refusal::privacy: return "privacy";
        case Refusal::blocked: return "refused";
        case Refusal::interrupted: return "interrupted";
        case Refusal::invalid_command: return "invalid_command";
        case Refusal::empty_output: return "empty_output";
        case Refusal::model_error: return "model_error";
        case Refusal::no_frame: return "no_frame";
        case Refusal::unconfirmed: return "unconfirmed";
        case Refusal::takeover: return "takeover";
    }
    return "unknown";
}

inline Refusal classify_refusal(std::string_view error, std::string_view hint = {}) {
    using R = Refusal;
    if (error.starts_with("press_unconfirmed") || error == "replacement_unverified" ||
        error == "selection_unverified") return R::unconfirmed;
    if (error == "user_mouse_takeover" || error == "user_key_takeover" ||
        error == "user_input_takeover") return R::takeover;
    if (error.starts_with("stale_table")) return R::table;
    if (error.starts_with("stale_frame")) {
        if (error.find("隐私") != error.npos) return R::privacy;
        if (error.find("尺寸") != error.npos) return R::geometry;
        if (error.find("地址栏") != error.npos) return R::guard;
        return R::sequence;
    }
    if (error.starts_with("stale_target")) {
        if (hint == "sequence") return R::sequence;
        if (hint == "region") return R::region;
        if (hint == "table") return R::table;
        if (hint == "bounds" || error.find("outside") != error.npos ||
            error.find("no visible target window at this point") != error.npos) return R::bounds;
        if (hint == "geometry" || hint == "display changed" || hint == "capture changed" ||
            error.find("geometry changed") != error.npos || error.find("capture changed") != error.npos) return R::geometry;
        if (hint == "address_unverified" || error.find("browser address") != error.npos) return R::guard;
        if (hint == "focus" || hint == "selection changed or could not be read" ||
            error.find("focus") != error.npos || error.find("foreground") != error.npos) return R::focus;
        if (hint == "window" || hint == "window changed or is no longer visible" ||
            error.find("window") != error.npos) return R::window_changed;
        if (hint == "identity" || hint == "element gone" || hint == "element in another process" ||
            hint == "role changed" || hint == "label changed" || hint == "frame unknown" ||
            hint == "frame changed" || error.find("identity changed") != error.npos) return R::identity;
        return R::stale_target;
    }
    if (error.starts_with("element_disabled")) return R::disabled;
    if (error.starts_with("off_target") || error.starts_with("no_target_app")) return R::scope;
    if (error.starts_with("no_frame_mapping") || error.starts_with("window coordinates")) return R::geometry;
    if (error.starts_with("bad_command")) return R::invalid_command;
    if (error.starts_with("ax_focus_failed")) return R::focus;
    if (error == "interrupted" || error == "cancelled") return R::interrupted;
    return R::blocked;
}

struct TurnMetrics {
    using Clock = std::chrono::steady_clock;
    using Stamp = Clock::time_point;
    Stamp start{}, request{}, batch{}, last_result{}, previous_batch{}, previous_result{};
    int preflight_retry = 0, connection_reused = -1;
    double dispatch_ms = -1, batch_gap_ms = -1, decision_ms = -1;
    double observe_ms = 0, ax_ms = 0, ttft_ms = -1, line_ms = -1, llm_ms = 0;
    double exec_ms = 0, fb_ms = 0, first_ms = -1, last_ms = -1, gap_ms = -1;
    int commands = 0, attempts = 0, macros = 0, requests = 0, reused = 0;
    int quote_offer = 0, quote_attempts = 0, native_attempts = 0, native_types = 0;
    int batch_hit = 0, input_tokens = -1, cached_tokens = -1, output_tokens = -1;
    Refusal reason = Refusal::none;

    static double ms(Stamp from, Stamp to = Clock::now()) {
        return std::chrono::duration<double, std::milli>(to - from).count();
    }
    void token(std::string_view text) {
        if (ttft_ms < 0 && !text.empty()) ttft_ms = ms(request);
    }
    void fail(Refusal why) {
        if (reason == Refusal::none) reason = why;
    }
    void record_action(Stamp sent, double before_fb, bool delivered) {
        const auto end = Clock::now();
        exec_ms += std::max(0.0, ms(sent, end) - (fb_ms - before_fb));
        ++attempts;
        if (!delivered) return;
        if (++commands == 1) {
            batch = sent;
            dispatch_ms = ms(start, sent);
            if (previous_batch != Stamp{}) batch_gap_ms = ms(previous_batch, sent);
            if (previous_result != Stamp{}) decision_ms = ms(previous_result, sent);
            first_ms = ms(sent, end);
        }
        last_result = end;
        last_ms = ms(batch, end);
        if (commands > 1) gap_ms = (last_ms - first_ms) / (commands - 1);
    }
    // The model stream calls the executor synchronously. Subtract those
    // intervals so a slow UI is never counted as slow model generation.
    int format(char* buffer, size_t capacity, int turn) const {
        return std::snprintf(buffer, capacity,
            "ecu-turn turn=%d model=%d observe_ms=%.3f ax_ms=%.3f ttft_ms=%.3f line_ms=%.3f "
            "llm_ms=%.3f exec_ms=%.3f fb_ms=%.3f turn_ms=%.3f cmds_in_batch=%d attempts=%d "
            "macros=%d first_result_ms=%.3f last_result_ms=%.3f mean_gap_ms=%.3f "
            "preflight_retry=%d dispatch_ms=%.3f batch_gap_ms=%.3f decision_ms=%.3f "
            "requests=%d session_reuse=%d net_reuse=%d quote_offer=%d quote_attempts=%d native_refs=%d native_types=%d "
            "batch_hit=%d input_tokens=%d cached_tokens=%d output_tokens=%d refusal_code=%s\n",
            turn, request != Stamp{}, observe_ms, ax_ms, ttft_ms, line_ms, llm_ms,
            exec_ms, fb_ms, ms(start), commands, attempts, macros, first_ms, last_ms,
            gap_ms, preflight_retry, dispatch_ms, batch_gap_ms, decision_ms,
            requests, reused, connection_reused, quote_offer, quote_attempts, native_attempts, native_types,
            batch_hit, input_tokens, cached_tokens, output_tokens, refusal_code(reason));
    }
};

}  // namespace ecu::planner

