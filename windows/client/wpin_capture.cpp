#include "wpin_capture.hpp"

#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
#include "wpin_turbojpeg.hpp"
#endif
#include "wpin_capture_apartment.hpp"
#include "wpin_capture_image.hpp"
#include "wpin_password_guard.hpp"
#include "wpin_wgc.hpp"

#ifdef _WIN32

#include <dwmapi.h>
#include <shcore.h>
#include <shellscalingapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#include <tmmintrin.h>
#if defined(__clang__)
#include <cpuid.h>
#include <immintrin.h>
#endif
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <tuple>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace wpin::client {
namespace {

constexpr uint32_t kWatermarkMagic = 0x57505331u; // "WPS1"

std::string narrow_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool is_elevated_pid(DWORD pid) {
    HANDLE cur_tok = nullptr;
    HANDLE tgt_tok = nullptr;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    bool higher = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &cur_tok) &&
        OpenProcessToken(proc, TOKEN_QUERY, &tgt_tok)) {
        auto read_il = [](HANDLE tok) -> DWORD {
            DWORD len = 0;
            GetTokenInformation(tok, TokenIntegrityLevel, nullptr, 0, &len);
            if (!len) return SECURITY_MANDATORY_MEDIUM_RID;
            std::vector<uint8_t> buf(len);
            if (!GetTokenInformation(tok, TokenIntegrityLevel, buf.data(), len, &len)) {
                return SECURITY_MANDATORY_MEDIUM_RID;
            }
            auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
            return *GetSidSubAuthority(til->Label.Sid,
                                       static_cast<DWORD>(*GetSidSubAuthorityCount(til->Label.Sid) - 1));
        };
        higher = read_il(tgt_tok) > read_il(cur_tok);
    }
    if (cur_tok) CloseHandle(cur_tok);
    if (tgt_tok) CloseHandle(tgt_tok);
    CloseHandle(proc);
    return higher;
}

double window_dpi_scale(HWND hwnd) {
    // Dynamic lookup for GetDpiForWindow (Win10 1607+), fallback to GetDpiForMonitor (Win8.1+).
    using PFN_GetDpiForWindow = UINT(WINAPI*)(HWND);
    static PFN_GetDpiForWindow get_dpi_win = reinterpret_cast<PFN_GetDpiForWindow>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (get_dpi_win && hwnd) {
        const UINT d = get_dpi_win(hwnd);
        if (d > 0) return static_cast<double>(d) / 96.0;
    }
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    UINT dx = 96, dy = 96;
    if (mon && SUCCEEDED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
        return static_cast<double>(dx) / 96.0;
    }
    HDC hdc = GetDC(nullptr);
    const int logx = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);
    return std::max(1.0, logx / 96.0);
}

IWICImagingFactory* wic_factory() {
    thread_local ComPtr<IWICImagingFactory> factory;
    if (!factory) {
        if (!capture_detail::capture_worker_in_mta) CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()));
    }
    return factory.Get();
}

#if (defined(_M_X64) || defined(__x86_64__)) && defined(PF_SSSE3_INSTRUCTIONS_AVAILABLE)
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("ssse3")))
#endif
void pack_bgra_blocks_ssse3(const uint8_t* source, uint8_t* output, size_t pixels) {
    const auto bgr = _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    for (; pixels >= 16; pixels -= 16, source += 64, output += 48) {
        const auto a = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source)), bgr);
        const auto b = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source + 16)), bgr);
        const auto c = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source + 32)), bgr);
        const auto d = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(source + 48)), bgr);
        // The four packed 12-byte groups fill three 16-byte stores without writing beyond the block.
        _mm_storeu_si128(reinterpret_cast<__m128i*>(output), _mm_or_si128(a, _mm_slli_si128(b, 12)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(output + 16),
                        _mm_or_si128(_mm_srli_si128(b, 4), _mm_slli_si128(c, 8)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(output + 32),
                        _mm_or_si128(_mm_srli_si128(c, 8), _mm_slli_si128(d, 4)));
    }
}
#endif

void pack_bgra_as_bgr(const uint8_t* source, uint8_t* output, size_t pixels) {
    static_assert(std::endian::native == std::endian::little);
#if (defined(_M_X64) || defined(__x86_64__)) && defined(PF_SSSE3_INSTRUCTIONS_AVAILABLE)
    static const bool ssse3 = IsProcessorFeaturePresent(PF_SSSE3_INSTRUCTIONS_AVAILABLE) != FALSE;
    if (ssse3 && pixels >= 16) {
        const auto bulk = pixels & ~size_t{15};
        pack_bgra_blocks_ssse3(source, output, bulk);
        source += bulk * 4;
        output += bulk * 3;
        pixels -= bulk;
    }
#endif
    // Drop the alpha bytes of four BGRA pixels in three packed BGR words.
    for (; pixels >= 4; pixels -= 4, source += 16, output += 12) {
        uint32_t bgra[4];
        std::memcpy(bgra, source, sizeof(bgra));
        const uint32_t bgr[] = {
            (bgra[0] & 0x00ffffffu) | (bgra[1] << 24),
            ((bgra[1] >> 8) & 0xffffu) | (bgra[2] << 16),
            ((bgra[2] >> 16) & 0xffu) | (bgra[3] << 8),
        };
        std::memcpy(output, bgr, sizeof(bgr));
    }
    for (; pixels != 0; --pixels, source += 4, output += 3) {
        std::memcpy(output, source, 3);
    }
}

struct WindowScale {
    void nearest(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh) {
        // Cache the exact sample positions used by the existing nearest-neighbor scaler.
        if (source_width != sw || columns.size() != static_cast<size_t>(dw)) {
            const float sx = static_cast<float>(sw) / static_cast<float>(dw);
            columns.resize(dw);
            for (int x = 0; x < dw; ++x) columns[x] = std::clamp(static_cast<int>(x * sx), 0, sw - 1) * 4;
            source_width = sw;
        }
        const float sy = static_cast<float>(sh) / static_cast<float>(dh);
        for (int y = 0; y < dh; ++y) {
            const int iy = std::clamp(static_cast<int>(y * sy), 0, sh - 1);
            const uint8_t* srow = src + static_cast<size_t>(iy) * sw * 4;
            uint8_t* drow = dst + static_cast<size_t>(y) * dw * 4;
            for (int x = 0; x < dw; ++x) {
                const uint8_t* sp = srow + columns[x];
                uint8_t* dp = drow + x * 4;
                dp[0] = sp[0];
                dp[1] = sp[1];
                dp[2] = sp[2];
                dp[3] = 255;
            }
        }
    }

    int source_width = 0;
    std::vector<int> columns;
};

