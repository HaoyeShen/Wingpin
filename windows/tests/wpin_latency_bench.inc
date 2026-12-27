static std::atomic_bool double_seen{false};
static bool test_double_escape() {
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"WPIN_LAB_ESC", value, 2)==1 && value[0]==L'1';
}
// Used by the native E2E harness in a separate, single-window latency run.
constexpr unsigned kLatencySamples = 20;
constexpr double kLatencyTargetMs = 50;
constexpr int kLatencyTarget10Ms = 10;
constexpr int kLatencyTarget20Ms = 20;

struct LatencyFrame {
    int64_t sequence = 0;
    int width = 0, height = 0;
    double received_at = 0;
    std::string jpeg;
};

std::optional<LatencyFrame> latency_observe(int port, int64_t after = 0,
                                            int timeout_ms = 10000, HANDLE stop = nullptr) {
    auto request = ecu::json::Value::object();
    request["op"] = "observe";
    if (after > 0) {
        request["if_seq"] = after;
        request["wait_ms"] = 35;
    }
    double arrived = 0;
    const auto response = screen_request(port, request, &arrived, timeout_ms, stop);
    const auto* value = response ? response->get("value") : nullptr;
    if (!value) return {};
    const auto* seq = value->get("seq");
    const auto* width = value->get("width");
    const auto* height = value->get("height");
    const auto* jpeg = value->get("jpeg");
    if (!seq || !width || !height || !jpeg || !jpeg->is_string() || seq->as_int() <= after ||
        width->as_int() < 8 || height->as_int() < 8 || width->as_int() > 8192 || height->as_int() > 8192) return {};
    return LatencyFrame{seq->as_int(), static_cast<int>(width->as_int()), static_cast<int>(height->as_int()),
                        arrived, jpeg->as_string()};
}

struct FixtureColorReader {
    Microsoft::WRL::ComPtr<IWICImagingFactory> factory;

    FixtureColorReader() {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(factory.GetAddressOf()));
    }

    std::optional<std::array<BYTE, 100>> patch(const LatencyFrame& frame, POINT at) const {
        using Microsoft::WRL::ComPtr;
        if (!factory || frame.jpeg.empty() || frame.jpeg.size() > 16 * 1024 * 1024 ||
            at.x < 2 || at.y < 2 || at.x + 2 >= frame.width || at.y + 2 >= frame.height) return {};
        constexpr DWORD format = CRYPT_STRING_BASE64 | CRYPT_STRING_STRICT;
        const DWORD text_len = static_cast<DWORD>(frame.jpeg.size());
        DWORD bytes = 0;
        if (!CryptStringToBinaryA(frame.jpeg.data(), text_len, format, nullptr, &bytes, nullptr, nullptr) || !bytes)
            return {};
        std::vector<BYTE> jpeg(bytes);
        if (!CryptStringToBinaryA(frame.jpeg.data(), text_len, format, jpeg.data(), &bytes, nullptr, nullptr)) return {};
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> bitmap;
        ComPtr<IWICFormatConverter> conversion;
        UINT w = 0, h = 0;
        if (FAILED(factory->CreateStream(stream.GetAddressOf())) || FAILED(stream->InitializeFromMemory(jpeg.data(), bytes)) ||
            FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                    decoder.GetAddressOf())) ||
            FAILED(decoder->GetFrame(0, bitmap.GetAddressOf())) || FAILED(bitmap->GetSize(&w, &h)) ||
            w != static_cast<UINT>(frame.width) || h != static_cast<UINT>(frame.height) ||
            FAILED(factory->CreateFormatConverter(conversion.GetAddressOf())) ||
            FAILED(conversion->Initialize(bitmap.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                          nullptr, 0.0, WICBitmapPaletteTypeCustom))) return {};
        const WICRect rect{at.x - 2, at.y - 2, 5, 5};
        std::array<BYTE, 100> pixels{};
        if (FAILED(conversion->CopyPixels(&rect, 20, static_cast<UINT>(pixels.size()), pixels.data()))) return {};
        return pixels;
    }

    int stage(const LatencyFrame& frame, POINT at) const {
        const auto pixels = patch(frame, at);
        if (!pixels) return -1;
        int initial = 0, active = 0;
        for (size_t i = 0; i < pixels->size(); i += 4) {
            const auto b = (*pixels)[i], g = (*pixels)[i + 1], r = (*pixels)[i + 2];
            initial += b > 19 && b < 87 && g < 62 && r < 58;
            active += b > 155 && r > 68 && r < 160 && g < 80;
        }
        return initial >= 23 ? 0 : active >= 23 ? 1 : -1;
    }
};

