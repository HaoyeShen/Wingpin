#include "wpin_password_guard.hpp"
#include "wpin_capture_apartment.hpp"
#include "wpin_capture_image.hpp"

#ifdef _WIN32

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace wpin::client::uia_guard {
namespace {

constexpr size_t kMaxChildren = 256;
constexpr size_t kMaxEpochEntries = 512;
constexpr size_t kEventHistorySize = 128;
constexpr size_t kHookEventCount = EVENT_OBJECT_NAMECHANGE - EVENT_OBJECT_CREATE + 1;
constexpr UINT kEmTimeoutMs = 20;

std::atomic<uint64_t> g_stat_hit{0}, g_stat_miss_none{0}, g_stat_miss_epoch{0}, g_stat_miss_destroy{0},
    g_stat_miss_sig{0}, g_stat_miss_geom{0}, g_stat_inelig{0}, g_stat_rec_ok{0},
    g_stat_rec_desc{0}, g_stat_rec_mismatch{0}, g_stat_rec_race{0};
std::atomic<DWORD> g_last_bump_event{0};
std::atomic<LONG> g_last_bump_obj{0};

void hash_mix(uint64_t& h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
}

std::string ascii_lower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

int standard_class_id(const wchar_t* cls) {
    if (!cls || !cls[0]) return 0;
    if (_wcsicmp(cls, L"Edit") == 0) return 1;
    if (_wcsicmp(cls, L"Button") == 0) return 2;
    if (_wcsicmp(cls, L"Static") == 0) return 3;
    if (_wcsicmp(cls, L"ComboBox") == 0) return 4;
    if (_wcsicmp(cls, L"ListBox") == 0) return 5;
    if (_wcsicmp(cls, L"ScrollBar") == 0) return 6;
    if (_wcsicmp(cls, L"SysHeader32") == 0) return 7;
    if (_wcsicmp(cls, L"msctls_progress32") == 0) return 8;
    if (_wcsicmp(cls, L"msctls_trackbar32") == 0) return 9;
    if (_wcsicmp(cls, L"msctls_statusbar32") == 0) return 10;
    if (_wcsicmp(cls, L"msctls_updown32") == 0) return 11;
    if (_wcsicmp(cls, L"SysTabControl32") == 0) return 12;
    return 0;
}

// Access is serialized by WinEventMonitor::state_mu_. Every root gets an exact
// key; the global floor invalidates even absent roots on overflow or allocation
// failure. Clearing the table cannot restore an old observed epoch.
class RootEpochs {
public:
    uint64_t epoch(HWND root) const {
        const auto it = epochs_.find(root);
        return it == epochs_.end() ? overflow_epoch_ : std::max(it->second, overflow_epoch_);
    }

    // Returns true when this event invalidated every root via the overflow floor.
    bool bump(HWND root) {
        const auto next = ++sequence_;
        if (const auto it = epochs_.find(root); it != epochs_.end()) {
            it->second = next;
            return false;
        }
        if (epochs_.size() < kMaxEpochEntries) {
            try {
                epochs_.emplace(root, next);
                return false;
            } catch (const std::bad_alloc&) {
                // Fall through to global invalidation without allocating.
            }
        }
        overflow_epoch_ = next;
        epochs_.clear();
        return true;
    }

    size_t size() const { return epochs_.size(); }
    uint64_t overflow_epoch() const { return overflow_epoch_; }

private:
    std::unordered_map<HWND, uint64_t> epochs_;
    uint64_t sequence_ = 0;
    uint64_t overflow_epoch_ = 0;
};

struct EpochSnapshot {
    uint64_t mutation = 0;
    uint64_t destroy = 0;

    bool operator==(const EpochSnapshot&) const = default;
};

struct EventTarget {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    DWORD tid = 0;

    bool operator==(const EventTarget&) const = default;
};

EventTarget identify_target(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (!pid || !tid) return {};
    return {hwnd, pid, tid};
}

enum class EventReason : size_t {
    untracked_event,
    no_hwnd_ignored,
    button_static_state_ignored,
    child_name_ignored,
    root_epoch,
    overflow_epoch,
    no_root_global,
    destroy_global_default,
    destroy_global_other_object,
    destroy_global_target,
    destroy_global_unattributed,
    destroy_scoped_caret_ignored,
    destroy_foreign_hwnd_ignored,
    count,
};

constexpr std::array<const char*, static_cast<size_t>(EventReason::count)> kEventReasonNames{
    "untracked_event", "no_hwnd_ignored", "button_static_state_ignored", "child_name_ignored",
    "root_epoch", "overflow_epoch", "no_root_global", "destroy_global_default",
    "destroy_global_other_object", "destroy_global_target", "destroy_global_unattributed",
    "destroy_scoped_caret_ignored", "destroy_foreign_hwnd_ignored",
};

struct EventDiagnostic {
    DWORD event = 0;
    LONG id_object = 0;
    LONG id_child = 0;
    bool same_pid = false;
    bool same_root = false;
    bool is_child_of_target = false;
    bool is_hwnd_destroy = false;
    int cls_cat = 0;
    EventReason reason = EventReason::untracked_event;
};

int diagnostic_class_category(const wchar_t* cls, bool top_level, int standard_id) {
    if (standard_id >= 1 && standard_id <= 3) return standard_id;
    if (standard_id >= 4) return 4;
    static constexpr const wchar_t* kCommonClasses[] = {
        L"SysListView32", L"SysTreeView32", L"ToolbarWindow32", L"ReBarWindow32", L"msctls_hotkey32",
        L"SysDateTimePick32", L"SysMonthCal32", L"ComboBoxEx32", L"SysLink", L"SysAnimate32",
        L"tooltips_class32", L"SysPager", L"SysIPAddress32",
    };
    for (const auto* common : kCommonClasses) {
        if (_wcsicmp(cls, common) == 0) return 4;
    }
    return top_level ? 5 : 0;
}

bool scoped_caret_enabled() {
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"WPIN_GUARD_SCOPED_CARET", value, 2) == 1 && value[0] == L'1';
}

bool strict_destroy_enabled() {
    wchar_t value[2]{};
    return GetEnvironmentVariableW(L"WPIN_GUARD_STRICT_DESTROY", value, 2) == 1 && value[0] == L'1';
}

EventReason destroy_reason(bool scoped_caret, bool skip_foreign_hwnd, const EventDiagnostic& diag,
                           bool attributed_caret, bool attributed_foreign_top) {
    if (diag.is_hwnd_destroy) {
        if (!skip_foreign_hwnd) return EventReason::destroy_global_default;
        if (diag.same_pid || diag.same_root || diag.is_child_of_target) return EventReason::destroy_global_target;
        if (!attributed_foreign_top) return EventReason::destroy_global_unattributed;
        return EventReason::destroy_foreign_hwnd_ignored;
    }
    if (!scoped_caret) return EventReason::destroy_global_default;
    if (diag.id_object != OBJID_CARET || diag.id_child != CHILDID_SELF) {
        return EventReason::destroy_global_other_object;
    }
    if (diag.same_pid || diag.same_root || diag.is_child_of_target) return EventReason::destroy_global_target;
    if (!attributed_caret) return EventReason::destroy_global_unattributed;
    return EventReason::destroy_scoped_caret_ignored;
}

const char* json_bool(bool value) { return value ? "true" : "false"; }

struct EventStats {
    std::array<EventDiagnostic, kEventHistorySize> history{};
    std::array<uint64_t, kEventReasonNames.size()> reason_counts{};
    std::array<uint64_t, kHookEventCount> event_counts{};
    uint64_t destroy_caret_self = 0;
    uint64_t destroy_hwnd_self = 0;
    uint64_t destroy_other = 0;
    size_t next = 0;
    size_t count = 0;
    uint64_t total = 0;

    void record(const EventDiagnostic& diag) {
        ++total;
        ++reason_counts[static_cast<size_t>(diag.reason)];
        if (diag.event >= EVENT_OBJECT_CREATE && diag.event <= EVENT_OBJECT_NAMECHANGE) {
            ++event_counts[diag.event - EVENT_OBJECT_CREATE];
        }
        if (diag.event == EVENT_OBJECT_DESTROY) {
            if (diag.is_hwnd_destroy) {
                ++destroy_hwnd_self;
            } else if (diag.id_object == OBJID_CARET && diag.id_child == CHILDID_SELF) {
                ++destroy_caret_self;
            } else {
                ++destroy_other;
            }
        }
        history[next] = diag;
        next = (next + 1) % history.size();
        count = std::min(count + 1, history.size());
    }
};

class WinEventMonitor {
public:
    static WinEventMonitor& instance() {
        static WinEventMonitor mon;
        return mon;
    }

    bool ensure_started() {
        if (ready_.load(std::memory_order_acquire)) return hook_ok_.load(std::memory_order_acquire);
        std::lock_guard lock(start_mu_);
        if (!started_) {
            started_ = true;
            worker_ = std::thread([this] { run(); });
        }
        // Wait briefly (up to 150 ms) on first start so Frame 1 already has a live hook.
        const ULONGLONG deadline = GetTickCount64() + 150;
        while (!ready_.load(std::memory_order_acquire) && GetTickCount64() < deadline) Sleep(1);
        return hook_ok_.load(std::memory_order_acquire);
    }

    bool active() const {
        return hook_ok_.load(std::memory_order_acquire);
    }

    uint64_t epoch(HWND hwnd) const {
        return epochs(hwnd).mutation;
    }

    EpochSnapshot epochs(HWND hwnd) const {
        std::lock_guard lock(state_mu_);
        return {root_epochs_.epoch(hwnd), destroy_epoch_};
    }

    bool begin_scan(HWND hwnd, DWORD pid, EpochSnapshot& result) {
        std::lock_guard lock(state_mu_);
        const auto target = identify_target(hwnd);
        if (!multi_window_mode_) bind_target_locked(target);
        // WinEvent mutations are tracked per top-level root. A child HWND or a
        // window whose identity changed since enumeration cannot use this cache.
        if (target.hwnd != hwnd || target.pid != pid || GetAncestor(hwnd, GA_ROOT) != hwnd) return false;
        result = {root_epochs_.epoch(hwnd), destroy_epoch_};
        return true;
    }

    void set_multi_window_mode(bool enabled) {
        std::lock_guard lock(state_mu_);
        if (multi_window_mode_ == enabled) return;
        multi_window_mode_ = enabled;
        // Strict transition barrier so events ignored under one mode can never
        // be reused by baselines captured under the other mode.
        ++destroy_epoch_;
        bound_target_ = {};
    }

    void set_target(HWND hwnd) {
        std::lock_guard lock(state_mu_);
        if (multi_window_mode_) {
            multi_window_mode_ = false;
            ++destroy_epoch_;
        }
        bind_target_locked(identify_target(hwnd));
    }

    void note_cached_root(HWND hwnd) {
        if (!hwnd) return;
        std::lock_guard lock(state_mu_);
        if (cached_roots_.size() >= kMaxEpochEntries) {
            cached_roots_.clear();
            ++destroy_epoch_;
        }
        try {
            cached_roots_.insert(hwnd);
        } catch (const std::bad_alloc&) {
            cached_roots_.clear();
            ++destroy_epoch_;
        }
    }

    void erase_cached_root(HWND hwnd) {
        if (!hwnd) return;
        std::lock_guard lock(state_mu_);
        cached_roots_.erase(hwnd);
    }

    std::string event_stats_json() const;

private:
    WinEventMonitor() = default;
    ~WinEventMonitor() {
        if (thread_id_.load()) PostThreadMessageW(thread_id_.load(), WM_QUIT, 0, 0);
        if (worker_.joinable()) worker_.join();
    }

    void bind_target_locked(const EventTarget& target) {
        if (bound_target_ == target) return;
        // Any event previously ignored for another root must never be hidden by
        // switching back to an older cached baseline or a concurrent scan.
        if (scoped_caret_ || skip_foreign_hwnd_) ++destroy_epoch_;
        bound_target_ = target;
    }

    static void CALLBACK proc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild,
                              DWORD event_tid, DWORD) {
        instance().on_event(event, hwnd, idObject, idChild, event_tid);
    }

    void on_event(DWORD event, HWND hwnd, LONG id_object, LONG id_child, DWORD event_tid) {
        std::lock_guard lock(state_mu_);
        EventDiagnostic diag{};
        diag.event = event;
        diag.id_object = id_object;
        diag.id_child = id_child;
        diag.is_hwnd_destroy = event == EVENT_OBJECT_DESTROY && id_object == OBJID_WINDOW && id_child == CHILDID_SELF;

        const auto source = identify_target(hwnd);
        const HWND root = hwnd ? GetAncestor(hwnd, GA_ROOT) : nullptr;
        const auto root_identity = root == hwnd ? source : identify_target(root);
        const HWND target_root = bound_target_.hwnd ? GetAncestor(bound_target_.hwnd, GA_ROOT) : nullptr;
        diag.same_pid = bound_target_.pid &&
                        (source.pid == bound_target_.pid || root_identity.pid == bound_target_.pid);
        diag.same_root = target_root && root == target_root;
        diag.is_child_of_target = bound_target_.hwnd && hwnd && IsChild(bound_target_.hwnd, hwnd);

        wchar_t cls[64]{};
        if (hwnd) GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
        const int standard_id = standard_class_id(cls);
        diag.cls_cat = diagnostic_class_category(cls, hwnd && root == hwnd, standard_id);

        if (event == EVENT_OBJECT_DESTROY) {
            // Only attribute a destroy when both the bound target and the event
            // HWND/root still have live, identifiable owners whose current thread ID
            // matches event_tid. Windows cannot assign the same live TID to two
            // different live processes, so a live foreign top-level OBJID_WINDOW
            // destroy (never equal to bound_target_ or any cached root) cannot be
            // a delayed/reused destroy of the target window or its password controls.
            // Dead handles (pid == 0), mismatched TIDs, child windows, same-PID
            // windows, and cached roots always bump destroy_epoch_ globally.
            const bool live_target_and_source = bound_target_.hwnd &&
                                                identify_target(bound_target_.hwnd) == bound_target_ &&
                                                target_root == bound_target_.hwnd &&
                                                source.hwnd && source.pid != 0 && source.tid != 0 &&
                                                root && root_identity.hwnd &&
                                                event_tid != 0 && source.tid == event_tid;
            const bool attributed_caret = !multi_window_mode_ && scoped_caret_ && live_target_and_source;
            const bool attributed_foreign_top = !multi_window_mode_ && skip_foreign_hwnd_ && live_target_and_source &&
                                                hwnd != bound_target_.hwnd &&
                                                root == hwnd && root_identity == source &&
                                                source.pid != bound_target_.pid &&
                                                !cached_roots_.contains(hwnd);
            diag.reason = destroy_reason(scoped_caret_, skip_foreign_hwnd_, diag,
                                         attributed_caret, attributed_foreign_top);
            if (diag.reason != EventReason::destroy_scoped_caret_ignored &&
                diag.reason != EventReason::destroy_foreign_hwnd_ignored) {
                ++destroy_epoch_;
                note_bump(diag);
            }
        } else if (!hwnd) {
            diag.reason = EventReason::no_hwnd_ignored;
        } else if (event == EVENT_OBJECT_CREATE || event == EVENT_OBJECT_SHOW ||
                   event == EVENT_OBJECT_HIDE || event == EVENT_OBJECT_REORDER ||
                   event == EVENT_OBJECT_LOCATIONCHANGE || event == EVENT_OBJECT_STATECHANGE ||
                   event == EVENT_OBJECT_NAMECHANGE) {
            // Preserve the original filters for benign control notifications.
            if (event == EVENT_OBJECT_STATECHANGE && id_object == OBJID_CLIENT &&
                (standard_id == 2 || standard_id == 3)) {
                diag.reason = EventReason::button_static_state_ignored;
            } else if (!root) {
                ++destroy_epoch_;
                note_bump(diag);
                diag.reason = EventReason::no_root_global;
            } else if (event == EVENT_OBJECT_NAMECHANGE && hwnd != root) {
                diag.reason = EventReason::child_name_ignored;
            } else {
                diag.reason = root_epochs_.bump(root) ? EventReason::overflow_epoch : EventReason::root_epoch;
                note_bump(diag);
            }
        }
        event_stats_.record(diag);
    }

    static void note_bump(const EventDiagnostic& diag) {
        g_last_bump_event.store(diag.event, std::memory_order_relaxed);
        g_last_bump_obj.store(diag.id_object, std::memory_order_relaxed);
    }

    void run() {
        thread_id_.store(GetCurrentThreadId(), std::memory_order_release);
        // Force creation of the thread message queue before installing hooks.
        MSG init{};
        PeekMessageW(&init, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        HWINEVENTHOOK hook = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_NAMECHANGE, nullptr, proc,
                                             0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        hook_ok_.store(hook != nullptr, std::memory_order_release);
        ready_.store(true, std::memory_order_release);
        if (!hook) return;
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        hook_ok_.store(false, std::memory_order_release);
        UnhookWinEvent(hook);
    }

    std::mutex start_mu_;
    bool started_ = false;
    std::atomic<bool> ready_{false};
    std::atomic<bool> hook_ok_{false};
    std::atomic<DWORD> thread_id_{0};
    std::thread worker_;
    mutable std::mutex state_mu_;
    const bool scoped_caret_ = scoped_caret_enabled();
    const bool skip_foreign_hwnd_ = !strict_destroy_enabled();
    bool multi_window_mode_ = false;
    RootEpochs root_epochs_;
    std::unordered_set<HWND> cached_roots_;
    uint64_t destroy_epoch_ = 0;
    EventTarget bound_target_;
    EventStats event_stats_;
};

std::string WinEventMonitor::event_stats_json() const {
    EventStats stats;
    size_t epoch_entries = 0;
    uint64_t overflow_epoch = 0;
    uint64_t destroy_epoch = 0;
    bool target_bound = false;
    {
        std::lock_guard lock(state_mu_);
        stats = event_stats_;
        epoch_entries = root_epochs_.size();
        overflow_epoch = root_epochs_.overflow_epoch();
        destroy_epoch = destroy_epoch_;
        target_bound = bound_target_.hwnd != nullptr;
    }

    std::string json = std::string{"{\"active\":"} + json_bool(active()) +
                       ",\"scoped_caret\":" + json_bool(scoped_caret_) +
                       ",\"target_bound\":" + json_bool(target_bound) +
                       ",\"epoch_entries\":" + std::to_string(epoch_entries) +
                       ",\"overflow_epoch\":" + std::to_string(overflow_epoch) +
                       ",\"destroy_epoch\":" + std::to_string(destroy_epoch) +
                       ",\"total\":" + std::to_string(stats.total) +
                       ",\"destroy_counts\":{\"caret_self\":" + std::to_string(stats.destroy_caret_self) +
                       ",\"hwnd_self\":" + std::to_string(stats.destroy_hwnd_self) +
                       ",\"other\":" + std::to_string(stats.destroy_other) + "},\"reason_counts\":{";
    for (size_t i = 0; i < stats.reason_counts.size(); ++i) {
        if (i != 0) json += ',';
        json += std::string{"\""} + kEventReasonNames[i] + "\":" + std::to_string(stats.reason_counts[i]);
    }
    json += "},\"event_counts\":{";
    for (size_t i = 0; i < stats.event_counts.size(); ++i) {
        if (i != 0) json += ',';
        json += "\"" + std::to_string(EVENT_OBJECT_CREATE + i) + "\":" + std::to_string(stats.event_counts[i]);
    }
    json += "},\"recent\":[";
    const size_t first = (stats.next + stats.history.size() - stats.count) % stats.history.size();
    for (size_t i = 0; i < stats.count; ++i) {
        if (i != 0) json += ',';
        const auto& diag = stats.history[(first + i) % stats.history.size()];
        json += "{\"event\":" + std::to_string(diag.event) +
                ",\"idObject\":" + std::to_string(diag.id_object) +
                ",\"idChild\":" + std::to_string(diag.id_child) +
                ",\"same_pid\":" + json_bool(diag.same_pid) +
                ",\"same_root\":" + json_bool(diag.same_root) +
                ",\"is_child_of_target\":" + json_bool(diag.is_child_of_target) +
                ",\"is_hwnd_destroy\":" + json_bool(diag.is_hwnd_destroy) +
                ",\"cls_cat\":" + std::to_string(diag.cls_cat) +
                ",\"reason\":\"" + kEventReasonNames[static_cast<size_t>(diag.reason)] + "\"}";
    }
    json += "]}";
    return json;
}

struct ChildEntry {
    HWND hwnd;
    int cls_id;
    LONG_PTR style;
    LONG_PTR exstyle;
    RECT rect;
    uint8_t pw;
};

struct EnumCtx {
    RECT wr{};
    std::vector<ChildEntry>* children = nullptr;
    std::vector<MaskRect>* masks = nullptr;
    bool eligible = true;
    bool failed = false;
    MaskScanTrace* trace = nullptr;
};

BOOL CALLBACK enum_cb(HWND child, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);
    if (!IsWindowVisible(child)) return TRUE;
    if (ctx->children->size() >= kMaxChildren) {
        ctx->eligible = false;
        return FALSE;
    }
    RECT cr{};
    if (!GetWindowRect(child, &cr)) {
        ctx->failed = true;
        ctx->eligible = false;
        return FALSE;
    }
    wchar_t cls[64]{};
    const int cn = GetClassNameW(child, cls, static_cast<int>(std::size(cls)));
    const int cls_id = cn > 0 ? standard_class_id(cls) : 0;
    if (cls_id == 0) {
        ctx->eligible = false;
        return FALSE;
    }
    const LONG_PTR st = GetWindowLongPtrW(child, GWL_STYLE);
    const LONG_PTR ex = GetWindowLongPtrW(child, GWL_EXSTYLE);
    uint8_t pw = 0;
    if (cls_id == 1) {  // Edit
        if ((st & ES_PASSWORD) != 0) pw = 1;
        DWORD_PTR pw_char = 0;
        const auto started = ctx->trace ? capture_detail::Clock::now() : capture_detail::Clock::time_point{};
        const bool checked = SendMessageTimeoutW(child, EM_GETPASSWORDCHAR, 0, 0, SMTO_ABORTIFHUNG,
                                                 kEmTimeoutMs, &pw_char) != 0;
        if (ctx->trace) {
            ++ctx->trace->guard_password_messages;
            ctx->trace->guard_password_messages_ms += capture_detail::elapsed_ms(started);
        }
        if (!checked) {
            ctx->failed = true;
            ctx->eligible = false;
            return FALSE;
        }
        if (pw_char != 0) pw = 1;
        if (pw) {
            ctx->masks->push_back({cr.left - ctx->wr.left, cr.top - ctx->wr.top, cr.right - cr.left, cr.bottom - cr.top});
        }
    }
    ctx->children->push_back({child, cls_id, st, ex, cr, pw});
    return TRUE;
}