struct ChromeKey {
    HWND hwnd = nullptr;
    DWORD pid = 0;
    int w = 0, h = 0, cw = 0, ch = 0, ox = 0, oy = 0;
    LONG_PTR style = 0;
    LONG_PTR exstyle = 0;
    UINT dpi = 0;
    uint64_t title_hash = 0;
    bool foreground = false;

    bool operator==(const ChromeKey&) const = default;
};

uint64_t hash_window_title(HWND hwnd) {
    wchar_t buf[512]{};
    const int n = GetWindowTextW(hwnd, buf, static_cast<int>(std::size(buf)));
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < n; ++i) {
        h ^= static_cast<uint64_t>(buf[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

bool query_chrome_key(HWND hwnd, const RECT& wr, int w, int h, ChromeKey& key, bool& cursor_in_nc) {
    cursor_in_nc = false;
    key = {};
    if (!uia_guard::is_verified_pure_win32_window(hwnd)) return false;
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CAPTION) != WS_CAPTION) return false;
    RECT cr{};
    POINT c0{0, 0};
    if (!GetClientRect(hwnd, &cr) || !ClientToScreen(hwnd, &c0)) return false;
    const int cw = cr.right - cr.left;
    const int ch = cr.bottom - cr.top;
    const int ox = c0.x - wr.left;
    const int oy = c0.y - wr.top;
    if (cw < 16 || ch < 16 || ox < 0 || oy < 0 || ox + cw > w || oy + ch > h) return false;
    if (ox == 0 && oy == 0 && cw == w && ch == h) return false;
    POINT cur{};
    if (GetCursorPos(&cur) && PtInRect(&wr, cur)) {
        const bool in_client = (cur.x >= c0.x && cur.x < c0.x + cw && cur.y >= c0.y && cur.y < c0.y + ch);
        if (!in_client) cursor_in_nc = true;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    UINT dx = 96, dy = 96;
    if (HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)) {
        GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy);
    }
    key.hwnd = hwnd;
    key.pid = pid;
    key.w = w;
    key.h = h;
    key.cw = cw;
    key.ch = ch;
    key.ox = ox;
    key.oy = oy;
    key.style = style;
    key.exstyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    key.dpi = dx;
    key.title_hash = hash_window_title(hwnd);
    key.foreground = (GetForegroundWindow() == hwnd);
    return true;
}

struct PrintWindowBitmap {
private:
    struct Dib {
        Dib() = default;
        Dib(const Dib&) = delete;
        Dib& operator=(const Dib&) = delete;
        ~Dib() { clear(); }

        void clear() {
            if (pixels) SecureZeroMemory(pixels, bytes);
            if (bitmap) DeleteObject(bitmap);
            bitmap = nullptr;
            pixels = nullptr;
            bytes = 0;
        }

        HBITMAP bitmap = nullptr;
        uint8_t* pixels = nullptr;
        size_t bytes = 0;
    };

    struct LeaseSlot {
        Dib spare;
        bool in_use = false;
        bool reusable = false;
    };

    struct LeasePool {
        std::mutex mutex;
        std::array<LeaseSlot, 2> slots;
    };

    struct Lease {
        ~Lease() {
            if (const auto owner = pool.lock()) {
                std::lock_guard lock(owner->mutex);
                auto& slot = owner->slots[index];
                if (slot.reusable) {
                    std::swap(slot.spare.bitmap, dib.bitmap);
                    std::swap(slot.spare.pixels, dib.pixels);
                    std::swap(slot.spare.bytes, dib.bytes);
                }
                slot.in_use = false;
            }
        }

        std::weak_ptr<LeasePool> pool;
        size_t index = 0;
        Dib dib;
    };

    // Capture and reset run on the producer thread. Consumers can release leases anywhere.
    std::shared_ptr<LeasePool> lease_pool;
    int lease_w = 0, lease_h = 0;
    bool lease_ready = false;
    bool slot_reused = false;

    void invalidate_lease_cache() {
        if (!lease_pool) return;
        std::lock_guard lock(lease_pool->mutex);
        for (auto& slot : lease_pool->slots) {
            slot.reusable = false;
            slot.spare.clear();
        }
    }

    void reuse_leased_dib(int w, int h) {
        if (!lease_pool || bitmap) return;
        std::lock_guard lock(lease_pool->mutex);
        for (auto& slot : lease_pool->slots) {
            if (!slot.spare.bitmap) continue;
            slot_reused = true;
            bitmap = std::exchange(slot.spare.bitmap, nullptr);
            pixels = std::exchange(slot.spare.pixels, nullptr);
            slot.spare.bytes = 0;
            width = w;
            height = h;
            break;
        }
    }

public:
    bool reused_slot() const { return slot_reused; }
    PrintWindowBitmap() = default;
    PrintWindowBitmap(const PrintWindowBitmap&) = delete;
    PrintWindowBitmap& operator=(const PrintWindowBitmap&) = delete;
    ~PrintWindowBitmap() { reset(); }

    void reset() {
        lease_ready = false;
        invalidate_lease_cache();
        lease_w = lease_h = 0;
        if (pixels) SecureZeroMemory(pixels, static_cast<size_t>(width) * height * 4);
        if (bitmap) DeleteObject(bitmap);
        bitmap = nullptr;
        pixels = nullptr;
        width = height = 0;
        if (client_pixels) SecureZeroMemory(client_pixels, static_cast<size_t>(client_w) * client_h * 4);
        if (client_bitmap) DeleteObject(client_bitmap);
        client_bitmap = nullptr;
        client_pixels = nullptr;
        client_w = client_h = 0;
        if (!chrome_base.empty()) SecureZeroMemory(chrome_base.data(), chrome_base.size());
        chrome_base.clear();
        chrome_valid = false;
        chrome_key = {};
    }

    // The caller publishes pixels only after the final privacy checks and redaction.
    std::shared_ptr<const uint8_t> lease_pixels() {
        if (!lease_ready || !bitmap || !pixels) return {};
        try {
            if (!lease_pool) lease_pool = std::make_shared<LeasePool>();
            std::lock_guard lock(lease_pool->mutex);
            for (size_t index = 0; index < lease_pool->slots.size(); ++index) {
                auto& slot = lease_pool->slots[index];
                if (slot.in_use) continue;
                auto lease = std::make_shared<Lease>();
                slot.spare.clear();
                slot.in_use = true;
                slot.reusable = true;
                lease->index = index;
                lease->pool = lease_pool;
                lease->dib.bitmap = std::exchange(bitmap, nullptr);
                const auto* leased_pixels = pixels;
                lease->dib.pixels = std::exchange(pixels, nullptr);
                lease->dib.bytes = static_cast<size_t>(width) * height * 4;
                width = height = 0;
                lease_ready = false;
                return std::shared_ptr<const uint8_t>(std::move(lease), leased_pixels);
            }
        } catch (const std::bad_alloc&) {
            return {};
        }
        return {};
    }