bool verify_codec_boundary(ClientSession& session, const ScreenFixture& fixture, bool realtime,
                           bool expect_x264, bool expect_turbo, ecu::json::Value& result) {
    constexpr int note_id = 201;
    const auto note = fixture.owned_control_center(note_id);
    const auto reference = fixture.owned_control_center(101);
    RECT bounds{};
    if (!note || !reference || !GetWindowRect(fixture.window, &bounds)) return false;
    const FixtureColorReader decoder;
    const auto black = [&](const LatencyFrame& frame, POINT point) -> std::optional<bool> {
        SessionSnapshot size;
        size.width = frame.width;
        size.height = frame.height;
        const auto at = screen_frame_point(bounds, size, point);
        const auto pixels = at ? decoder.patch(frame, *at) : std::nullopt;
        if (!pixels) return {};
        for (size_t i = 0; i < pixels->size(); i += 4) {
            if ((*pixels)[i] > 4 || (*pixels)[i + 1] > 4 || (*pixels)[i + 2] > 4) return false;
        }
        return true;
    };
    const auto is_verified_frame = [&](const LatencyFrame& frame) {
        const auto diag = session.frame_diagnostics_for_test(frame.sequence);
        if (!diag || diag->timing.jpeg_turbo_applied != expect_turbo ||
            diag->timing.rtc_x264_applied != expect_x264) return false;
        if (!realtime || session.direct_visual_for_test())
            return diag->timing.rtc_packet_bytes == 0 && diag->timing.rtp_received_s == 0;
        return diag->timing.rtc_packet_bytes > 0 && diag->timing.rtp_received_s > 0 &&
               diag->timing.decoded_ready_s >= diag->timing.rtp_received_s;
    };
    result["route"] = realtime ? (session.direct_visual_for_test() ? "jpeg" : "webrtc") : "background";
    result["expect_turbo"] = expect_turbo;
    result["expect_x264"] = expect_x264;
    const auto initial = latency_observe(session.hub_port(), 0, 400);
    const bool initially_visible = initial && is_verified_frame(*initial) && black(*initial, *note) == false;
    result["initially_visible"] = initially_visible;
    if (!initially_visible) return false;

    // An observation can arrive with the NEXT frame already being encoded.
    // Separate the between-frames test from both in-flight races. Do not skip
    // any newer frame, even one that would normally be superseded.
    uint32_t edge = 0;
    const auto change_password = [&](WPARAM mode, bool during_encode = false) {
        auto completed = std::make_shared<std::atomic<int64_t>>(0);
        auto apply = [hwnd = fixture.window, completed, mode](uint32_t sequence) {
            DWORD_PTR applied = 0;
            const auto ok = SendMessageTimeoutW(hwnd, WM_APP + 201, mode, 0,
                                   SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &applied) && applied == 1;
            completed->store(ok ? int64_t(sequence) : -1);
        };
        if (realtime) {
            if (!session.at_frame_edge_for_test(during_encode, apply)) return false;
        } else apply(session.snapshot(false).last_seq);
        if (!wait_for(2000, [&] { return completed->load() != 0; }) || completed->load() < 1) return false;
        edge = static_cast<uint32_t>(completed->load());
        return true;
    };
    if (!change_password(1)) return false;
    const HWND edit = GetDlgItem(fixture.window, note_id);
    const bool password_applied = wait_for(2000, [&] {
        DWORD_PTR value = 0;
        return edit && SendMessageTimeoutW(edit, EM_GETPASSWORDCHAR, 0, 0,
                                           SMTO_ABORTIFHUNG, 30, &value) && value == L'*';
    });
    result["native_password_applied"] = password_applied;
    if (!password_applied) return false;

    // Start after the latest started frame; any later verified frame must reflect the new password style.
    auto after = std::max<int64_t>(initial->sequence, edge);
    result["mask_after_seq"] = static_cast<int64_t>(edge);
    unsigned masked = 0;
    const auto cutoff = GetTickCount64() + 2000;
    while (masked < 4 && GetTickCount64() < cutoff) {
        if (auto frame = latency_observe(session.hub_port(), after, 350)) {
            after = frame->sequence;
            const bool codec_verified = is_verified_frame(*frame);
            const bool note_black = black(*frame, *note) == true;
            const bool reference_visible = black(*frame, *reference) == false;
            if (!codec_verified || !note_black || !reference_visible) {
                result["failed_frame_sequence"] = frame->sequence;
                result["failed_frame_codec_verified"] = codec_verified;
                const auto failed_state = session.snapshot(false);
                result["failed_visual_ready"] = failed_state.visual_ready;
                result["failed_visual_enabled"] = failed_state.visual_enabled;
                result["failed_privacy_held"] = failed_state.privacy_held;
                result["failed_latest_capture_seq"] = static_cast<int64_t>(failed_state.last_seq);
                if (const auto diag = session.frame_diagnostics_for_test(frame->sequence)) {
                    result["failed_has_diagnostics"] = true;
                    result["failed_x264"] = diag->timing.rtc_x264_applied;
                    result["failed_turbo"] = diag->timing.jpeg_turbo_applied;
                    result["failed_packet_bytes"] = static_cast<int64_t>(diag->timing.rtc_packet_bytes);
                    result["failed_capture_started_s"] = diag->timing.source_started_s;
                    result["failed_rtp_s"] = diag->timing.rtp_received_s;
                    result["failed_decode_s"] = diag->timing.decoded_ready_s;
                } else result["failed_has_diagnostics"] = false;
                result["failed_frame_note_black"] = note_black;
                result["failed_frame_reference_visible"] = reference_visible;
                break;
            }
            ++masked;
        }
    }
    result["masked_frames"] = static_cast<int64_t>(masked);

    if (masked != 4) return false;
    if (!change_password(0)) return false;
    const bool password_cleared = wait_for(2000, [&] {
        DWORD_PTR value = 0;
        return edit && SendMessageTimeoutW(edit, EM_GETPASSWORDCHAR, 0, 0,
                                           SMTO_ABORTIFHUNG, 30, &value) && value == 0;
    });
    result["native_password_cleared"] = password_cleared;
    if (!password_cleared) return false;
    after = std::max<int64_t>(after, edge);
    unsigned post_clear_frames = 0;
    const bool restored = wait_for(2000, [&] {
        const auto frame = latency_observe(session.hub_port(), after, 350);
        if (!frame) return false;
        after = frame->sequence;
        ++post_clear_frames;
        const bool codec_ok = is_verified_frame(*frame);
        const auto note_black = black(*frame, *note);
        const auto reference_black = black(*frame, *reference);
        if (codec_ok && note_black == false && reference_black == false) return true;
        result["clear_codec_verified"] = codec_ok;
        result["clear_patch_read"] = note_black.has_value() && reference_black.has_value();
        result["clear_note_black"] = note_black.value_or(false);
        result["clear_reference_black"] = reference_black.value_or(false);
        result["clear_native_password_style"] = (GetWindowLongPtrW(edit, GWL_STYLE) & ES_PASSWORD) != 0;
        if (const auto diag = session.frame_diagnostics_for_test(frame->sequence)) {
            result["clear_nv12"] = diag->timing.jpeg_nv12_applied;
            result["clear_x264"] = diag->timing.rtc_x264_applied;
            result["clear_turbo"] = diag->timing.jpeg_turbo_applied;
        }
        return false;
    });
    result["post_clear_frames_observed"] = static_cast<int64_t>(post_clear_frames);
    result["restored_after_clear"] = restored;
    if (!restored) {
        result["clear_visual_enabled"] = session.snapshot(false).visual_enabled;
        return false;
    }

    wchar_t race[2]{};
    if (realtime && GetEnvironmentVariableW(L"WPIN_BENCH_MASK_RACE", race, 2) == 1 &&
        (race[0] == L'1' || race[0] == L'2')) {
        const bool after_encode = race[0] == L'2';
        result["race_after_encode"] = after_encode;
        if (!session.snapshot(false).visual_ready || !change_password(after_encode ? 1 : 2, after_encode)) return false;
        const bool revoked = wait_for(2000, [&] {
            const auto state = session.snapshot(false);
            return !state.visual_enabled && !state.visual_ready &&
                   state.visual_note == "隐私保护已暂停实时视觉。";
        });
        result["race_visual_revoked"] = revoked;
        result["race_visual_enabled"] = session.snapshot(false).visual_enabled;
        result["race_password_style"] = (GetWindowLongPtrW(edit, GWL_STYLE) & ES_PASSWORD) != 0;
        if (!revoked) return false;
        if (after_encode) {
            const auto rejected = session.snapshot(false).rejected_encoded_seq_for_test;
            result["injected_seq"] = static_cast<int64_t>(edge);
            result["rejected_seq"] = static_cast<int64_t>(rejected);
            // observe waits at most 35 ms at the Hub. Retry only empty replies
            // while privacy is held, never skip a returned image.
            std::optional<LatencyFrame> first;
            wait_for(2000, [&] {
                first = latency_observe(session.hub_port(), edge - 1, 350);
                return first.has_value();
            });
            result["first_recovery_seq"] = first ? first->sequence : int64_t{0};
            const bool dropped = rejected == edge && first && first->sequence > edge &&
                                 black(*first, *note) == true && black(*first, *reference) == false;
            result["stale_encoded_frame_dropped"] = dropped;
            if (!dropped) return false;
            if (session.direct_visual_for_test() && ecu::win::environment("WPIN_DIRECT_DIB") != "0") {
                const auto snap = session.snapshot(true);
                const auto at = screen_frame_point(bounds,snap,*note);
                bool safe = at && at->x >= 2 && at->x+2 < snap.width &&
                    at->y >= 2 && at->y+2 < snap.height && snap.last_seq > edge &&
                    snap.last_preview_bgra.size()==size_t(snap.width)*snap.height*4;
                for (int dy=-2; safe && dy<=2; ++dy) for (int dx=-2; safe && dx<=2; ++dx) {
                    const size_t i = (size_t(at->y+dy)*snap.width+at->x+dx)*4;
                    safe = !snap.last_preview_bgra[i] && !snap.last_preview_bgra[i+1] && !snap.last_preview_bgra[i+2];
                }
                result["recovered_preview_verified"] = safe;
                if (!safe) return false;
            }
        }
        // A subsequent frame must be a fresh, masked background capture.
        const auto cutoff_seq = session.snapshot(false).last_seq;
        std::optional<LatencyFrame> next;
        wait_for(2000, [&] {
            next = latency_observe(session.hub_port(), cutoff_seq, 350);
            return next.has_value();
        });
        if (!next) return false;
        const auto diag = session.frame_diagnostics_for_test(next->sequence);
        const bool safe = diag && diag->timing.rtc_packet_bytes == 0 &&
                          black(*next, *note) == true && black(*next, *reference) == false;
        result["race_background_masked"] = safe;
        return safe;
    }

    const auto prior_stage = fixture.stage();
    const auto button = fixture.owned_control_center(prior_stage == 0 ? 101 : 104);
    SessionSnapshot size;
    size.width = initial->width;
    size.height = initial->height;
    const auto at = button ? screen_frame_point(bounds, size, *button) : std::nullopt;
    if (!at) return false;
    if(test_double_escape()){
        // Never send keyboard events unless the exact isolated fixture has focus.
        DWORD pid=0;
        GetWindowThreadProcessId(fixture.window,&pid);
        if(!pid || GetForegroundWindow()!=fixture.window || double_seen.load()) {
            result["esc_fixture_focused"]=false;return false;
        }
        for(int key:{VK_CONTROL,VK_SHIFT,VK_MENU,VK_LWIN,VK_RWIN,VK_ESCAPE})
            if(GetAsyncKeyState(key)&0x8000)return false;
        INPUT keys[4]{};
        for(int i=0;i<4;++i){
            keys[i].type=INPUT_KEYBOARD;
            keys[i].ki.wVk=VK_ESCAPE;
            keys[i].ki.dwFlags=(i%2)?KEYEVENTF_KEYUP:0;
        }
        result["esc_fixture_focused"]=true;
        if(GetForegroundWindow()!=fixture.window||SendInput(4,keys,sizeof(INPUT))!=4)return false;
        const bool stopped_twice=wait_for(1000,[]{return double_seen.load();});
        result["double_esc"]=stopped_twice;
        if(!stopped_twice)return false;
    }else session.emergency_stop("codec_boundary");
    const auto stopped = session.snapshot(false);
    bool rejected = false;
    if (realtime) {
        std::string reason;
        rejected = !session.visual_step_for_test(screen_click_line(*at), reason);
        result["post_stop_detail"] = reason;
    } else {
        const auto action = screen_click(session.hub_port(), *at);
        const auto* offline = action ? action->get("offline") : nullptr;
        const bool explicit_offline = offline && offline->is_bool() && offline->as_bool() &&
            action->as_object().size() == 1 && wait_for(400, [&] { return !session.is_connected(); });
        result["hub_confirmed_offline"] = explicit_offline;
        result["explicit_refusal"] = action && screen_click_refused(*action);
        rejected = explicit_offline || (action && screen_click_refused(*action));
        result["post_stop_detail"] = explicit_offline ? "hub_offline" : screen_click_detail(action);
    }
    const bool no_new_frame = !latency_observe(session.hub_port(), stopped.last_seq, 400);
    const auto until = GetTickCount64() + 400;
    do {
        if (fixture.stage() != prior_stage || session.snapshot(false).last_seq > stopped.last_seq) return false;
        Sleep(10);
    } while (GetTickCount64() < until);
    result["emergency_stop_paused"] = stopped.paused && !stopped.visual_ready;
    result["post_stop_action_blocked"] = rejected && fixture.stage() == prior_stage;
    result["post_stop_no_new_frame"] = no_new_frame;
    return restored && stopped.paused && !stopped.visual_ready && rejected && no_new_frame &&
           fixture.stage() == prior_stage;
}

