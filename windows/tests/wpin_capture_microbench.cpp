#include "wpin_capture.hpp"

#include "ecu_json.hpp"
#include "ecu_win.hpp"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace {

using ecu::json::Value;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr int kSamples = 60;
constexpr int kWarmup = 8;
constexpr UINT kWidth4k = 3840;
constexpr UINT kHeight4k = 2160;
constexpr D3D11_BOX kRegion{1713, 931, 0, 1833, 1011, 1};
constexpr UINT kRegionWidth = kRegion.right - kRegion.left;
constexpr UINT kRegionHeight = kRegion.bottom - kRegion.top;

double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

Value summary(std::vector<double> times) {
    std::sort(times.begin(), times.end());
    Value result = Value::object();
    const auto samples = times.size();
    result["samples"] = static_cast<int64_t>(samples);
    result["p50_ms"] = times[(samples * 50 + 99) / 100 - 1];
    result["p95_ms"] = times[(samples * 95 + 99) / 100 - 1];
    return result;
}

bool fail(Value& result, const char* message, HRESULT hr = S_OK) {
    result["error"] = message;
    if (FAILED(hr)) result["hresult"] = static_cast<int64_t>(static_cast<uint32_t>(hr));
    return false;
}

bool compare_wide_changes(Value& result, int width, int height, const std::vector<uint8_t>& before,
                          std::vector<uint8_t>& interior) {
    const auto paint_region = [width](std::vector<uint8_t>& pixels, int left, int top, int right, int bottom) {
        for (int y = top; y < bottom; ++y) {
            for (int x = left; x < right; ++x) {
                pixels[(static_cast<size_t>(y) * width + x) * 4] = 0xe0;
            }
        }
    };
    const int left = (width / 4) & ~1;
    const int top = (height / 4) & ~1;
    const int right = width - left;
    const int bottom = height - top;
    paint_region(interior, left, top, right, bottom);

    auto edge = before;
    const int edge_top = (height / 2) & ~1;
    paint_region(edge, 0, edge_top, width, height);

    struct Trial {
        const char* name;
        const std::vector<uint8_t>& pixels;
        std::array<int, 4> expected;
        std::vector<double> times;
    };
    // All bounds are even. The interior patch's last sampled coordinate is two before
    // its exclusive bound. The other patch reaches the frame's left, right, and bottom edges.
    std::array<Trial, 2> trials{{
        {"wide_changed_region", interior, {left - 2, top - 2, right - left + 3, bottom - top + 3}, {}},
        {"wide_changed_region_to_edge", edge, {0, edge_top - 2, width, height - edge_top + 2}, {}},
    }};
    for (auto& trial : trials) trial.times.reserve(kSamples);
    for (int sample = -kWarmup; sample < kSamples; ++sample) {
        const auto first = static_cast<size_t>(sample + kWarmup) % trials.size();
        for (size_t offset = 0; offset < trials.size(); ++offset) {
            auto& trial = trials[(first + offset) % trials.size()];
            std::array<int, 4> rect{};
            const auto start = Clock::now();
            const bool detected = wpin::client::compute_changed_rect(before.data(), trial.pixels.data(),
                                                                     width, height, rect.data());
            const double duration = elapsed_ms(start);
            if (!detected || rect != trial.expected) {
                result["sample"] = sample + 1;
                result["case"] = trial.name;
                return fail(result, "宽区域变化检测结果与预期不符");
            }
            if (sample >= 0) trial.times.push_back(duration);
        }
    }
    for (auto& trial : trials) result[trial.name] = summary(std::move(trial.times));
    return true;
}