    bool ensure_dib(HDC memory, int w, int h, HBITMAP& out_bm, uint8_t*& out_bits, int& out_w, int& out_h) {
        if (out_bits && w == out_w && h == out_h) return true;
        if (out_bits) SecureZeroMemory(out_bits, static_cast<size_t>(out_w) * out_h * 4);
        if (out_bm) DeleteObject(out_bm);
        out_bm = nullptr;
        out_bits = nullptr;
        out_w = out_h = 0;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        out_bm = CreateDIBSection(memory, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!out_bm || !bits) {
            if (out_bm) DeleteObject(out_bm);
            out_bm = nullptr;
            return false;
        }
        out_bits = static_cast<uint8_t*>(bits);
        out_w = w;
        out_h = h;
        return true;
    }

    void save_chrome_ring(const uint8_t* full, const ChromeKey& key) {
        const size_t bytes = static_cast<size_t>(key.w) * key.h * 4;
        chrome_base.assign(full, full + bytes);
        // Zero out the entire client rectangle so zero stale client/password pixels ever persist.
        const size_t crow_bytes = static_cast<size_t>(key.cw) * 4;
        for (int y = key.oy; y < key.oy + key.ch; ++y) {
            std::memset(chrome_base.data() + (static_cast<size_t>(y) * key.w + key.ox) * 4, 0, crow_bytes);
        }
        chrome_key = key;
        chrome_valid = true;
    }

    template<class CheckWindow>
    bool capture(HWND hwnd, const RECT& wr, int w, int h, bool prefer_legacy, const CheckWindow& check_window,
                 std::string& backend, double& captured_s, PrintWindowTrace* trace, bool lease_enabled = false) {
        lease_ready = false;
        slot_reused = false;
        if (lease_w != w || lease_h != h) {
            invalidate_lease_cache();
            lease_w = w;
            lease_h = h;
        }
        const auto dc_started = trace ? capture_detail::Clock::now() : capture_detail::Clock::time_point{};
        const HDC screen = GetDC(nullptr);
        if (!screen) return false;
        const HDC memory = CreateCompatibleDC(screen);
        ReleaseDC(nullptr, screen);
        if (trace) trace->dc_ms = capture_detail::elapsed_ms(dc_started);
        if (!memory) return false;

        if (lease_enabled) reuse_leased_dib(w, h);
        if (!ensure_dib(memory, w, h, bitmap, pixels, width, height)) {
            DeleteDC(memory);
            return false;
        }

        const auto paint = [&](UINT flags) {
            const auto started = capture_detail::Clock::now();
            captured_s = capture_detail::seconds(started);
            const bool painted = PrintWindow(hwnd, memory, flags) != FALSE;
            const auto painted_at = trace ? capture_detail::Clock::now() : capture_detail::Clock::time_point{};
            const bool flushed = GdiFlush() != FALSE;
            if (trace) {
                ++trace->attempts;
                trace->flags = flags;
                trace->paint_ms += capture_detail::elapsed_ms(started, painted_at);
                trace->flush_ms += capture_detail::elapsed_ms(painted_at);
            }
            return painted && flushed;
        };

        // Ordinary mode fast path for verified pure-Win32 DWM-framed windows:
        // keep exact non-client DWM frame from PW_RENDERFULLCONTENT (refreshed on any
        // geometry/title/foreground/style/DPI/non-client-hover change) and repaint only
        // the live client area with PW_CLIENTONLY (0 pixel diff, 0 occlusion leak).
        ChromeKey key{};
        bool cursor_in_nc = false;
        const bool key_ok = !prefer_legacy && query_chrome_key(hwnd, wr, w, h, key, cursor_in_nc);
        const bool can_reuse_chrome = key_ok && !cursor_in_nc && chrome_valid && chrome_key == key &&
                                      chrome_base.size() == static_cast<size_t>(w) * h * 4;
        if (can_reuse_chrome && ensure_dib(memory, key.cw, key.ch, client_bitmap, client_pixels, client_w, client_h)) {
            const HGDIOBJ old = SelectObject(memory, client_bitmap);
            if (old && old != HGDI_ERROR) {
                const size_t cbytes = static_cast<size_t>(key.cw) * key.ch * 4;
                std::memset(client_pixels, 0, cbytes);
                constexpr UINT client_only = 0x00000001;
                const bool painted = paint(client_only);
                SelectObject(memory, old);
                if (painted) {
                    const size_t row_bytes = static_cast<size_t>(w) * 4;
                    const size_t crow_bytes = static_cast<size_t>(key.cw) * 4;
                    // Copy exact non-client border ring from chrome_base (top, bottom, left, right strips).
                    if (key.oy > 0) std::memcpy(pixels, chrome_base.data(), static_cast<size_t>(key.oy) * row_bytes);
                    const int bot_y = key.oy + key.ch;
                    if (bot_y < h) {
                        std::memcpy(pixels + static_cast<size_t>(bot_y) * row_bytes,
                                    chrome_base.data() + static_cast<size_t>(bot_y) * row_bytes,
                                    static_cast<size_t>(h - bot_y) * row_bytes);
                    }
                    const int right_x = key.ox + key.cw;
                    const size_t right_bytes = static_cast<size_t>(w - right_x) * 4;
                    for (int y = 0; y < key.ch; ++y) {
                        const size_t dst_off = static_cast<size_t>(key.oy + y) * row_bytes;
                        if (key.ox > 0) std::memcpy(pixels + dst_off, chrome_base.data() + dst_off, static_cast<size_t>(key.ox) * 4);
                        std::memcpy(pixels + dst_off + static_cast<size_t>(key.ox) * 4,
                                    client_pixels + static_cast<size_t>(y) * crow_bytes, crow_bytes);
                        if (right_bytes > 0) {
                            std::memcpy(pixels + dst_off + static_cast<size_t>(right_x) * 4,
                                        chrome_base.data() + dst_off + static_cast<size_t>(right_x) * 4, right_bytes);
                        }
                    }
                    backend = "PrintWindow";
                    lease_ready = DeleteDC(memory) && lease_enabled;
                    return true;
                }
            }
        }

        const HGDIOBJ old = SelectObject(memory, bitmap);
        bool ok = false;
        if (old && old != HGDI_ERROR) {
            // A target may render only part of the DIB. Never read pixels left by a previous capture.
            const auto bytes = static_cast<size_t>(w) * h * 4;
            std::memset(pixels, 0, bytes);
            constexpr UINT render_full_content = 0x00000002;
            const auto print = [&](UINT flags) {
                backend = flags == render_full_content ? "PrintWindow" : "PrintWindow-Legacy";
                return paint(flags);
            };
            ok = print(prefer_legacy ? 0 : render_full_content);
            if (!ok && (!prefer_legacy || check_window())) {
                std::memset(pixels, 0, bytes);
                ok = print(prefer_legacy ? render_full_content : 0);
            }
            if (ok && key_ok && !cursor_in_nc && backend == "PrintWindow") {
                save_chrome_ring(pixels, key);
            } else if (!key_ok || cursor_in_nc) {
                chrome_valid = false;
            }
            SelectObject(memory, old);
        }
        lease_ready = DeleteDC(memory) && lease_enabled && ok;
        return ok;
    }

