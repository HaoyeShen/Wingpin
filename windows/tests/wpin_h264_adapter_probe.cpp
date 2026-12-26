#include <windows.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

// Windows SDK mfapi.h gates these declarations on NTDDI_WIN10_RS1.
// Source: https://github.com/microsoft/win32metadata/blob/main/generation/WinSDK/RecompiledIdlHeaders/um/mfapi.h
constexpr GUID kMftEnumAdapterLuid{0x1d39518c, 0xe220, 0x4da8,
                                   {0xa0, 0x7f, 0xba, 0x17, 0x25, 0x52, 0xd6, 0xb1}};
using MftEnum2 = HRESULT (WINAPI *)(GUID, UINT32, const MFT_REGISTER_TYPE_INFO*,
                                    const MFT_REGISTER_TYPE_INFO*, IMFAttributes*,
                                    IMFActivate***, UINT32*);

struct AdapterResult {
    DXGI_ADAPTER_DESC1 desc{};
    const char* status = "not_queried";
    std::optional<HRESULT> hresult;
    std::optional<UINT32> candidates;
};

struct ActivationArray {
    IMFActivate** items = nullptr;
    UINT32 count = 0;

    ~ActivationArray() {
        if (items) {
            for (UINT32 i = 0; i < count; ++i) {
                if (items[i]) items[i]->Release();
            }
            CoTaskMemFree(items);
        }
    }
};

// mfplat.dll is already loaded by the MFStartup/MFCreateAttributes imports.
MftEnum2 find_mft_enum2() {
    const HMODULE module = GetModuleHandleW(L"mfplat.dll");
    if (!module) return nullptr;
    const FARPROC address = GetProcAddress(module, "MFTEnum2");
    if (!address) return nullptr;
    MftEnum2 function = nullptr;
    static_assert(sizeof(function) == sizeof(address));
    // Preserve the Windows function pointer representation without a warning-prone cast.
    std::memcpy(&function, &address, sizeof(function));
    return function;
}

bool is_software(const DXGI_ADAPTER_DESC1& desc) {
    // Microsoft documents a Basic Render Driver fallback that may lack the SOFTWARE flag.
    // https://learn.microsoft.com/windows/win32/direct3ddxgi/d3d10-graphics-programming-guide-dxgi
    return (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
           (desc.VendorId == 0x1414 && desc.DeviceId == 0x8c) ||
           std::wstring_view(desc.Description) == L"Microsoft Basic Render Driver";
}

HRESULT enumerate_adapters(std::vector<AdapterResult>& adapters) {
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(hr)) return hr;
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapters1(index, adapter.GetAddressOf());
        if (hr == DXGI_ERROR_NOT_FOUND) return S_OK;
        if (FAILED(hr)) return hr;
        AdapterResult result;
        hr = adapter->GetDesc1(&result.desc);
        if (FAILED(hr)) return hr;
        if (!is_software(result.desc)) adapters.push_back(result);
    }
}

void query_encoder(MftEnum2 enumerate, AdapterResult& result) {
    ComPtr<IMFAttributes> attributes;
    HRESULT hr = MFCreateAttributes(attributes.GetAddressOf(), 1);
    if (SUCCEEDED(hr)) {
        const LUID& luid = result.desc.AdapterLuid;
        hr = attributes->SetBlob(kMftEnumAdapterLuid, reinterpret_cast<const UINT8*>(&luid),
                                 static_cast<UINT32>(sizeof(luid)));
    }
    if (FAILED(hr)) {
        result.status = "adapter_attributes_failed";
        result.hresult = hr;
        return;
    }

    const MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, MFVideoFormat_NV12};
    const MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, MFVideoFormat_H264};
    ActivationArray activations;
    hr = enumerate(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE,
                   &input, &output, attributes.Get(), &activations.items, &activations.count);
    result.hresult = hr;
    if (FAILED(hr)) {
        result.status = "mft_enum_failed";
        return;
    }
    result.candidates = activations.count;
    result.status = activations.count ? "hardware_candidates" : "no_hardware_candidates";
}

// JSON escaping directly from UTF-16 preserves the native DXGI name, including surrogate pairs.
void print_json_name(std::wstring_view name) {
    std::putchar('"');
    for (const wchar_t ch : name) {
        const auto value = static_cast<unsigned int>(ch);
        if (ch == L'"' || ch == L'\\') {
            std::putchar('\\');
            std::putchar(static_cast<int>(value));
        } else if (value < 0x20 || value >= 0x7f) {
            std::printf("\\u%04x", value);
        } else {
            std::putchar(static_cast<int>(value));
        }
    }
    std::putchar('"');
}