bool verify_stride_and_edges(Value& result) {
    constexpr int width = 7, height = 5;
    const std::array<uint8_t, width * height * 4> before{};
    auto after = before;
    after[0] = after[1] = after[2] = 6;  // Sum exactly 18.
    after[5 * 4] = 90;  // Odd column.
    after[3 * width * 4] = 90;  // Odd row.
    after[6 * 4 + 3] = 255;  // Alpha-only change on a sampled pixel.
    std::array<int, 4> rect{1, 1, 1, 1};
    if (wpin::client::compute_changed_rect(before.data(), after.data(), width, height, rect.data()) ||
        rect != std::array{0, 0, 0, 0}) {
        return fail(result, "变化检测误报采样范围外或未超过阈值的像素");
    }

    constexpr auto last = (width * height - 1) * 4;
    after[last] = 7;
    after[last + 1] = after[last + 2] = 6;  // Sum 19 at the last sampled pixel.
    if (!wpin::client::compute_changed_rect(before.data(), after.data(), width, height, rect.data()) ||
        rect != std::array{4, 2, 3, 3}) {
        return fail(result, "变化检测遗漏末尾像素或边缘裁剪不符");
    }
    return true;
}

bool compare_frames(Value& result, int width, int height) {
    result["width"] = width;
    result["height"] = height;
    const std::vector<uint8_t> before(static_cast<size_t>(width) * height * 4, 0x30);
    auto after = before;
    const int x = (width / 2) & ~1;
    const int y = (height / 2) & ~1;
    for (const bool changed : {false, true}) {
        if (changed) after[(static_cast<size_t>(y) * width + x) * 4] = 0xe0;
        const auto expected = changed ? std::array{x - 2, y - 2, 5, 5} : std::array{0, 0, 0, 0};
        std::vector<double> times;
        times.reserve(kSamples);
        for (int sample = -kWarmup; sample < kSamples; ++sample) {
            std::array<int, 4> rect{};
            const auto start = Clock::now();
            const bool detected = wpin::client::compute_changed_rect(before.data(), after.data(),
                                                                     width, height, rect.data());
            const double duration = elapsed_ms(start);
            if (detected != changed || rect != expected) {
                result["sample"] = sample + 1;
                result["case"] = changed ? "one_changed_pixel" : "identical";
                return fail(result, "变化检测结果与预期不符");
            }
            if (sample >= 0) times.push_back(duration);
        }
        result[changed ? "one_changed_pixel" : "identical"] = summary(std::move(times));
    }
    const auto center = (static_cast<size_t>(y) * width + x) * 4;
    after[center] = before[center];
    return compare_wide_changes(result, width, height, before, after);
}

bool compare_jpeg_reuse(Value& result, int width, int height) {
    const std::vector<uint8_t> before(static_cast<size_t>(width) * height * 4, 0x30);
    auto after = before;
    struct Scene {
        const char* name;
        int changed_row;
        bool alpha_only;
    };
    const Scene scenes[] = {{"identical", -1, false}, {"early_change", 2, false},
                            {"late_change", (height - 4) & ~1, false},
                            {"last_row_alpha", height - 1, true}};
    for (const auto& scene : scenes) {
        const int x = (width / 2) & ~1;
        const bool expected_equal = scene.changed_row < 0;
        const bool expected_change = !expected_equal && !scene.alpha_only;
        const auto expected_rect = expected_change ? std::array{x - 2, scene.changed_row - 2, 5, 5}
                                                   : std::array{0, 0, 0, 0};
        const auto offset = expected_equal ? size_t{0}
            : (static_cast<size_t>(scene.changed_row) * width + x) * 4 + (scene.alpha_only ? 3 : 0);
        if (!expected_equal) after[offset] = 0xff;
        std::array<std::vector<double>, 2> durations;
        for (auto& samples : durations) samples.reserve(kSamples);
        for (int sample = -kWarmup; sample < kSamples; ++sample) {
            for (int pass = 0; pass < 2; ++pass) {
                const bool reuse_prefix = ((sample + kWarmup + pass) & 1) != 0;
                std::array<int, 4> rect{};
                bool equal = false;
                bool changed = false;
                const auto start = Clock::now();
                if (reuse_prefix) {
                    changed = wpin::client::compute_changed_rect(before.data(), after.data(), width, height,
                                                                 rect.data(), &equal);
                } else {
                    equal = std::memcmp(before.data(), after.data(), before.size()) == 0;
                    if (!equal) {
                        changed = wpin::client::compute_changed_rect(before.data(), after.data(), width, height,
                                                                     rect.data());
                    }
                }
                const double duration = elapsed_ms(start);
                if (equal != expected_equal || changed != expected_change || rect != expected_rect) {
                    result["case"] = scene.name;
                    return fail(result, "JPEG 缓存判定或变化范围不符");
                }
                if (sample >= 0) durations[reuse_prefix].push_back(duration);
            }
        }
        auto& case_result = result[scene.name];
        case_result["baseline"] = summary(std::move(durations[0]));
        case_result["prefix"] = summary(std::move(durations[1]));
        after[offset] = before[offset];
    }
    return true;
}