    HBITMAP bitmap = nullptr;
    uint8_t* pixels = nullptr;
    int width = 0, height = 0;
    HBITMAP client_bitmap = nullptr;
    uint8_t* client_pixels = nullptr;
    int client_w = 0, client_h = 0;
    std::vector<uint8_t> chrome_base;
    ChromeKey chrome_key{};
    bool chrome_valid = false;
};

bool decode_jpeg_to_bgra(const std::vector<uint8_t>& jpeg, std::vector<uint8_t>& bgra, int& w, int& h) {
    auto* f = wic_factory();
    if (!f || jpeg.empty()) return false;
    ComPtr<IWICStream> stream;
    if (FAILED(f->CreateStream(stream.GetAddressOf())) ||
        FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(jpeg.data()), static_cast<DWORD>(jpeg.size())))) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(f->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, dec.GetAddressOf())) ||
        FAILED(dec->GetFrame(0, frame.GetAddressOf())) ||
        FAILED(f->CreateFormatConverter(conv.GetAddressOf())) ||
        FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT uw = 0, uh = 0;
    if (FAILED(conv->GetSize(&uw, &uh)) || uw == 0 || uh == 0) return false;
    w = static_cast<int>(uw);
    h = static_cast<int>(uh);
    bgra.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(w * 4), static_cast<UINT>(bgra.size()), bgra.data()));
}

bool check_window_cloaked(HWND hwnd) {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

BOOL CALLBACK enum_proc(HWND hwnd, LPARAM lparam) {
    auto* list = reinterpret_cast<std::vector<WindowInfo>*>(lparam);
    WindowInfo info;
    if (inspect_window(hwnd, info)) {
        list->push_back(std::move(info));
    }
    return TRUE;
}

}  // namespace

namespace {

bool fill_window_info(HWND hwnd, bool allow_tool_and_small, WindowInfo& out) {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;
    if (allow_tool_and_small && hwnd == GetDesktopWindow()) return false;
    if (check_window_cloaked(hwnd)) return false;
    if (!allow_tool_and_small) {
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (ex & WS_EX_TOOLWINDOW) return false;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) return false;

    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return false;
    const int w = r.right - r.left;
    const int h = r.bottom - r.top;
    const int min_dim = allow_tool_and_small ? 1 : 40;
    if (w < min_dim || h < min_dim || w > 16384 || h > 16384) return false;

    wchar_t title_buf[512]{};
    GetWindowTextW(hwnd, title_buf, static_cast<int>(std::size(title_buf)));
    std::wstring title(title_buf);

    std::wstring exe_path;
    std::wstring app_name;
    if (HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path_buf[MAX_PATH * 2]{};
        DWORD sz = static_cast<DWORD>(std::size(path_buf));
        if (QueryFullProcessImageNameW(proc, 0, path_buf, &sz)) {
            exe_path.assign(path_buf, sz);
            const size_t slash = exe_path.find_last_of(L"\\/");
            app_name = slash == std::wstring::npos ? exe_path : exe_path.substr(slash + 1);
            if (app_name.size() > 4 && app_name.substr(app_name.size() - 4) == L".exe") {
                app_name.resize(app_name.size() - 4);
            }
        }
        CloseHandle(proc);
    }

    out.hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    out.pid = pid;
    out.app_name = narrow_utf8(app_name.empty() ? L"App" : app_name);
    out.title = narrow_utf8(title);
    out.exe_path = narrow_utf8(exe_path);
    out.x = r.left;
    out.y = r.top;
    out.w = w;
    out.h = h;
    out.elevated = is_elevated_pid(pid);
    return true;
}

}  // namespace

bool inspect_window(HWND hwnd, WindowInfo& out) {
    return fill_window_info(hwnd, false, out);
}

bool inspect_display_input_window(HWND hwnd, WindowInfo& out) {
    return fill_window_info(hwnd, true, out);
}

std::vector<WindowInfo> enumerate_windows() {
    std::vector<WindowInfo> list;
    EnumWindows(enum_proc, reinterpret_cast<LPARAM>(&list));
    return list;
}

namespace {

#if (defined(_M_X64) || defined(__x86_64__)) && defined(__clang__)
bool frame_row_avx2_available() {
    if (__get_cpuid_max(0, nullptr) < 7) return false;
    unsigned eax, ebx, ecx, edx;
    __cpuid(1, eax, ebx, ecx, edx);
    constexpr unsigned avx_state_bits = (1u << 26) | (1u << 27) | (1u << 28);
    if ((ecx & avx_state_bits) != avx_state_bits) return false;

    // XGETBV is legal after OSXSAVE is confirmed. The OS must enable both
    // XMM and YMM state before any AVX instruction is executed.
    unsigned xcr0_low, xcr0_high;
    __asm__ volatile("xgetbv" : "=a"(xcr0_low), "=d"(xcr0_high) : "c"(0));
    if ((xcr0_low & 0x6u) != 0x6u) return false;

    __cpuid_count(7, 0, eax, ebx, ecx, edx);
    return (ebx & (1u << 5)) != 0;
}

__attribute__((target("avx2"), noinline))
bool same_frame_row_avx2(const uint8_t* previous, const uint8_t* current, size_t bytes) {
    size_t offset = 0;
    for (; bytes - offset >= 128; offset += 128) {
        const auto* a = previous + offset;
        const auto* b = current + offset;
        const auto d0 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a)),
                                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b)));
        const auto d1 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + 32)),
                                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + 32)));
        const auto d2 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + 64)),
                                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + 64)));
        const auto d3 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + 96)),
                                        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + 96)));
        const auto diff = _mm256_or_si256(_mm256_or_si256(d0, d1), _mm256_or_si256(d2, d3));
        if (!_mm256_testz_si256(diff, diff)) return false;
    }
    return offset == bytes || std::memcmp(previous + offset, current + offset, bytes - offset) == 0;
}
#endif

