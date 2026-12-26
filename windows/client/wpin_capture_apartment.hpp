#pragma once

#ifdef _WIN32
#include <objbase.h>

namespace wpin::client { struct MaskScanTrace; }

namespace wpin::client::capture_detail {

inline thread_local bool capture_worker_in_mta = false;
inline thread_local MaskScanTrace* mask_scan_trace = nullptr;

inline HRESULT initialize_capture_worker_mta() {
    struct Apartment {
        HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    };
    // Construct before the WIC and UIA thread-local caches so they release first.
    thread_local const Apartment apartment;
    capture_worker_in_mta = SUCCEEDED(apartment.result);
    return apartment.result;
}

}  // namespace wpin::client::capture_detail
#endif