bool masks_equal(std::vector<MaskRect> a, std::vector<MaskRect> b) {
    if (a.size() != b.size()) return false;
    const auto key = [](const MaskRect& r) { return std::tie(r.x, r.y, r.w, r.h); };
    const auto cmp = [&](const MaskRect& x, const MaskRect& y) { return key(x) < key(y); };
    std::sort(a.begin(), a.end(), cmp);
    std::sort(b.begin(), b.end(), cmp);
    return std::equal(a.begin(), a.end(), b.begin(), [&](const MaskRect& x, const MaskRect& y) {
        return key(x) == key(y);
    });
}

struct CachedBaseline {
    DWORD pid = 0;
    RECT wr{};
    LONG_PTR style = 0;
    LONG_PTR exstyle = 0;
    uint64_t child_sig = 0;
    size_t child_count = 0;
    uint64_t mutation_epoch = 0;
    uint64_t destroy_epoch = 0;
    bool root_password = false;
    bool nonclient_proxy = false;
};

std::mutex g_cache_mu;
std::unordered_map<HWND, CachedBaseline> g_cache;

bool scan_window(HWND hwnd, WindowScanState& out) {
    out = {};
    out.hwnd = hwnd;
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(hwnd, &pid) || !pid || pid == GetCurrentProcessId()) return false;
    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return false;
    out.pid = pid;
    out.wr = wr;
    out.style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    out.exstyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    auto& mon = WinEventMonitor::instance();
    if (!mon.ensure_started()) return false;
    EpochSnapshot epochs;
    if (!mon.begin_scan(hwnd, pid, epochs)) return false;
    out.destroy_epoch = epochs.destroy;
    out.mutation_epoch = epochs.mutation;

    std::vector<ChildEntry> children;
    children.reserve(32);
    auto* trace = capture_detail::mask_scan_trace;
    EnumCtx ctx{wr, &children, &out.win32_masks, true, false, trace};
    const auto children_started = trace ? capture_detail::Clock::now() : capture_detail::Clock::time_point{};
    EnumChildWindows(hwnd, enum_cb, reinterpret_cast<LPARAM>(&ctx));
    if (trace) trace->guard_children_ms += capture_detail::elapsed_ms(children_started);
    out.scan_ok = !ctx.failed;
    if (ctx.failed || !ctx.eligible) {
        out.eligible = false;
        return false;
    }
    std::sort(children.begin(), children.end(), [](const ChildEntry& a, const ChildEntry& b) {
        return reinterpret_cast<uintptr_t>(a.hwnd) < reinterpret_cast<uintptr_t>(b.hwnd);
    });
    uint64_t sig = 1469598103934665603ULL;
    for (const auto& c : children) {
        hash_mix(sig, reinterpret_cast<uintptr_t>(c.hwnd));
        hash_mix(sig, static_cast<uint64_t>(c.cls_id));
        hash_mix(sig, static_cast<uint64_t>(c.style));
        hash_mix(sig, static_cast<uint64_t>(c.exstyle));
        hash_mix(sig, static_cast<uint64_t>(c.rect.left - wr.left) ^ (static_cast<uint64_t>(c.rect.top - wr.top) << 32));
        hash_mix(sig, static_cast<uint64_t>(c.rect.right - c.rect.left) ^ (static_cast<uint64_t>(c.rect.bottom - c.rect.top) << 32));
        hash_mix(sig, c.pw);
    }
    out.child_count = children.size();
    out.child_sig = sig;
    out.eligible = true;
    return true;
}

}  // namespace