bool same_frame_row(const uint8_t* previous, const uint8_t* current, size_t bytes) {
#if (defined(_M_X64) || defined(__x86_64__)) && defined(__clang__)
    static const bool avx2_available = frame_row_avx2_available();
    if (avx2_available && bytes >= 128) return same_frame_row_avx2(previous, current, bytes);
#endif
    size_t offset = 0;
#if defined(_M_X64) || defined(__x86_64__)
    // Windows x64 guarantees SSE2. This is also the MSVC baseline path,
    // where AVX2 cannot be isolated with Clang's function target attribute.
    const auto load = [](const uint8_t* p) {
        return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    };
    const auto zero = _mm_setzero_si128();
    for (; bytes - offset >= 64; offset += 64) {
        const auto* a = previous + offset;
        const auto* b = current + offset;
        const auto first = _mm_or_si128(_mm_xor_si128(load(a), load(b)),
                                       _mm_xor_si128(load(a + 16), load(b + 16)));
        const auto second = _mm_or_si128(_mm_xor_si128(load(a + 32), load(b + 32)),
                                        _mm_xor_si128(load(a + 48), load(b + 48)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_or_si128(first, second), zero)) != 0xffff) return false;
    }
#endif
    return offset == bytes || std::memcmp(previous + offset, current + offset, bytes - offset) == 0;
}

constexpr int kChangedPixelDelta = 18;

#if defined(_M_X64) || defined(__x86_64__)
unsigned changed_even_pixels(const uint8_t* previous, const uint8_t* current) {
    // Each eight-byte sum covers one sampled RGB pixel. Alpha and the odd column are zeroed.
    const auto rgb = _mm_set_epi32(0, 0x00ffffff, 0, 0x00ffffff);
    const auto a = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(previous)), rgb);
    const auto b = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(current)), rgb);
    const auto sums = _mm_sad_epu8(a, b);
    const auto changed = _mm_cmpgt_epi32(sums, _mm_set1_epi32(kChangedPixelDelta));
    return static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(changed)));
}
#endif

std::pair<int, int> changed_columns(const uint8_t* previous, const uint8_t* current, int width) {
    const auto changed_pixel = [&](int x) {
        const size_t byte = static_cast<size_t>(x) * 4;
        const auto* a = previous + byte;
        const auto* b = current + byte;
        return std::abs(int(a[0]) - int(b[0])) + std::abs(int(a[1]) - int(b[1])) +
               std::abs(int(a[2]) - int(b[2])) > kChangedPixelDelta;
    };
    const int last_sample = (width - 1) & ~1;
    int first = 0;
#if defined(_M_X64) || defined(__x86_64__)
    const int vector_end = width & ~3;
    const auto changed_block = [&](int x) {
        const size_t byte = static_cast<size_t>(x) * 4;
        return changed_even_pixels(previous + byte, current + byte);
    };
    for (; first < vector_end; first += 4) {
        if (const auto lanes = changed_block(first)) {
            first += std::countr_zero(lanes);
            break;
        }
    }
#endif
    for (; first <= last_sample && !changed_pixel(first); first += 2) {
        if (first == last_sample) return {-1, -1};
    }
    if (first > last_sample) return {-1, -1};

#if defined(_M_X64) || defined(__x86_64__)
    for (int x = last_sample; x >= vector_end && x > first; x -= 2) {
        if (changed_pixel(x)) return {first, x};
    }
    for (int x = vector_end - 4; x >= (first & ~3); x -= 4) {
        if (const auto lanes = changed_block(x)) return {first, x + int(std::bit_width(lanes)) - 1};
    }
    return {first, first};
#else
    int last = last_sample;
    while (last > first && !changed_pixel(last)) last -= 2;
    return {first, last};
#endif
}

}  // namespace

bool compute_changed_rect(const uint8_t* prev_bgra, const uint8_t* next_bgra, int w, int h, int out_rect[4],
                          bool* identical) {
    if (!prev_bgra || !next_bgra || w <= 0 || h <= 0) {
        if (identical) *identical = false;
        out_rect[0] = 0;
        out_rect[1] = 0;
        out_rect[2] = w;
        out_rect[3] = h;
        return true;
    }
    const auto row_bytes = static_cast<size_t>(w) * 4;
    int first_row = 0;
    if (identical) {
        // Skip exactly equal blocks while preserving the even-row sampling grid.
        constexpr int rows_per_block = 32;
        while (first_row < h) {
            const auto rows = std::min(rows_per_block, h - first_row);
            const auto offset = static_cast<size_t>(first_row) * row_bytes;
            if (std::memcmp(prev_bgra + offset, next_bgra + offset, rows * row_bytes) != 0) break;
            first_row += rows;
        }
        *identical = first_row == h;
    }
    int min_x = w, min_y = h, max_x = -1, max_y = -1;
    for (int y = first_row; y < h; y += 2) {
        const auto* pr = prev_bgra + static_cast<size_t>(y) * row_bytes;
        const auto* nr = next_bgra + static_cast<size_t>(y) * row_bytes;
        if (same_frame_row(pr, nr, row_bytes)) continue;

        const auto [first_x, last_x] = changed_columns(pr, nr, w);
        if (first_x < 0) continue;
        min_x = std::min(min_x, first_x);
        min_y = std::min(min_y, y);
        max_x = std::max(max_x, last_x);
        max_y = y;
    }
    if (max_x < min_x || max_y < min_y) {
        out_rect[0] = out_rect[1] = out_rect[2] = out_rect[3] = 0;
        return false;
    }
    out_rect[0] = std::max(0, min_x - 2);
    out_rect[1] = std::max(0, min_y - 2);
    out_rect[2] = std::min(w - out_rect[0], max_x - min_x + 5);
    out_rect[3] = std::min(h - out_rect[1], max_y - min_y + 5);
    return true;
}

namespace {

thread_local bool g_last_bgra_jpeg_used_turbo = false;

#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
bool turbojpeg_enabled_for_capture() {
    wchar_t value[8]{};
    const DWORD len = GetEnvironmentVariableW(L"WPIN_JPEG_CODEC", value, static_cast<DWORD>(std::size(value)));
    if (len > 0 && len < std::size(value) && _wcsicmp(value, L"wic") == 0) return false;
    return true;
}
#endif

std::vector<uint8_t> encode_bgra_jpeg_wic(const uint8_t* bgra, int w, int h, float quality) {
    if (!bgra || w <= 0 || h <= 0) return {};
    const auto pixel_count = static_cast<uint64_t>(w) * h;
    if (pixel_count > std::numeric_limits<UINT>::max() / 3) return {};
    auto* f = wic_factory();
    if (!f) return {};
    ComPtr<IStream> mem;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, mem.GetAddressOf()))) return {};
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, enc.GetAddressOf())) ||
        FAILED(enc->Initialize(mem.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(frame.GetAddressOf(), props.GetAddressOf()))) {
        return {};
    }
    if (props) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT var{};
        VariantInit(&var);
        var.vt = VT_R4;
        var.fltVal = std::clamp(quality, 0.30f, 0.95f);
        props->Write(1, &opt, &var);
    }
    if (FAILED(frame->Initialize(props.Get())) || FAILED(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h)))) {
        return {};
    }
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    if (FAILED(frame->SetPixelFormat(&fmt)) || !IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR)) return {};
    thread_local std::vector<uint8_t> bgr;
    bgr.resize(static_cast<size_t>(pixel_count) * 3);
    pack_bgra_as_bgr(bgra, bgr.data(), static_cast<size_t>(pixel_count));
    if (FAILED(frame->WritePixels(static_cast<UINT>(h), static_cast<UINT>(w) * 3, static_cast<UINT>(bgr.size()),
                                  bgr.data())) ||
        FAILED(frame->Commit()) || FAILED(enc->Commit())) {
        return {};
    }
    STATSTG st{};
    HGLOBAL storage = nullptr;
    if (FAILED(mem->Stat(&st, STATFLAG_NONAME)) || st.cbSize.QuadPart == 0 ||
        FAILED(GetHGlobalFromStream(mem.Get(), &storage)) || !storage ||
        st.cbSize.QuadPart > GlobalSize(storage)) return {};
    const auto* bytes = static_cast<const uint8_t*>(GlobalLock(storage));
    if (!bytes) return {};
    struct Unlock { HGLOBAL handle; ~Unlock() { GlobalUnlock(handle); } } unlock{storage};
    return {bytes, bytes + static_cast<size_t>(st.cbSize.QuadPart)};
}

}  // namespace

