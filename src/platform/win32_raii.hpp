#pragma once

#include "core/error.hpp"

#include <windows.h>
#include <objbase.h>
#include <psapi.h>
#include <wrl/client.h>

#include <memory>
#include <source_location>
#include <string>
#include <string_view>

namespace peek::platform {

template <typename T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

struct HandleDeleter {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        }
    }
};

struct HiconDeleter {
    void operator()(HICON h) const noexcept {
        if (h != nullptr) {
            DestroyIcon(h);
        }
    }
};

struct HbitmapDeleter {
    void operator()(HBITMAP h) const noexcept {
        if (h != nullptr) {
            DeleteObject(h);
        }
    }
};

struct HmenuDeleter {
    void operator()(HMENU h) const noexcept {
        if (h != nullptr) {
            DestroyMenu(h);
        }
    }
};

template <typename T>
struct CoTaskMemDeleter {
    void operator()(T* p) const noexcept {
        if (p != nullptr) {
            CoTaskMemFree(p);
        }
    }
};

using UniqueHandle = std::unique_ptr<void, HandleDeleter>;
using UniqueHicon = std::unique_ptr<HICON__, HiconDeleter>;
using UniqueHbitmap = std::unique_ptr<HBITMAP__, HbitmapDeleter>;
using UniqueHmenu = std::unique_ptr<HMENU__, HmenuDeleter>;
template <typename T>
using UniqueCoTaskMem = std::unique_ptr<T, CoTaskMemDeleter<T>>;

class ScopedCoInit {
public:
    explicit ScopedCoInit(DWORD coinit_flags = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, coinit_flags);
        initialized_ = SUCCEEDED(hr);
        hr_ = hr;
    }
    ~ScopedCoInit() {
        if (initialized_) {
            CoUninitialize();
        }
    }
    ScopedCoInit(const ScopedCoInit&) = delete;
    ScopedCoInit& operator=(const ScopedCoInit&) = delete;

    [[nodiscard]] bool Ok() const noexcept { return initialized_ || hr_ == RPC_E_CHANGED_MODE; }
    [[nodiscard]] HRESULT Hr() const noexcept { return hr_; }

private:
    bool initialized_{false};
    HRESULT hr_{E_FAIL};
};

[[nodiscard]] inline core::Error HrToError(
    HRESULT hr,
    core::ErrorDomain domain,
    std::string_view message,
    std::source_location loc = std::source_location::current()) {
    core::ErrorCode code = core::ErrorCode::SystemCallFailed;
    if (hr == E_INVALIDARG) {
        code = core::ErrorCode::InvalidArgument;
    } else if (hr == E_ACCESSDENIED) {
        code = core::ErrorCode::AccessDenied;
    } else if (hr == static_cast<HRESULT>(0x887A0005L) || // DXGI_ERROR_DEVICE_REMOVED
               hr == static_cast<HRESULT>(0x887A0007L) || // DXGI_ERROR_DEVICE_RESET
               hr == static_cast<HRESULT>(0x8899000CL)) { // D2DERR_RECREATE_TARGET
        code = core::ErrorCode::DeviceLost;
    }
    return core::Error::Make(domain, code, std::string(message), static_cast<std::int32_t>(hr), loc);
}

[[nodiscard]] inline core::Error LastWin32Error(
    std::string_view message,
    std::source_location loc = std::source_location::current()) {
    const DWORD err = GetLastError();
    return core::Error::Make(
        core::ErrorDomain::PlatformWin32,
        core::ErrorCode::SystemCallFailed,
        std::string(message),
        static_cast<std::int32_t>(err),
        loc);
}

struct ProcessMemoryStats {
    double working_set_mb{0.0};
    double private_usage_mb{0.0};
};

[[nodiscard]] inline ProcessMemoryStats QueryProcessMemory() noexcept {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(
            GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
            sizeof(pmc))) {
        constexpr double kBytesPerMb = 1024.0 * 1024.0;
        return {
            static_cast<double>(pmc.WorkingSetSize) / kBytesPerMb,
            static_cast<double>(pmc.PrivateUsage) / kBytesPerMb,
        };
    }
    return {};
}

} // namespace peek::platform