struct LatencyWitness {
    int64_t sequence = 0;
    double received_at = 0;
    double validated_at = 0;
    unsigned frames_before_change = 0;
};

LatencyWitness observe_fixture_change(int port, int64_t after, POINT position, int expected, double start,
                                      const FixtureColorReader& decoder) {
    unsigned frames_before_change = 0;
    while (now_s() - start < 2.0) {
        if (auto frame = latency_observe(port, after)) {
            after = frame->sequence;
            if (decoder.stage(*frame, position) == expected)
                return {frame->sequence, frame->received_at, now_s(), frames_before_change};
            ++frames_before_change;
        }
    }
    return {};
}

struct LatencyFrameStages {
    bool rtc;
    unsigned attempt;
    LatencyWitness witness;
    double dispatch_s, fixture_clicked_s, ack_received_s;
    std::string backend;
    std::optional<FrameDiagnostics> frame;
};

bool valid_stage_timestamp(double value) {
    return std::isfinite(value) && value > 0;
}

bool valid_webrtc_frame_evidence(const FrameDiagnostics& frame, double observed_at) {
    const auto& timing = frame.timing;
    const std::array timestamps{timing.source_ready_s, timing.rtc_started_s, timing.rtp_send_started_s,
                                timing.rtp_received_s, timing.decoded_ready_s, timing.jpeg_started_s,
                                timing.jpeg_ready_s, frame.frame_send_started_s, observed_at};
    return std::all_of(timestamps.begin(), timestamps.end(), valid_stage_timestamp) &&
           std::is_sorted(timestamps.begin(), timestamps.end());
}