std::vector<uint8_t> encode_bgra_jpeg(const uint8_t* bgra, int w, int h, float quality) {
    g_last_bgra_jpeg_used_turbo = false;
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
    // Use thread-local TurboJPEG by default (1.8x-2.2x faster on software render,
    // identical quality/bytes); fall back to WIC on failure or WPIN_JPEG_CODEC=wic.
    if (turbojpeg_enabled_for_capture()) {
        auto encoded = capture_detail::encode_turbojpeg(bgra, w, h, quality);
        if (!encoded.empty()) {
            g_last_bgra_jpeg_used_turbo = true;
            return encoded;
        }
    }
#endif
    return encode_bgra_jpeg_wic(bgra, w, h, quality);
}

std::vector<uint8_t> encode_realtime_jpeg(const uint8_t* bgra, int w, int h, float quality,
                                        CaptureTiming& timing) {
    timing.jpeg_turbo_applied = false;
#ifdef WPIN_HAS_LOW_LATENCY_SOFTWARE_CODECS
    if (turbojpeg_enabled_for_capture()) {
        auto encoded = capture_detail::encode_turbojpeg(bgra, w, h, quality);
        if (!encoded.empty()) {
            timing.jpeg_turbo_applied = true;
            return encoded;
        }
    }
#endif
    return encode_bgra_jpeg_wic(bgra, w, h, quality);
}

bool crop_jpeg_roi_wic(const std::vector<uint8_t>& jpeg, const int rect[4], int full_w, int full_h,
                       std::vector<uint8_t>& out_jpeg, int out_rect[4], float quality) {
    if (jpeg.empty() || !rect || rect[2] <= 0 || rect[3] <= 0 || full_w <= 0 || full_h <= 0) return false;
    const int margin = 16;
    const int x0 = std::clamp(rect[0] - margin, 0, full_w);
    const int y0 = std::clamp(rect[1] - margin, 0, full_h);
    const int x1 = std::clamp(rect[0] + rect[2] + margin, 0, full_w);
    const int y1 = std::clamp(rect[1] + rect[3] + margin, 0, full_h);
    const int cw = x1 - x0;
    const int ch = y1 - y0;
    if (cw <= 0 || ch <= 0) return false;
    if (double(cw) * double(ch) / (double(full_w) * double(full_h)) >= 0.50) return false;

    std::vector<uint8_t> full;
    int iw = 0, ih = 0;
    if (!decode_jpeg_to_bgra(jpeg, full, iw, ih)) return false;
    const double sx = double(iw) / double(full_w);
    const double sy = double(ih) / double(full_h);
    const int px0 = std::clamp(int(std::floor(x0 * sx)), 0, iw - 1);
    const int py0 = std::clamp(int(std::floor(y0 * sy)), 0, ih - 1);
    const int pw = std::clamp(int(std::ceil(cw * sx)), 1, iw - px0);
    const int ph = std::clamp(int(std::ceil(ch * sy)), 1, ih - py0);

    std::vector<uint8_t> crop(static_cast<size_t>(pw) * static_cast<size_t>(ph) * 4);
    for (int y = 0; y < ph; ++y) {
        std::memcpy(crop.data() + static_cast<size_t>(y) * pw * 4,
                    full.data() + (static_cast<size_t>(py0 + y) * iw + px0) * 4, static_cast<size_t>(pw) * 4);
    }
    out_jpeg = encode_bgra_jpeg(crop.data(), pw, ph, quality);
    if (out_jpeg.empty()) return false;
    out_rect[0] = x0;
    out_rect[1] = y0;
    out_rect[2] = cw;
    out_rect[3] = ch;
    return true;
}

struct SingleWindowCapturer::Impl {
    HWND target = nullptr;
    DWORD target_pid = 0;
    bool low_latency_window = false;
    int max_edge = 1280;
    float jpeg_quality = 0.72f;
    bool measure_density = false;
    uint32_t seq = 0;
    capture_detail::ImageHistory history;
    bool last_jpeg_turbo = false;
    PrintWindowBitmap print_window;
    WindowScale scale;
    std::vector<uint8_t> raw_bgra;
    std::vector<uint8_t> scaled_bgra;
    std::vector<MaskRect> masks;
    std::vector<MaskRect> observed_masks;
    std::function<bool(HWND, std::vector<MaskRect>&, std::string&)> mask_provider;
    std::string backend = "PrintWindow";
    WgcWindowCapture wgc;
};

SingleWindowCapturer::SingleWindowCapturer() : impl_(std::make_unique<Impl>()) {}
SingleWindowCapturer::~SingleWindowCapturer() = default;

bool SingleWindowCapturer::is_wgc_available() { return WgcWindowCapture::is_supported(); }

void SingleWindowCapturer::release_capture_resources() {
    impl_->wgc.reset();
    impl_->print_window.reset();
    impl_->history.clear();
}

void SingleWindowCapturer::set_target(HWND hwnd, bool low_latency_window) {
    if (impl_->target != hwnd || impl_->low_latency_window != low_latency_window) release_capture_resources();
    impl_->target = hwnd;
    impl_->low_latency_window = low_latency_window;
    impl_->target_pid = 0;
    if (hwnd) {
        GetWindowThreadProcessId(hwnd, &impl_->target_pid);
        uia_guard::set_multi_window_mode(false);
    }
    impl_->history.clear();
}

void SingleWindowCapturer::set_max_edge(int px) { impl_->max_edge = px < 0 ? 0 : px; }
void SingleWindowCapturer::set_live_density(bool enabled) { impl_->measure_density = enabled; }
void SingleWindowCapturer::set_jpeg_quality(float q) { impl_->jpeg_quality = std::clamp(q, 0.30f, 0.95f); }
void SingleWindowCapturer::set_mask_provider(std::function<bool(HWND, std::vector<MaskRect>&, std::string&)> fn) {
    impl_->mask_provider = std::move(fn);
}
const char* SingleWindowCapturer::active_backend() const { return impl_->backend.c_str(); }