bool encode_jpeg(Value& result) {
    // Match the R27 720p WIC benchmark's input, quality, and sample count.
    constexpr int width = 1280, height = 720, samples = 30;
    constexpr float quality = 0.72f;
    const std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4, 90);
    std::vector<double> times;
    times.reserve(samples);
    size_t bytes = 0;
    for (int i = -1; i < samples; ++i) {
        const auto start = Clock::now();
        const auto jpeg = wpin::client::encode_bgra_jpeg(bgra.data(), width, height, quality);
        const auto duration = elapsed_ms(start);
        bytes = jpeg.size();
        if (bytes < 4 || jpeg[0] != 0xff || jpeg[1] != 0xd8 || jpeg[bytes - 2] != 0xff || jpeg.back() != 0xd9)
            return fail(result, "WIC 编码未返回完整 JPEG");
        if (i >= 0) times.push_back(duration);
    }
    result = summary(std::move(times));
    result["warmup_samples"] = 1;
    result["width"] = width;
    result["height"] = height;
    result["quality"] = 0.72;
    result["jpeg_bytes"] = static_cast<int64_t>(bytes);
    return true;
}

Value adapter_luid(LUID luid) {
    auto result = Value::object();
    result["high_part"] = static_cast<int64_t>(luid.HighPart);
    result["low_part"] = static_cast<int64_t>(luid.LowPart);
    return result;
}

bool is_software_renderer(const DXGI_ADAPTER_DESC1& desc) {
    // A Microsoft Basic Render Driver with display outputs can omit the software flag.
    return (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
           (desc.VendorId == 0x1414 && desc.DeviceId == 0x008c) ||
           CompareStringOrdinal(desc.Description, -1, L"Microsoft Basic Render Driver", -1, TRUE) == CSTR_EQUAL;
}

bool select_readback_adapter(const wchar_t* name, ComPtr<IDXGIAdapter1>& selected, LUID& luid, Value& result) {
    ComPtr<IDXGIFactory1> factory;
    auto hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(hr)) return fail(result, "无法创建设备枚举器", hr);

    for (UINT index = 0; ; ++index) {
        ComPtr<IDXGIAdapter1> candidate;
        hr = factory->EnumAdapters1(index, candidate.GetAddressOf());
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) return fail(result, "无法枚举 DXGI 适配器", hr);
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(hr = candidate->GetDesc1(&desc))) return fail(result, "无法读取 DXGI 适配器信息", hr);
        if (is_software_renderer(desc) ||
            CompareStringOrdinal(desc.Description, -1, name, -1, TRUE) != CSTR_EQUAL) continue;
        if (selected) return fail(result, "指定的 DXGI 适配器名称有多个硬件匹配");
        selected = std::move(candidate);
        luid = desc.AdapterLuid;
    }
    return selected || fail(result, "未找到指定的非软件 DXGI 适配器");
}