ecu::json::Value write_latency_frame_stages(const fs::path& out, const std::vector<LatencyFrameStages>& samples, bool direct) {
    struct Coverage {
        unsigned verified = 0;
        unsigned with_frame_diagnostics = 0;
        unsigned complete = 0;
        unsigned with_missing_intervals = 0;
        unsigned with_out_of_order_intervals = 0;
        unsigned full_uia_requests = 0;
        unsigned uia_scans = 0;
        unsigned uia_live_fallbacks = 0;
        unsigned with_capture_schedule = 0;
    };
    std::array<Coverage, 2> coverage{};
    std::ostringstream csv;
    csv << "route,attempt,seq,capture_backend,frame_diagnostics_found,"
           "dispatch_s,fixture_clicked_s,ack_received_s,source_started_s,source_ready_s,rtc_started_s,"
           "rtp_send_started_s,rtp_received_s,decoded_ready_s,jpeg_started_s,jpeg_ready_s,frame_send_started_s,"
           "observer_received_s,observer_validated_s,dispatch_to_fixture_ms,fixture_to_observer_ms,"
           "action_receipt_ms,e2e_ms,validation_ms,dispatch_to_source_ms,source_ms,rtc_queue_ms,rtc_encode_ms,"
           "rtp_send_to_receive_ms,rtc_decode_and_mask_ms,decoded_to_jpeg_ms,jpeg_encode_ms,jpeg_to_send_ms,"
           "source_to_send_ms,"
           "frame_send_to_observer_ms,privacy_ms,capture_ms,jpeg_ms,jpeg_reused,missing_intervals,out_of_order_intervals,"
           "rtc_packet_bytes,rtc_keyframe,rtc_fast_mode_applied,pre_privacy_ms,post_privacy_ms,"
           "pixels_started_s,pixels_finished_s,actual_source_s,"
           "pre_mask_used_uia,pre_mask_guard_ms,pre_mask_native_enum_ms,pre_mask_uia_root_ms,pre_mask_uia_descendants_ms,"
           "post_mask_used_uia,post_mask_guard_ms,post_mask_native_enum_ms,post_mask_uia_root_ms,post_mask_uia_descendants_ms,"
           "print_dc_ms,print_paint_ms,print_flush_ms,print_attempts,print_flags,rtc_canvas_ms,rtc_encoder_call_ms,"
           "pre_guard_children_ms,pre_guard_password_messages_ms,pre_guard_password_messages,"
           "post_guard_children_ms,post_guard_password_messages_ms,post_guard_password_messages,"
           "pre_mask_full_uia_requested,pre_mask_uia_live_fallback,pre_mask_uia_build_cache_ms,"
           "pre_mask_uia_cached_read_ms,pre_mask_uia_live_find_ms,pre_mask_uia_live_read_ms,"
           "post_mask_full_uia_requested,post_mask_uia_live_fallback,post_mask_uia_build_cache_ms,"
           "post_mask_uia_cached_read_ms,post_mask_uia_live_find_ms,post_mask_uia_live_read_ms,"
           "rtc_encoder_workers,rtp_send_to_callback_ms,rtp_callback_to_decode_ms,"
           "rtc_encoder_output_probe,pre_guard_outcome,post_guard_outcome,"
           "capture_forced_requested_s,capture_prior_started_s,capture_prior_finished_s,"
           "capture_prior_periodic,capture_trigger,rtc_x264_applied,jpeg_turbo_applied,jpeg_nv12_applied,dib_shared,dib_allocation,send_privacy_ms,jpeg_payload_bytes\n"
        << std::fixed << std::setprecision(9);
    for (const auto& sample : samples) {
        const CaptureTiming empty{};
        const auto& timing = sample.frame ? sample.frame->timing : empty;
        const auto send_started_s = sample.frame ? sample.frame->frame_send_started_s : 0.0;
        const auto& witness = sample.witness;
        auto& seen = coverage[sample.rtc ? 1 : 0];
        const bool over_rtc = sample.rtc && !direct;
        ++seen.verified;
        if (sample.frame) ++seen.with_frame_diagnostics;

        csv << (sample.rtc ? (direct ? "jpeg" : "webrtc") : "background") << ',' << sample.attempt << ',' << witness.sequence
            << ',' << sample.backend << ',' << (sample.frame ? 1 : 0);
        for (const auto timestamp : {sample.dispatch_s, sample.fixture_clicked_s, sample.ack_received_s,
                                     timing.source_started_s, timing.source_ready_s, timing.rtc_started_s,
                                     timing.rtp_send_started_s, timing.rtp_received_s, timing.decoded_ready_s,
                                     timing.jpeg_started_s, timing.jpeg_ready_s, send_started_s,
                                     witness.received_at, witness.validated_at}) {
            csv << ',';
            if (valid_stage_timestamp(timestamp)) csv << timestamp;
        }

        unsigned missing = 0, out_of_order = 0;
        const auto interval = [&](double start, double end, bool applicable = true) {
            csv << ',';
            if (!applicable) return;
            if (!valid_stage_timestamp(start) || !valid_stage_timestamp(end)) ++missing;
            else if (end < start) ++out_of_order;
            else csv << (end - start) * 1000;
        };
        interval(sample.dispatch_s, sample.fixture_clicked_s);
        interval(sample.fixture_clicked_s, witness.received_at);
        interval(sample.dispatch_s, sample.ack_received_s);
        interval(sample.dispatch_s, witness.received_at);
        interval(witness.received_at, witness.validated_at);
        interval(sample.dispatch_s, timing.source_started_s);
        interval(timing.source_started_s, timing.source_ready_s);
        interval(timing.source_ready_s, timing.rtc_started_s, over_rtc);
        interval(timing.rtc_started_s, timing.rtp_send_started_s, over_rtc);
        interval(timing.rtp_send_started_s, timing.rtp_received_s, over_rtc);
        interval(timing.rtp_received_s, timing.decoded_ready_s, over_rtc);
        interval(timing.decoded_ready_s, timing.jpeg_started_s, over_rtc);
        const bool jpeg_clock = over_rtc || valid_stage_timestamp(timing.jpeg_started_s) ||
                               valid_stage_timestamp(timing.jpeg_ready_s);
        interval(timing.jpeg_started_s, timing.jpeg_ready_s, jpeg_clock);
        interval(timing.jpeg_ready_s, send_started_s, jpeg_clock);
        interval(timing.source_ready_s, send_started_s, !over_rtc);
        interval(send_started_s, witness.received_at);
        for (const auto ms : {timing.privacy_ms, timing.capture_ms, timing.jpeg_ms}) {
            csv << ',';
            if (sample.frame && std::isfinite(ms) && ms >= 0) csv << ms;
        }
        csv << ',';
        if (sample.frame) csv << (timing.jpeg_reused ? 1 : 0);
        csv << ',' << missing << ',' << out_of_order << ',';
        if (sample.rtc && timing.rtc_packet_bytes) {
            csv << timing.rtc_packet_bytes << ',' << (timing.rtc_keyframe ? 1 : 0) << ','
                << (timing.rtc_fast_mode_applied ? 1 : 0);
        } else {
            csv << ",,";
        }
        const bool measured_pixels = valid_stage_timestamp(timing.pixels_started_s) &&
                                      valid_stage_timestamp(timing.pixels_finished_s);
        const auto measured_duration = [&](double ms, bool applicable = true) {
            csv << ',';
            if (measured_pixels && applicable && std::isfinite(ms) && ms >= 0) csv << ms;
        };
        measured_duration(timing.pre_privacy_ms);
        measured_duration(timing.post_privacy_ms);
        for (const auto timestamp : {timing.pixels_started_s, timing.pixels_finished_s, timing.actual_source_s}) {
            csv << ',';
            if (valid_stage_timestamp(timestamp)) csv << timestamp;
        }
        const auto write_mask_scan = [&](const MaskScanTrace& scan) {
            csv << ',';
            if (measured_pixels) csv << (scan.used_uia ? 1 : 0);
            measured_duration(scan.guard_ms);
            measured_duration(scan.native_enum_ms, scan.used_uia);
            measured_duration(scan.uia_root_ms, scan.used_uia);
            measured_duration(scan.uia_descendants_ms, scan.used_uia);
        };
        write_mask_scan(timing.pre_mask_scan);
        write_mask_scan(timing.post_mask_scan);
        const auto& print = timing.print_window;
        const bool printed = measured_pixels && print.attempts != 0 &&
                             (sample.backend == "PrintWindow" || sample.backend == "PrintWindow-Legacy");
        measured_duration(print.dc_ms, printed);
        measured_duration(print.paint_ms, printed);
        measured_duration(print.flush_ms, printed);
        csv << ',';
        if (printed) csv << print.attempts << ',' << print.flags;
        else csv << ',';
        const auto optional_interval = [&](double start, double end) {
            csv << ',';
            if (valid_stage_timestamp(start) && valid_stage_timestamp(end) && end >= start)
                csv << (end - start) * 1000;
        };
        optional_interval(timing.rtc_started_s, timing.rtc_canvas_ready_s);
        optional_interval(timing.rtc_canvas_ready_s, timing.rtc_encode_ready_s);
        const auto write_guard_detail = [&](const MaskScanTrace& scan) {
            measured_duration(scan.guard_children_ms);
            measured_duration(scan.guard_password_messages_ms);
            csv << ',';
            if (measured_pixels) csv << scan.guard_password_messages;
        };
        write_guard_detail(timing.pre_mask_scan);
        write_guard_detail(timing.post_mask_scan);
        const auto write_uia_detail = [&](const MaskScanTrace& scan) {
            csv << ',';
            if (measured_pixels) {
                csv << (scan.full_uia_requested_for_test ? 1 : 0);
                seen.full_uia_requests += scan.full_uia_requested_for_test;
                seen.uia_scans += scan.used_uia;
                seen.uia_live_fallbacks += scan.used_live_fallback;
            }
            csv << ',';
            if (measured_pixels && scan.used_uia) csv << (scan.used_live_fallback ? 1 : 0);
            measured_duration(scan.uia_build_cache_ms, scan.used_uia);
            measured_duration(scan.uia_cached_read_ms, scan.used_uia);
            measured_duration(scan.uia_live_find_ms, scan.used_live_fallback);
            measured_duration(scan.uia_live_read_ms, scan.used_live_fallback);
        };
        write_uia_detail(timing.pre_mask_scan);
        write_uia_detail(timing.post_mask_scan);
        csv << ',';
        if (sample.rtc && timing.rtc_packet_bytes) csv << timing.rtc_encoder_workers;
        optional_interval(timing.rtp_send_started_s, timing.rtp_callback_s);
        optional_interval(timing.rtp_callback_s, timing.rtp_received_s);
        csv << ',';
        if (sample.rtc && timing.rtc_packet_bytes) csv << timing.rtc_encoder_output_probe;
        for (const auto* outcome : {timing.pre_mask_scan.guard_outcome, timing.post_mask_scan.guard_outcome}) {
            csv << ',';
            if (outcome) csv << outcome;
        }
        const auto& schedule = timing.schedule;
        const bool measured_schedule = sample.frame && schedule.trigger && *schedule.trigger;
        for (const auto timestamp : {schedule.forced_requested_s, schedule.prior_capture_started_s,
                                     schedule.prior_capture_finished_s}) {
            csv << ',';
            if (measured_schedule && valid_stage_timestamp(timestamp)) csv << timestamp;
        }
        csv << ',';
        if (measured_schedule && valid_stage_timestamp(schedule.prior_capture_started_s))
            csv << (schedule.prior_capture_periodic ? 1 : 0);
        csv << ',';
        if (measured_schedule) {
            csv << schedule.trigger;
            ++seen.with_capture_schedule;
        }
        csv << ',';
        if (sample.frame) csv << (timing.rtc_x264_applied ? 1 : 0);
        csv << ',';
        if (sample.frame) csv << (timing.jpeg_turbo_applied ? 1 : 0);
        csv << ',';
        if (sample.frame) csv << (timing.jpeg_nv12_applied ? 1 : 0);
        csv << ',' << timing.dib_shared << ',' << timing.dib_allocation << ',' << timing.send_privacy_ms << ',' << timing.jpeg_payload_bytes;
        csv << '\n';
        if (missing) ++seen.with_missing_intervals;
        if (out_of_order) ++seen.with_out_of_order_intervals;
        if (!missing && !out_of_order) ++seen.complete;
    }

    auto report = ecu::json::Value::object();
    report["file"] = "latency_frame_stages.csv";
    report["written"] = ecu::win::atomic_write(out / L"latency_frame_stages.csv", csv.str());
    report["background_source_includes_jpeg"] = true;
    for (size_t i = 0; i < coverage.size(); ++i) {
        const auto& seen = coverage[i];
        auto lane = ecu::json::Value::object();
        lane["verified_samples"] = static_cast<int64_t>(seen.verified);
        lane["samples_with_frame_diagnostics"] = static_cast<int64_t>(seen.with_frame_diagnostics);
        lane["complete_samples"] = static_cast<int64_t>(seen.complete);
        lane["samples_with_missing_intervals"] = static_cast<int64_t>(seen.with_missing_intervals);
        lane["samples_with_out_of_order_intervals"] = static_cast<int64_t>(seen.with_out_of_order_intervals);
        lane["full_uia_requests"] = static_cast<int64_t>(seen.full_uia_requests);
        lane["uia_scans"] = static_cast<int64_t>(seen.uia_scans);
        lane["uia_live_fallbacks"] = static_cast<int64_t>(seen.uia_live_fallbacks);
        lane["samples_with_capture_schedule"] = static_cast<int64_t>(seen.with_capture_schedule);
        report[i == 0 ? "background" : (direct ? "jpeg" : "webrtc")] = std::move(lane);
    }
    return report;
}