bool is_builtin_uia_provider_desc(const std::string& desc) {
    if (desc.empty() || desc.size() > 4096) return false;
    const std::string lower = ascii_lower(desc);
    if (lower.find("unmanaged:uiautomationcore.dll") == std::string::npos) return false;
    static constexpr const char* kForbidden[] = {
        "(managed:", " managed:", "chrome", "chromium", "edge", "mozilla", "gecko", "electron",
        "webview", "directui", "wpf", "winforms", "avalonia", "qt", "java", "scintilla", "richedit",
    };
    for (const char* token : kForbidden) {
        if (lower.find(token) != std::string::npos) return false;
    }
    // Every parenthesized provider tag containing ':' must strictly be unmanaged:uiautomationcore.dll.
    size_t pos = 0;
    while ((pos = lower.find('(', pos)) != std::string::npos) {
        const size_t end = lower.find(')', pos + 1);
        if (end == std::string::npos) return false;
        const std::string inside = lower.substr(pos + 1, end - pos - 1);
        if (inside.find(':') != std::string::npos && inside != "unmanaged:uiautomationcore.dll") return false;
        pos = end + 1;
    }
    return true;
}

bool try_fast_password_masks(HWND hwnd, WindowScanState& state, std::vector<MaskRect>& out_rects) {
    out_rects.clear();
    auto* trace = capture_detail::mask_scan_trace;
    const auto note_outcome = [trace](const char* outcome) {
        if (trace) trace->guard_outcome = outcome;
    };
    if (!scan_window(hwnd, state)) {
        note_outcome("ineligible");
        g_stat_inelig.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    std::lock_guard lock(g_cache_mu);
    const auto it = g_cache.find(hwnd);
    if (it == g_cache.end()) {
        note_outcome("uncached");
        g_stat_miss_none.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto& b = it->second;
    if (b.pid != state.pid || b.style != state.style || b.exstyle != state.exstyle || !EqualRect(&b.wr, &state.wr)) {
        note_outcome("window_changed");
        g_stat_miss_geom.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (b.child_count != state.child_count || b.child_sig != state.child_sig) {
        note_outcome("children_changed");
        g_stat_miss_sig.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (b.destroy_epoch != state.destroy_epoch) {
        note_outcome("destroy_epoch_changed");
        g_stat_miss_destroy.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (b.mutation_epoch != state.mutation_epoch) {
        note_outcome("mutation_epoch_changed");
        g_stat_miss_epoch.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    auto& mon = WinEventMonitor::instance();
    if (!mon.active() || mon.epochs(hwnd) != EpochSnapshot{state.mutation_epoch, state.destroy_epoch}) {
        note_outcome("monitor_changed_after_scan");
        g_stat_miss_epoch.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    note_outcome("verified_win32");
    g_stat_hit.fetch_add(1, std::memory_order_relaxed);
    state.root_password = b.root_password;
    out_rects = state.win32_masks;
    if (b.root_password) out_rects.push_back({0, 0, state.wr.right - state.wr.left, state.wr.bottom - state.wr.top});
    return true;
}

bool is_verified_pure_win32_window(HWND hwnd) {
    if (!WinEventMonitor::instance().active()) return false;
    std::lock_guard lock(g_cache_mu);
    const auto it = g_cache.find(hwnd);
    return it != g_cache.end() && it->second.nonclient_proxy;
}

void record_verified_scan(const WindowScanState& before_state, const std::string& provider_desc,
                          bool root_password, const std::vector<MaskRect>& uia_masks) {
    if (!before_state.eligible || !before_state.scan_ok) {
        invalidate_window(before_state.hwnd);
        return;
    }
    if (!is_builtin_uia_provider_desc(provider_desc)) {
        g_stat_rec_desc.fetch_add(1, std::memory_order_relaxed);
        invalidate_window(before_state.hwnd);
        return;
    }
    auto& mon = WinEventMonitor::instance();
    if (!mon.active() || mon.epochs(before_state.hwnd) !=
                             EpochSnapshot{before_state.mutation_epoch, before_state.destroy_epoch}) {
        g_stat_rec_race.fetch_add(1, std::memory_order_relaxed);
        invalidate_window(before_state.hwnd);
        return;
    }
    // Confirm the synchronous Win32 mask list matches the completed UIA mask list identically.
    std::vector<MaskRect> expected = before_state.win32_masks;
    if (root_password) {
        expected.push_back({0, 0, before_state.wr.right - before_state.wr.left,
                            before_state.wr.bottom - before_state.wr.top});
    }
    if (!masks_equal(expected, uia_masks)) {
        g_stat_rec_mismatch.fetch_add(1, std::memory_order_relaxed);
        invalidate_window(before_state.hwnd);
        return;
    }
    g_stat_rec_ok.fetch_add(1, std::memory_order_relaxed);
    const std::string lower = ascii_lower(provider_desc);
    const bool nc_proxy = lower.find("non-client proxy") != std::string::npos;

    std::lock_guard lock(g_cache_mu);
    if (g_cache.size() > 512) {
        g_cache.clear();
        mon.note_cached_root(before_state.hwnd);
    } else {
        mon.note_cached_root(before_state.hwnd);
    }
    g_cache[before_state.hwnd] = CachedBaseline{
        before_state.pid, before_state.wr, before_state.style, before_state.exstyle,
        before_state.child_sig, before_state.child_count, before_state.mutation_epoch,
        before_state.destroy_epoch, root_password, nc_proxy,
    };
}

std::string debug_stats_json() {
    char buf[384];
    std::snprintf(buf, sizeof(buf),
                  "{\"hit\":%llu,\"miss_none\":%llu,\"miss_epoch\":%llu,\"miss_destroy\":%llu,"
                  "\"miss_sig\":%llu,\"miss_geom\":%llu,\"inelig\":%llu,\"rec_ok\":%llu,"
                  "\"rec_desc\":%llu,\"rec_mismatch\":%llu,\"rec_race\":%llu,\"last_ev\":\"0x%lx\",\"last_obj\":%ld}",
                  (unsigned long long)g_stat_hit.load(), (unsigned long long)g_stat_miss_none.load(),
                  (unsigned long long)g_stat_miss_epoch.load(), (unsigned long long)g_stat_miss_destroy.load(),
                  (unsigned long long)g_stat_miss_sig.load(), (unsigned long long)g_stat_miss_geom.load(),
                  (unsigned long long)g_stat_inelig.load(), (unsigned long long)g_stat_rec_ok.load(),
                  (unsigned long long)g_stat_rec_desc.load(), (unsigned long long)g_stat_rec_mismatch.load(),
                  (unsigned long long)g_stat_rec_race.load(),
                  (unsigned long)g_last_bump_event.load(), g_last_bump_obj.load());
    return buf;
}

void invalidate_window(HWND hwnd) {
    std::lock_guard lock(g_cache_mu);
    g_cache.erase(hwnd);
    WinEventMonitor::instance().erase_cached_root(hwnd);
}

void set_multi_window_mode(bool enabled) {
    WinEventMonitor::instance().set_multi_window_mode(enabled);
}

uint64_t current_mutation_epoch(HWND hwnd) {
    return WinEventMonitor::instance().epoch(hwnd);
}

void set_diagnostic_target(HWND hwnd) {
    auto& mon = WinEventMonitor::instance();
    mon.set_target(hwnd);
    if (hwnd) mon.ensure_started();
}

std::string debug_event_stats_json() {
    return WinEventMonitor::instance().event_stats_json();
}

}  // namespace wpin::client::uia_guard

#endif