bool read_texture(Value& result) {
    constexpr DWORD adapter_name_capacity = 128;
    wchar_t requested_name[adapter_name_capacity]{};
    const DWORD name_length = GetEnvironmentVariableW(L"WPIN_BENCH_DXGI_ADAPTER", requested_name,
                                                      adapter_name_capacity);
    result["adapter_selection"] = name_length ? "explicit" : "default";
    if (name_length >= adapter_name_capacity) return fail(result, "指定的 DXGI 适配器名称过长");
    ComPtr<IDXGIAdapter1> selected;
    LUID selected_luid{};
    if (name_length) {
        result["requested_adapter"] = ecu::win::utf8(requested_name);
        result["adapter_binding_verified"] = false;
        if (!select_readback_adapter(requested_name, selected, selected_luid, result)) return false;
        result["requested_adapter_luid"] = adapter_luid(selected_luid);
    }

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL feature_level{};
    const auto create_device = [&](IDXGIAdapter* adapter, D3D_DRIVER_TYPE type) {
        return D3D11CreateDevice(adapter, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, device.ReleaseAndGetAddressOf(), &feature_level,
                                 context.ReleaseAndGetAddressOf());
    };
    HRESULT hr = create_device(selected.Get(), selected ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE);
    const bool warp = !selected && FAILED(hr);
    if (warp) {
        result["hardware_create_hresult"] = static_cast<int64_t>(static_cast<uint32_t>(hr));
        hr = create_device(nullptr, D3D_DRIVER_TYPE_WARP);
    }
    if (FAILED(hr)) return fail(result, selected ? "无法在指定适配器上创建 D3D11 设备" : "无法创建设备", hr);
    result["driver"] = warp ? "D3D11-WARP" : "D3D11-HARDWARE";
    result["feature_level"] = static_cast<int>(feature_level);

    ComPtr<IDXGIDevice> dxgi_device;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIAdapter1> adapter_info;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(hr = device.As(&dxgi_device)) || FAILED(hr = dxgi_device->GetAdapter(adapter.GetAddressOf())) ||
        FAILED(hr = adapter.As(&adapter_info)) || FAILED(hr = adapter_info->GetDesc1(&desc)))
        return fail(result, "无法取得 DXGI 适配器信息", hr);
    result["adapter"] = ecu::win::utf8(desc.Description);
    const bool software = is_software_renderer(desc);
    result["software_adapter"] = software;
    result["vendor_id"] = static_cast<int64_t>(desc.VendorId);
    result["device_id"] = static_cast<int64_t>(desc.DeviceId);
    result["dedicated_video_bytes"] = static_cast<int64_t>(desc.DedicatedVideoMemory);
    result["adapter_luid"] = adapter_luid(desc.AdapterLuid);
    if (selected) {
        const bool binding_verified = !software &&
                                      desc.AdapterLuid.HighPart == selected_luid.HighPart &&
                                      desc.AdapterLuid.LowPart == selected_luid.LowPart;
        result["adapter_binding_verified"] = binding_verified;
        if (!binding_verified) return fail(result, "D3D11 设备的实际适配器与选定设备不一致");
    }

    std::vector<uint32_t> pixels(static_cast<size_t>(kWidth4k) * kHeight4k);
    for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = static_cast<uint32_t>(i) | 0xff000000u;
    D3D11_TEXTURE2D_DESC texture{};
    texture.Width = kWidth4k;
    texture.Height = kHeight4k;
    texture.MipLevels = texture.ArraySize = 1;
    texture.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texture.SampleDesc.Count = 1;
    texture.Usage = D3D11_USAGE_IMMUTABLE;
    texture.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const D3D11_SUBRESOURCE_DATA data{pixels.data(), kWidth4k * sizeof(uint32_t), 0};
    ComPtr<ID3D11Texture2D> source, full, region;
    if (FAILED(hr = device->CreateTexture2D(&texture, &data, source.GetAddressOf())))
        return fail(result, "无法创建 4K 源纹理", hr);
    texture.Usage = D3D11_USAGE_STAGING;
    texture.BindFlags = 0;
    texture.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(hr = device->CreateTexture2D(&texture, nullptr, full.GetAddressOf())))
        return fail(result, "无法创建整图 staging 纹理", hr);
    texture.Width = kRegionWidth;
    texture.Height = kRegionHeight;
    if (FAILED(hr = device->CreateTexture2D(&texture, nullptr, region.GetAddressOf())))
        return fail(result, "无法创建小选区 staging 纹理", hr);

    std::vector<uint32_t> readback(static_cast<size_t>(kRegionWidth) * kRegionHeight);
    std::vector<double> region_times, full_times;
    region_times.reserve(kSamples);
    full_times.reserve(kSamples);
    for (int sample = -kWarmup; sample < kSamples; ++sample) {
        const bool region_first = sample % 2 == 0;
        for (const bool region_only : {region_first, !region_first}) {
            auto* staging = region_only ? region.Get() : full.Get();
            const UINT x = region_only ? 0 : kRegion.left;
            const UINT y = region_only ? 0 : kRegion.top;
            const auto start = Clock::now();
            if (region_only) context->CopySubresourceRegion(staging, 0, 0, 0, 0, source.Get(), 0, &kRegion);
            else context->CopyResource(staging, source.Get());
            D3D11_MAPPED_SUBRESOURCE mapping{};
            hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &mapping);
            if (FAILED(hr)) return fail(result, region_only ? "小选区读回失败" : "整图读回失败", hr);
            const auto* mapped = static_cast<const uint8_t*>(mapping.pData);
            const size_t row_bytes = kRegionWidth * sizeof(uint32_t);
            for (UINT row = 0; row < kRegionHeight; ++row) {
                std::memcpy(readback.data() + row * kRegionWidth,
                            mapped + static_cast<size_t>(y + row) * mapping.RowPitch + x * sizeof(uint32_t), row_bytes);
            }
            context->Unmap(staging, 0);
            const double duration = elapsed_ms(start);
            for (UINT row = 0; row < kRegionHeight; ++row) {
                const auto* expected = pixels.data() + static_cast<size_t>(kRegion.top + row) * kWidth4k + kRegion.left;
                if (std::memcmp(readback.data() + row * kRegionWidth, expected, row_bytes) != 0) {
                    result["sample"] = sample + 1;
                    return fail(result, region_only ? "小选区读回像素不符" : "整图读回像素不符");
                }
            }
            if (sample >= 0) (region_only ? region_times : full_times).push_back(duration);
        }
    }
    result["roi_only"] = summary(std::move(region_times));
    result["full_texture"] = summary(std::move(full_times));
    result["same_pixels"] = true;
    return true;
}

}  // namespace