struct LatencyLane {
    double cpu_ms = -1, wall_ms = 0, first_ms = -1, first_ack_ms = -1;
    std::vector<double> gaps;
    unsigned passed = 0;
    unsigned under_50_ms = 0;
    unsigned under_10_ms = 0;
    unsigned under_20_ms = 0;
    unsigned frames_before_change_max = 0;
    std::map<std::string, unsigned, std::less<>> capture_backend_counts{{"unknown", 0}};
    std::vector<double> action_ms, feedback_ms;
    std::vector<double> dispatch_to_fixture_ms, fixture_to_image_ms;
};

LatencyLane benchmark_latency_lane(ClientSession& session, const ScreenFixture& fixture, bool rtc, std::ofstream& csv,
                                   std::vector<LatencyFrameStages>& stages) {
    const auto route = rtc ? (session.direct_visual_for_test() ? "jpeg" : "webrtc") : "background";
    FixtureColorReader validation;
    LatencyLane lane;
    const auto wall_start = now_s();
    const auto cpu_start = session.combined_cpu_ms_for_test();
    double prior = 0;
    for (unsigned i = 1; i <= kLatencySamples; ++i) {
        const auto before = latency_observe(session.hub_port());
        const auto prior_stage = fixture.stage();
        RECT bounds{};
        // Both lanes send background input to the exact bound fixture HWND.
        // Its controls remain valid even if an unrelated window covers them on the desktop.
        const auto screen_button = fixture.owned_control_center(prior_stage == 0 ? 101 : 104);
        POINT patch{380, 224};  // Solid fixture background, clear of controls and the animation bar.
        if (!before || (prior_stage != 0 && prior_stage != 1) || !screen_button ||
            !GetWindowRect(fixture.window, &bounds) || !ClientToScreen(fixture.window, &patch)) {
            csv << route << ',' << i << ",invalid_initial_state,,,,,,,,\n";
            continue;
        }
        SessionSnapshot frame_size;
        frame_size.width = before->width;
        frame_size.height = before->height;
        const auto at = screen_frame_point(bounds, frame_size, *screen_button);
        const auto color_pos = screen_frame_point(bounds, frame_size, patch);
        if (!at || !color_pos || validation.stage(*before, *color_pos) != prior_stage) {
            csv << route << ',' << i << ",not_synchronized,,,,,,,,\n";
            continue;
        }

        const int target_stage = 1 - static_cast<int>(prior_stage);
        std::promise<double> dispatch;
        std::promise<void> ready;
        auto ready_signal = ready.get_future();
        auto observed = std::async(std::launch::async, [&, before_seq = before->sequence,
                                                       start = dispatch.get_future()]() mutable {
            const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(com)) {
                ready.set_value();
                return LatencyWitness{};
            }
            struct Uninitialize { ~Uninitialize() { CoUninitialize(); } } uninitialize;
            const FixtureColorReader decoder;
            ready.set_value();
            return observe_fixture_change(session.hub_port(), before_seq, *color_pos, target_stage, start.get(), decoder);
        });
        double receipt_at = 0;
        bool ack = false;
        std::string detail;
        ready_signal.wait();
        const double started = now_s();
        dispatch.set_value(started);
        if (rtc) {
            ack = session.visual_step_for_test("click " + std::to_string(at->x) + " " + std::to_string(at->y), detail);
            receipt_at = now_s();
        } else {
            auto request = ecu::json::Value::object();
            request["op"] = "step";
            request["after_ms"] = 0;
            request["lines"] = ecu::json::Value::Array{
                "click " + std::to_string(at->x) + " " + std::to_string(at->y)};
            const auto result = screen_request(session.hub_port(), request, &receipt_at);
            ack = result && screen_click_executed(*result);
        }
        const auto changed = observed.get();
        double fixture_clicked_at = 0;
        const auto fixture_verified = changed.sequence > before->sequence && wait_for(500, [&] {
            const auto state = read_state(fixture.state);
            const auto* stage = state ? state->get("stage") : nullptr;
            if (!stage || !stage->is_int() || stage->as_int() != target_stage) return false;
            if (const auto* time = state->get("last_click_s"); time && time->is_number())
                fixture_clicked_at = time->as_double();
            return true;
        });
        const double action_ms = receipt_at > 0 ? (receipt_at - started) * 1000 : -1;
        const double visible_ms = changed.received_at > 0 ? (changed.received_at - started) * 1000 : -1;
        const double validation_ms = changed.received_at > 0 ? (changed.validated_at - changed.received_at) * 1000 : -1;
        std::string_view status = "passed";
        if (!ack) status = "unacknowledged";
        else if (!fixture_verified) status = "no_changed_fixture_frame";
        else {
            const auto seq = static_cast<uint64_t>(changed.sequence);
            auto diagnostics = session.frame_diagnostics_for_test(seq);
            auto backend = diagnostics && !diagnostics->capture_backend.empty() ? diagnostics->capture_backend : "unknown";
            if (rtc && session.direct_visual_for_test() &&
                (!diagnostics || diagnostics->timing.rtc_packet_bytes || diagnostics->timing.rtp_received_s ||
                 diagnostics->timing.rtc_started_s || diagnostics->timing.decoded_ready_s ||
                 !diagnostics->timing.jpeg_turbo_applied || diagnostics->timing.source_ready_s <= 0 ||
                 diagnostics->frame_send_started_s < diagnostics->timing.source_ready_s ||
                 changed.received_at < diagnostics->frame_send_started_s))
                status = "invalid_jpeg_direct_evidence";
            else if (rtc && !session.direct_visual_for_test() && (!diagnostics || !valid_webrtc_frame_evidence(*diagnostics, changed.received_at)))
                status = "invalid_webrtc_frame_evidence";
            else ++lane.capture_backend_counts[backend];
            stages.push_back({rtc, i, changed, started, fixture_clicked_at, receipt_at, std::move(backend),
                              std::move(diagnostics)});
        }
        csv << route << ',' << i << ',' << status << ',' << prior_stage << ',' << target_stage << ',' << before->sequence
            << ',' << changed.sequence << ',' << action_ms << ',' << visible_ms << ',' << validation_ms << ','
            << (fixture_verified ? 1 : 0) << '\n';
        if (status == "passed") {
            if (i == 1) { lane.first_ms = visible_ms; lane.first_ack_ms = action_ms; }
            if (prior) lane.gaps.push_back((started - prior) * 1000);
            prior = started;
            ++lane.passed;
            lane.under_50_ms += visible_ms < kLatencyTargetMs;
            lane.under_10_ms += visible_ms >= 0 && visible_ms < kLatencyTarget10Ms;
            lane.under_20_ms += visible_ms >= 0 && visible_ms < kLatencyTarget20Ms;
            lane.action_ms.push_back(action_ms);
            lane.feedback_ms.push_back(visible_ms);
            lane.frames_before_change_max = std::max(lane.frames_before_change_max, changed.frames_before_change);
            if (fixture_clicked_at >= started && fixture_clicked_at <= changed.received_at) {
                lane.dispatch_to_fixture_ms.push_back((fixture_clicked_at - started) * 1000);
                lane.fixture_to_image_ms.push_back((changed.received_at - fixture_clicked_at) * 1000);
            }
        }
    }
    lane.wall_ms = (now_s() - wall_start) * 1000;
    const auto end = session.combined_cpu_ms_for_test();
    if (cpu_start >= 0 && end >= cpu_start) lane.cpu_ms = end - cpu_start;
    return lane;
}