void SingleWindowCapturer::stamp_seq_watermark(std::vector<uint8_t>& bgra, int w, int h, uint32_t seq) {
    if (w < 64 || h < 2 || bgra.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4) return;
    // Stamp 64-bit [magic:32][seq:32] into top row as 64 crisp 1px-tall high-contrast blocks.
    const uint64_t bits = (static_cast<uint64_t>(kWatermarkMagic) << 32) | static_cast<uint64_t>(seq);
    for (int i = 0; i < 64; ++i) {
        const bool on = ((bits >> (63 - i)) & 1ULL) != 0;
        const uint8_t v = on ? 250 : 5;
        uint8_t* p = bgra.data() + static_cast<size_t>(i) * 4;
        p[0] = v;
        p[1] = v;
        p[2] = v;
        p[3] = 255;
    }
}

bool SingleWindowCapturer::read_seq_watermark(const uint8_t* bgra, int w, int h, uint32_t& seq_out) {
    if (!bgra || w < 64 || h < 2) return false;
    uint64_t bits = 0;
    for (int i = 0; i < 64; ++i) {
        const uint8_t* p = bgra + static_cast<size_t>(i) * 4;
        const int lum = (int(p[0]) + int(p[1]) + int(p[2])) / 3;
        bits = (bits << 1) | (lum >= 128 ? 1ULL : 0ULL);
    }
    if (static_cast<uint32_t>(bits >> 32) != kWatermarkMagic) return false;
    seq_out = static_cast<uint32_t>(bits & 0xFFFFFFFFULL);
    return true;
}