int main() {
    Value report = Value::object();
    report["warmup_samples"] = kWarmup;
    report["description"] = "BGRA 帧比较、720p WIC JPEG 编码和 4K 纹理选区读回。";
    auto& stride_boundary = report["stride_boundary"] = Value::object();
    const bool stride_ok = verify_stride_and_edges(stride_boundary);
    stride_boundary["ok"] = stride_ok;
    auto& diff = report["frame_diff"] = Value::array();
    bool all_diffs_ok = true;
    constexpr int sizes[][2] = {{480, 320}, {1280, 720}, {3840, 2160}};
    for (const auto& size : sizes) {
        auto& result = diff.as_array().emplace_back(Value::object());
        const bool ok = compare_frames(result, size[0], size[1]);
        const bool reuse_ok = compare_jpeg_reuse(result["jpeg_reuse_comparison"], size[0], size[1]);
        result["ok"] = ok && reuse_ok;
        all_diffs_ok &= ok && reuse_ok;
    }
    auto& readback = report["texture_readback"] = Value::object();
    readback["timing"] = "从发起纹理复制到 Map、复制同一选区像素并完成 Unmap。";
    readback["width"] = static_cast<int>(kWidth4k);
    readback["height"] = static_cast<int>(kHeight4k);
    readback["roi"] = Value::Array{static_cast<int>(kRegion.left), static_cast<int>(kRegion.top),
                                  static_cast<int>(kRegionWidth), static_cast<int>(kRegionHeight)};
    const bool readback_ok = read_texture(readback);
    readback["ok"] = readback_ok;
    auto& jpeg = report["jpeg_encode"] = Value::object();
    const bool jpeg_ok = encode_jpeg(jpeg);
    jpeg["ok"] = jpeg_ok;
    const bool ok = stride_ok && all_diffs_ok && readback_ok && jpeg_ok;
    report["ok"] = ok;
    std::puts(ecu::json::dump(report).c_str());
    return ok ? 0 : 1;
}