ecu::json::Value latency_summary(const LatencyLane& lane) {
    auto result = ecu::json::Value::object();
    result["attempts"] = static_cast<int64_t>(kLatencySamples);
    result["passed"] = static_cast<int64_t>(lane.passed);
    result["cpu_ms"] = lane.cpu_ms;
    result["wall_ms"] = lane.wall_ms;
    result["first_ms"] = lane.first_ms;
    result["first_ack_ms"] = lane.first_ack_ms;
    auto gaps = ecu::json::Value::array();
    for (double ms : lane.gaps) gaps.as_array().emplace_back(ms);
    result["dispatch_gaps_ms"] = std::move(gaps);
    result["under_50_ms"] = static_cast<int64_t>(lane.under_50_ms);
    result["under_10_ms"] = static_cast<int64_t>(lane.under_10_ms);
    result["under_20_ms"] = static_cast<int64_t>(lane.under_20_ms);
    auto backends = ecu::json::Value::object();
    for (const auto& [backend, count] : lane.capture_backend_counts) backends[backend] = static_cast<int64_t>(count);
    result["capture_backend_counts"] = std::move(backends);
    result["nonmatching_frames_before_change_max"] = static_cast<int64_t>(lane.frames_before_change_max);
    auto phases = ecu::json::Value::object();
    phases["samples"] = static_cast<int64_t>(lane.dispatch_to_fixture_ms.size());
    if (!lane.dispatch_to_fixture_ms.empty()) {
        phases["dispatch_to_fixture_p50_ms"] = percentile(lane.dispatch_to_fixture_ms, 50);
        phases["dispatch_to_fixture_p95_ms"] = percentile(lane.dispatch_to_fixture_ms, 95);
        phases["fixture_to_image_p50_ms"] = percentile(lane.fixture_to_image_ms, 50);
        phases["fixture_to_image_p95_ms"] = percentile(lane.fixture_to_image_ms, 95);
    }
    result["phase_timing"] = std::move(phases);
    if (!lane.feedback_ms.empty()) {
        result["action_p50_ms"] = percentile(lane.action_ms, 50);
        result["action_p95_ms"] = percentile(lane.action_ms, 95);
        result["action_max_ms"] = *std::max_element(lane.action_ms.begin(), lane.action_ms.end());
        result["e2e_p50_ms"] = percentile(lane.feedback_ms, 50);
        result["e2e_p95_ms"] = percentile(lane.feedback_ms, 95);
        result["e2e_max_ms"] = *std::max_element(lane.feedback_ms.begin(), lane.feedback_ms.end());
    }
    return result;
}