bool SingleWindowCapturer::capture_frame(CapturedFrame& out, bool encode_jpeg, bool keep_bgra,
                                        bool measure_for_test, DibMode dib_mode) {
    out = {};
    const auto preflight_started = capture_detail::Clock::now();
    HWND hwnd = impl_->target;
    DWORD current_pid = 0;
    if (hwnd) GetWindowThreadProcessId(hwnd, &current_pid);
    if (!hwnd || !current_pid || current_pid != impl_->target_pid || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        out.privacy_held = true;
        out.hold_reason = "window_closed";
        release_capture_resources();
        return false;
    }

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) {
        out.privacy_held = true;
        out.hold_reason = "window_rect_failed";
        release_capture_resources();
        return false;
    }
    const auto check_window = [&] {
        DWORD pid = 0;
        RECT bounds{};
        return GetWindowThreadProcessId(hwnd, &pid) && pid == impl_->target_pid && IsWindowVisible(hwnd) &&
               !IsIconic(hwnd) && GetWindowRect(hwnd, &bounds) && EqualRect(&wr, &bounds);
    };
    const auto inspect_masks = [&](std::vector<MaskRect>& regions, MaskScanTrace& trace) {
        if (!impl_->mask_provider) return check_window();
        std::string detail;
        const auto scan = [&] { return impl_->mask_provider(hwnd, regions, detail); };
        const auto measured_scan = [&] {
            struct RestoreTrace {
                MaskScanTrace* previous;
                ~RestoreTrace() { capture_detail::mask_scan_trace = previous; }
            };
            const RestoreTrace restore{capture_detail::mask_scan_trace};
            capture_detail::mask_scan_trace = &trace;
            return scan();
        };
        if (!(measure_for_test ? measured_scan() : scan())) {
            out.hold_reason = detail.empty() ? "privacy_check_failed" : detail;
            return false;
        }
        return check_window();
    };
    const auto privacy_hold = [&] {
        impl_->raw_bgra.clear();
        release_capture_resources();
        out.privacy_held = true;
        if (out.hold_reason.empty()) out.hold_reason = "window_or_password_geometry_changed";
        return false;
    };
    auto& masks = impl_->masks;
    masks.clear();
    if (!inspect_masks(masks, out.timing.pre_mask_scan)) return privacy_hold();

    const int w = wr.right - wr.left;
    const int h = wr.bottom - wr.top;
    if (w < 16 || h < 16 || w > 16384 || h > 16384) {
        out.privacy_held = true;
        out.hold_reason = "invalid_window_size";
        release_capture_resources();
        return false;
    }

    const size_t raw_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
    const bool large_window = w >= 720 && h >= 720 && size_t(w) * h >= 1280u * 720u;
    const bool request_dib = (dib_mode == DibMode::DirectLarge && large_window) ||
                             (dib_mode == DibMode::AnySizeForTest && measure_for_test);
    const bool lease_enabled = request_dib && keep_bgra && encode_jpeg && impl_->mask_provider &&
        (impl_->max_edge <= 0 || std::max(w, h) <= impl_->max_edge);
    const auto pixels_started = capture_detail::Clock::now();
    double captured_s = 0.0;
    // Prefer PrintWindow first by default; allow explicit WGC-first benchmarking via
    // WPIN_CAPTURE_BACKEND=wgc so we can compare real Windows 10/11 latency A/B.
    wchar_t backend_env[32]{};
    const DWORD backend_len = GetEnvironmentVariableW(L"WPIN_CAPTURE_BACKEND", backend_env,
                                                      static_cast<DWORD>(std::size(backend_env)));
    const bool prefer_wgc = backend_len > 0 && backend_len < std::size(backend_env) &&
                            _wcsicmp(backend_env, L"wgc") == 0;
    bool using_wgc = false;
    uint8_t* raw = nullptr;
    if (prefer_wgc && impl_->wgc.read(hwnd, wr, impl_->raw_bgra, captured_s)) {
        if (impl_->raw_bgra.size() != raw_bytes) return privacy_hold();
        using_wgc = true;
        raw = impl_->raw_bgra.data();
        impl_->backend = "WGC";
    } else if (impl_->print_window.capture(hwnd, wr, w, h, impl_->low_latency_window, check_window,
                                           impl_->backend, captured_s,
                                           measure_for_test ? &out.timing.print_window : nullptr, lease_enabled)) {
        raw = impl_->print_window.pixels;
    } else if (!prefer_wgc && impl_->wgc.read(hwnd, wr, impl_->raw_bgra, captured_s)) {
        if (impl_->raw_bgra.size() != raw_bytes) return privacy_hold();
        using_wgc = true;
        raw = impl_->raw_bgra.data();
        impl_->backend = "WGC";
    } else {
        out.hold_reason = "window_capture_failed";
        return privacy_hold();
    }

    const auto pixels_finished = capture_detail::Clock::now();
    if (!check_window()) return privacy_hold();
    if (impl_->mask_provider) {
        // Pixel capture and accessibility enumeration are separate operations.
        // Never release a frame if the selected window or its mask set changed.
        auto& after = impl_->observed_masks;
        after.clear();
        const auto tuple = [](const MaskRect& r) { return std::tie(r.x, r.y, r.w, r.h); };
        const auto order = [&](const MaskRect& a, const MaskRect& b) { return tuple(a) < tuple(b); };
        if (!inspect_masks(after, out.timing.post_mask_scan) || masks.size() != after.size()) return privacy_hold();
        std::sort(masks.begin(), masks.end(), order);
        std::sort(after.begin(), after.end(), order);
        if (!std::equal(masks.begin(), masks.end(), after.begin(), [&](const MaskRect& a, const MaskRect& b) {
                return tuple(a) == tuple(b);
            })) return privacy_hold();
    }
    const auto pre_privacy_ms = capture_detail::elapsed_ms(preflight_started, pixels_started);
    const auto post_privacy_ms = capture_detail::elapsed_ms(pixels_finished);
    out.timing.privacy_ms = pre_privacy_ms + post_privacy_ms;
    out.timing.capture_ms = capture_detail::elapsed_ms(pixels_started, pixels_finished);
    if (measure_for_test) {
        out.timing.pre_privacy_ms = pre_privacy_ms;
        out.timing.post_privacy_ms = post_privacy_ms;
        out.timing.pixels_started_s = capture_detail::seconds(pixels_started);
        out.timing.pixels_finished_s = capture_detail::seconds(pixels_finished);
        out.timing.actual_source_s = captured_s;
    }

    if (impl_->mask_provider) out.source_masks.emplace(masks);
    // Apply solid black privacy masks over all detected password fields (+4px safety margin).
    for (auto& m : masks) {
        const int x0 = std::clamp<int64_t>(int64_t(m.x) - 4, 0, w);
        const int y0 = std::clamp<int64_t>(int64_t(m.y) - 4, 0, h);
        const int x1 = std::clamp<int64_t>(int64_t(m.x) + m.w + 4, 0, w);
        const int y1 = std::clamp<int64_t>(int64_t(m.y) + m.h + 4, 0, h);
        m = {x0, y0, x1 - x0, y1 - y0};
        if (m.w <= 0 || m.h <= 0) continue;
        for (int y = y0; y < y1; ++y) {
            std::memset(raw + (static_cast<size_t>(y) * w + x0) * 4, 0, static_cast<size_t>(m.w) * 4);
        }
    }

    // Optional downscale honoring user quality selection (720p / 1080p / 4K / Native).
    int out_w = w, out_h = h;
    if (impl_->max_edge > 0 && std::max(w, h) > impl_->max_edge) {
        const double factor = static_cast<double>(impl_->max_edge) / static_cast<double>(std::max(w, h));
        out_w = std::max(16, static_cast<int>(std::floor(w * factor / 2.0) * 2.0));
        out_h = std::max(16, static_cast<int>(std::floor(h * factor / 2.0) * 2.0));
    }
    auto* movable = using_wgc ? &impl_->raw_bgra : nullptr;
    const uint8_t* final_ptr = raw;
    if (out_w != w || out_h != h) {
        impl_->scaled_bgra.resize(static_cast<size_t>(out_w) * static_cast<size_t>(out_h) * 4);
        impl_->scale.nearest(raw, w, h, impl_->scaled_bgra.data(), out_w, out_h);
        movable = &impl_->scaled_bgra;
        final_ptr = impl_->scaled_bgra.data();
    } else {
        static const bool fast_frame = [] {
            wchar_t value[2]{};
            return !(GetEnvironmentVariableW(L"WPIN_LAB_FAST_FRAME", value, 2) == 1 && value[0] == L'0');
        }();
#if defined(_M_X64) || defined(__x86_64__)
        if (fast_frame) {
            const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
            size_t i = 0;
            for (; i + 64 <= raw_bytes; i += 64) {
                auto* p = reinterpret_cast<__m128i*>(raw + i);
                _mm_storeu_si128(p + 0, _mm_or_si128(_mm_loadu_si128(p + 0), alpha_mask));
                _mm_storeu_si128(p + 1, _mm_or_si128(_mm_loadu_si128(p + 1), alpha_mask));
                _mm_storeu_si128(p + 2, _mm_or_si128(_mm_loadu_si128(p + 2), alpha_mask));
                _mm_storeu_si128(p + 3, _mm_or_si128(_mm_loadu_si128(p + 3), alpha_mask));
            }
            for (; i + 16 <= raw_bytes; i += 16) {
                auto* p = reinterpret_cast<__m128i*>(raw + i);
                _mm_storeu_si128(p, _mm_or_si128(_mm_loadu_si128(p), alpha_mask));
            }
            for (i += 3; i < raw_bytes; i += 4) raw[i] = 255;
        } else
#endif
        {
            for (size_t i = 3; i < raw_bytes; i += 4) raw[i] = 255;
        }
    }

    out.seq = ++impl_->seq;
    out.width = out_w;
    out.height = out_h;
    out.win_x = wr.left;
    out.win_y = wr.top;
    out.win_w = w;
    out.win_h = h;
    out.dpi_scale = window_dpi_scale(hwnd);
    out.captured_s = captured_s;
    for (const auto& m : masks) {
        if (m.w <= 0 || m.h <= 0) continue;
        const int left = m.x * out_w / w, top = m.y * out_h / h;
        const int right = ((m.x + m.w) * out_w + w - 1) / w;
        const int bottom = ((m.y + m.h) * out_h + h - 1) / h;
        out.password_masks.push_back({left, top, right - left, bottom - top});
    }
    out.password_masked = !out.password_masks.empty();
    out.capture_backend = impl_->backend;

    impl_->history.prepare(out, final_ptr, encode_jpeg, impl_->jpeg_quality, impl_->measure_density);
    if (!encode_jpeg || out.jpeg.empty()) {
        impl_->last_jpeg_turbo = false;
    } else if (!out.timing.jpeg_reused) {
        impl_->last_jpeg_turbo = g_last_bgra_jpeg_used_turbo;
    }
    out.timing.jpeg_turbo_applied = encode_jpeg && impl_->last_jpeg_turbo && !out.jpeg.empty();
    if (lease_enabled && !movable && !using_wgc && !out.jpeg.empty()) {
        out.timing.dib_allocation = 3; // copy fallback
        if (auto dib = impl_->print_window.lease_pixels()) {
            out.timing.dib_allocation = impl_->print_window.reused_slot() ? 2 : 1;
            out.timing.dib_shared = true;
            impl_->history.store_dib(out, std::move(dib));
            return true;
        }
    }
    if (movable) impl_->history.store(out, *movable, keep_bgra);
    else impl_->history.store(out, final_ptr, keep_bgra);
    return true;
}

}  // namespace wpin::client

#endif