void print_hresult(std::optional<HRESULT> hr) {
    if (hr) std::printf("\"0x%08lx\"", static_cast<unsigned long>(*hr));
    else std::printf("null");
}

bool name_matches(const AdapterResult& adapter, std::wstring_view expected) {
    return std::wstring_view(adapter.desc.Description) == expected;
}

int probe(std::optional<std::wstring_view> expected) {
    std::vector<AdapterResult> adapters;
    const HRESULT dxgi_hr = enumerate_adapters(adapters);
    const MftEnum2 enumerate = find_mft_enum2();
    std::optional<HRESULT> mf_hr;
    if (enumerate && !adapters.empty()) {
        mf_hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        if (SUCCEEDED(*mf_hr)) {
            for (auto& adapter : adapters) query_encoder(enumerate, adapter);
            MFShutdown();
        }
    }

    const char* status = "no_hardware_candidates";
    size_t matches = 0;
    bool has_candidates = false;
    bool query_failed = false;
    for (auto& adapter : adapters) {
        if (!enumerate) adapter.status = "mft_enum2_unsupported";
        else if (mf_hr && FAILED(*mf_hr)) adapter.status = "mf_startup_failed";

        if (expected && !name_matches(adapter, *expected)) continue;
        ++matches;
        has_candidates |= adapter.candidates.value_or(0) > 0;
        query_failed |= adapter.hresult.has_value() && FAILED(*adapter.hresult);
    }

    if (FAILED(dxgi_hr)) status = "dxgi_enumeration_failed";
    else if (adapters.empty()) status = "no_hardware_adapters";
    else if (expected && matches == 0) status = "expected_adapter_not_found";
    else if (expected && matches > 1) status = "expected_adapter_ambiguous";
    else if (!enumerate) status = "mft_enum2_unsupported";
    else if (mf_hr && FAILED(*mf_hr)) status = "mf_startup_failed";
    else if (query_failed) status = "adapter_query_failed";
    else if (has_candidates) status = "hardware_candidates";

    std::printf("{\"status\":\"%s\",\"scope\":\"enumeration_capability_only\","
                "\"encoder_activated\":false,\"encoding_measured\":false,"
                "\"mft_enum2_available\":%s,\"dxgi_hresult\":",
                status, enumerate ? "true" : "false");
    print_hresult(dxgi_hr);
    std::printf(",\"mf_startup_hresult\":");
    print_hresult(mf_hr);
    std::printf(",\"expected_adapter_match_count\":");
    if (expected) std::printf("%zu", matches);
    else std::printf("null");
    std::printf(",\"adapters\":[");
    bool first = true;
    for (const auto& adapter : adapters) {
        if (!first) std::putchar(',');
        first = false;
        std::printf("{\"name\":");
        print_json_name(adapter.desc.Description);
        const LUID& luid = adapter.desc.AdapterLuid;
        std::printf(",\"luid\":\"%08lx:%08lx\",\"status\":\"%s\",\"hresult\":",
                    static_cast<unsigned long>(luid.HighPart),
                    static_cast<unsigned long>(luid.LowPart), adapter.status);
        print_hresult(adapter.hresult);
        std::printf(",\"hardware_candidate_count\":");
        if (adapter.candidates) std::printf("%lu", static_cast<unsigned long>(*adapter.candidates));
        else std::printf("null");
        std::printf(",\"expected_adapter_match\":%s}",
                    !expected ? "null" : name_matches(adapter, *expected) ? "true" : "false");
    }
    std::printf("]}\n");
    return std::string_view(status) == "hardware_candidates" ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    std::optional<std::wstring_view> expected;
    if (argc == 3 && std::wstring_view(argv[1]) == L"--expected-adapter" && argv[2][0]) {
        expected = argv[2];
    } else if (argc != 1) {
        std::puts("{\"status\":\"invalid_arguments\"}");
        return 2;
    }

    const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        std::printf("{\"status\":\"com_initialization_failed\",\"hresult\":");
        print_hresult(hr);
        std::puts("}");
        return 1;
    }
    const int result = probe(expected);
    CoUninitialize();
    return result;
}