int latency_benchmark(const fs::path& out, bool low_latency_window, int required_latency_ms,
                      std::string_view required_capture_backend) {
    auto report = ecu::json::Value::object();
    const bool require_capture_backend = !required_capture_backend.empty();
    const bool require_legacy_backend = !require_capture_backend && low_latency_window && is_server_2012_r2();
    report["low_latency_window_requested"] = low_latency_window;
    report["low_latency_window_backend_required"] = require_legacy_backend;
    report["require_under_10_ms"] = required_latency_ms == kLatencyTarget10Ms;
    report["require_under_20_ms"] = required_latency_ms == kLatencyTarget20Ms;
    report["require_under_50_ms"] = required_latency_ms == kLatencyTargetMs;
    report["environment"] = benchmark_environment();
    wchar_t full_uia[2]{};
    report["full_uia_requested_for_test"] =
        GetEnvironmentVariableW(L"WPIN_BENCH_FULL_UIA", full_uia, 2) == 1 && full_uia[0] == L'1';
    report["met_10_ms_all_samples"] = false;
    report["met_20_ms_all_samples"] = false;
    report["fixture_state_write_mode"] = "unknown";
    if (require_capture_backend) {
        report["required_capture_backend"] = required_capture_backend;
        report["met_required_capture_backend_all_samples"] = false;
    }
    std::vector<LatencyFrameStages> frame_stages;
    frame_stages.reserve(kLatencySamples * 2);
    ClientSession session;
    const bool direct = session.direct_visual_for_test();
    const std::string lane = direct ? "jpeg" : "webrtc";
    report["visual_transport"] = lane;
    const auto finish = [&](int code, std::string_view phase) {
        report["frame_stage_diagnostics"] = write_latency_frame_stages(out, frame_stages, direct);
        report["ok"] = code == 0;
        report["exit_code"] = code;
        report["phase"] = std::string(phase);
        const auto json = ecu::json::dump(report) + "\n";
        if (!ecu::win::atomic_write(out / L"latency_report.json", json)) return 2;
        printf("%s", json.c_str());
        return code;
    };

    SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE);
    const auto work = out / (L"latency-fixture-" + std::to_wstring(GetCurrentProcessId()) +
                             L"-" + std::to_wstring(GetTickCount64()));
    std::error_code error;
    if (!fs::create_directory(work, error)) return finish(2, "fixture_directory");
    ScreenFixture fixture;
    if (!fixture.launch(work, L"latency") || fixture.stage() != 0) return finish(2, "fixture_not_ready");
    if (const auto state = read_state(fixture.state)) {
        if (const auto* mode = state->get("state_write_mode");
            mode && mode->is_string() && (mode->as_string() == "sync" || mode->as_string() == "async")) {
            report["fixture_state_write_mode"] = mode->as_string();
        }
    }
    std::ofstream csv(out / L"latency_samples.csv");
    if (!csv) return finish(2, "sample_output");
    csv << "route,attempt,status,initial_state,target_state,initial_seq,changed_seq,action_receipt_ms,"
           "e2e_ms,validation_ms,fixture_state_verified\n" << std::fixed << std::setprecision(3);

    if(test_double_escape()){
        double_seen.store(false);
        session.on_emergency_stop=[](const char* why){
            if(why&&std::string_view(why)=="double_esc")double_seen.store(true);
        };
    }
    SessionConfig config;
    config.mode = "background";
    config.max_edge = 1280;
    config.low_latency_window = low_latency_window;
    config.record_frame_backend_for_test = true;
    config.capture_mta_for_test = capture_mta_override_for_bench();
    report["capture_apartment_override"] = config.capture_mta_for_test.has_value()
                                               ? (*config.capture_mta_for_test ? "MTA" : "STA")
                                               : "default";
    std::string reason;
    const double starting = now_s();
    const bool background_ready = session.start(fixture.window, config, reason) && wait_for(5000, [&] {
        const auto frame = session.snapshot(false);
        return frame.connected && !frame.privacy_held && frame.last_seq;
    });
    const auto background_capture = session.snapshot(false);
    report["capture_backend"] = background_capture.capture_backend;
    report["low_latency_window_active"] = background_capture.low_latency_window;
    if (!background_ready) {
        if (!background_capture.hold_reason.empty()) report["hold_reason"] = background_capture.hold_reason;
        return finish(2, "background_startup");
    }
    if (require_legacy_backend && !is_legacy_low_latency_capture(background_capture))
        return finish(1, "background_low_latency_backend");
    // The client updates its snapshot before writing frame metadata and JPEG to the Hub.
    // Wait for a real Hub frame before starting action samples.
    constexpr ULONGLONG first_frame_limit_ms = 5000;
    const auto observe_started = GetTickCount64();
    ecu::win::Handle deadline(CreateWaitableTimerW(nullptr, TRUE, nullptr));
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<LONGLONG>(first_frame_limit_ms) * 10000;
    if (!deadline || !SetWaitableTimer(deadline.h, &due, 0, nullptr, nullptr, FALSE))
        return finish(2, "first_observation_timer");
    std::optional<LatencyFrame> first;
    int observe_attempts = 0;
    // Leave enough time for the bounded pipe connect in addition to cancellable I/O.
    while (GetTickCount64() - observe_started < first_frame_limit_ms - 1800) {
        const auto frame = session.snapshot(false);
        if (!frame.connected || frame.paused) break;
        if (!frame.privacy_held) {
            ++observe_attempts;
            auto candidate = latency_observe(session.hub_port(), 0, 400, deadline.h);
            if (candidate && !candidate->jpeg.empty() && candidate->received_at > 0) {
                first = std::move(candidate);
                break;
            }
        }
        Sleep(25);
    }
    const auto observed_client = session.snapshot(false);
    report["first_observe_attempts"] = observe_attempts;
    report["first_observe_wait_ms"] = static_cast<int64_t>(GetTickCount64() - observe_started);
    report["first_observe_client_seq"] = static_cast<int64_t>(observed_client.last_seq);
    if (!observed_client.hold_reason.empty()) report["first_observe_hold_reason"] = observed_client.hold_reason;
    if (!first) return finish(2, "first_observation");
    report["background_first_frame_ms"] = (first->received_at - starting) * 1000;
    report["frame_width"] = first->width;
    report["frame_height"] = first->height;
    report["recording"] = "separate --out E2E report";
    const auto background = benchmark_latency_lane(session, fixture, false, csv, frame_stages);
    report["background"] = latency_summary(background);

    const auto test_flag = [](const wchar_t* name) {
        wchar_t value[2]{};
        return GetEnvironmentVariableW(name, value, 2) == 1 && value[0] == L'1';
    };
    wchar_t boundary_route[16]{};
    const auto boundary_length = GetEnvironmentVariableW(L"WPIN_BENCH_JPEG_BOUNDARY", boundary_route, 16);
    const auto route = boundary_length < 16 ? std::wstring_view(boundary_route, boundary_length) : std::wstring_view{};
    const bool expect_turbo = test_flag(L"WPIN_BENCH_EXPECT_TURBO_JPEG");
    const auto codec_boundary = [&](bool realtime) {
        auto boundary = ecu::json::Value::object();
        const bool ok = verify_codec_boundary(session, fixture, realtime,
                                             realtime && test_flag(L"WPIN_BENCH_EXPECT_X264"),
                                             expect_turbo, boundary);
        boundary["ok"] = ok;
        report["codec_boundary"] = std::move(boundary);
        return ok;
    };
    if (route == L"background") {
        const bool ok = codec_boundary(false);
        session.stop();
        csv.close();
        if (!csv) return finish(2, "sample_output");
        return finish(ok ? 0 : 1, "background_codec_boundary");
    }

    const double starting_rtc = now_s();
    if (!session.set_realtime_visual(true, reason) || !wait_for(8000, [&] {
        const auto frame = session.snapshot(false);
        return frame.visual_ready && frame.visual_verified_frames;
    })) {
        const auto state = session.snapshot(false);
        report[lane + "_startup_detail"] = reason.empty() ? state.visual_note : reason;
        return finish(2, lane + "_startup");
    }
    report[lane + "_first_verified_frame_ms"] = (now_s() - starting_rtc) * 1000;
    const auto webrtc_capture = session.snapshot(false);
    report[lane + "_capture_backend"] = webrtc_capture.capture_backend;
    if (require_legacy_backend && !is_legacy_low_latency_capture(webrtc_capture))
        return finish(1, lane + "_low_latency_backend");
    const auto webrtc = benchmark_latency_lane(session, fixture, true, csv, frame_stages);
    report[lane] = latency_summary(webrtc);
    if ((route == L"visual" || (direct ? route == L"jpeg" : route == L"webrtc") || test_flag(L"WPIN_BENCH_CHECK_X264_BOUNDARY")) &&
        !codec_boundary(true)) return finish(1, lane + "_codec_boundary");
    session.stop();
    csv.close();
    if (!csv) return finish(2, "sample_output");
    report["guard_stats"] = ecu::json::parse(wpin::client::uia_guard::debug_stats_json()).value_or(ecu::json::Value::object());
    report["guard_event_stats"] = ecu::json::parse(wpin::client::uia_guard::debug_event_stats_json()).value_or(ecu::json::Value::object());
    const bool met_50_ms = background.under_50_ms == kLatencySamples && webrtc.under_50_ms == kLatencySamples;
    report["met_50_ms_all_samples"] = met_50_ms;
    const bool met_10_ms = background.under_10_ms == kLatencySamples && webrtc.under_10_ms == kLatencySamples;
    report["met_10_ms_all_samples"] = met_10_ms;
    const bool met_20_ms = background.under_20_ms == kLatencySamples && webrtc.under_20_ms == kLatencySamples;
    report["met_20_ms_all_samples"] = met_20_ms;
    if (require_capture_backend) {
        const auto all_from_required_backend = [&](const LatencyLane& lane) {
            const auto count = lane.capture_backend_counts.find(required_capture_backend);
            return lane.passed == kLatencySamples && count != lane.capture_backend_counts.end() &&
                   count->second == kLatencySamples;
        };
        const bool met_backend = all_from_required_backend(background) && all_from_required_backend(webrtc);
        report["met_required_capture_backend_all_samples"] = met_backend;
        if (!met_backend) return finish(1, "required_capture_backend");
    }
    if (background.passed != kLatencySamples || webrtc.passed != kLatencySamples) return finish(1, "finished");
    if (required_latency_ms == kLatencyTarget10Ms && !met_10_ms) return finish(1, "latency_target_10_ms");
    if (required_latency_ms == kLatencyTarget20Ms && !met_20_ms) return finish(1, "latency_target_20_ms");
    if (required_latency_ms == kLatencyTargetMs && !met_50_ms) return finish(1, "latency_target_50_ms");
    return finish(0, "finished");
}
