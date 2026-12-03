#include "platform/dwm_thumbnail.hpp"

#include "platform/win32_raii.hpp"

#include <atomic>

namespace peek::platform {

namespace {

// Verified Windows 11 24H2/25H2 x64 5-parameter ABI for dwmapi.dll ordinal #113 (DwmpActivateLivePreview)
using DwmpActivateLivePreviewFn = HRESULT(WINAPI*)(
    BOOL fActivate,
    HWND hWndPeek,
    HWND hWndTopmost,
    UINT peekType,
    ULONG_PTR reserved5);

constexpr UINT kLivePreviewTaskbarThumbnail = 1U;
std::atomic<bool> g_any_live_peek_active{false};

DwmpActivateLivePreviewFn ResolveDwmpActivateLivePreview() noexcept {
    static DwmpActivateLivePreviewFn s_fn = []() noexcept -> DwmpActivateLivePreviewFn {
        HMODULE mod = GetModuleHandleW(L"dwmapi.dll");
        if (mod == nullptr) {
            mod = LoadLibraryW(L"dwmapi.dll");
        }
        if (mod == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<DwmpActivateLivePreviewFn>(
            GetProcAddress(mod, MAKEINTRESOURCEA(113)));
    }();
    return s_fn;
}

} // namespace

core::Status DwmThumbnail::Register(HWND dest_hwnd, HWND src_hwnd) noexcept {
    if (handle_ != nullptr && source_hwnd_ == src_hwnd) {
        return {};
    }
    Reset();
    if (dest_hwnd == nullptr || src_hwnd == nullptr || !IsWindow(src_hwnd)) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::InvalidArgument,
            "Invalid HWND for DwmRegisterThumbnail"));
    }

    HTHUMBNAIL thumb = nullptr;
    const HRESULT hr = DwmRegisterThumbnail(dest_hwnd, src_hwnd, &thumb);
    if (FAILED(hr) || thumb == nullptr) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::GraphicsD3D, "DwmRegisterThumbnail failed"));
    }
    handle_ = thumb;
    source_hwnd_ = src_hwnd;
    return {};
}

void DwmThumbnail::Reset() noexcept {
    if (handle_ != nullptr) {
        (void)DwmUnregisterThumbnail(handle_);
        handle_ = nullptr;
    }
    source_hwnd_ = nullptr;
}

core::PxSize DwmThumbnail::QuerySourceSize() const noexcept {
    if (handle_ == nullptr) {
        return {};
    }
    SIZE sz{};
    if (FAILED(DwmQueryThumbnailSourceSize(handle_, &sz)) || sz.cx <= 0 || sz.cy <= 0) {
        return {};
    }
    return {sz.cx, sz.cy};
}

void DwmThumbnail::Update(
    core::PxRect dest_px,
    core::PxRect src_px,
    std::uint8_t opacity,
    bool visible) const noexcept {
    if (handle_ == nullptr) {
        return;
    }
    DWM_THUMBNAIL_PROPERTIES props{};
    props.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | DWM_TNP_OPACITY |
                    DWM_TNP_VISIBLE | DWM_TNP_SOURCECLIENTAREAONLY;
    props.rcDestination = RECT{dest_px.x, dest_px.y, dest_px.x + dest_px.width, dest_px.y + dest_px.height};
    props.rcSource = RECT{src_px.x, src_px.y, src_px.x + src_px.width, src_px.y + src_px.height};
    props.opacity = opacity;
    props.fVisible = visible ? TRUE : FALSE;
    props.fSourceClientAreaOnly = FALSE;
    (void)DwmUpdateThumbnailProperties(handle_, &props);
}

void DwmThumbnail::Hide() const noexcept {
    if (handle_ == nullptr) {
        return;
    }
    DWM_THUMBNAIL_PROPERTIES props{};
    props.dwFlags = DWM_TNP_VISIBLE;
    props.fVisible = FALSE;
    (void)DwmUpdateThumbnailProperties(handle_, &props);
}

void DwmThumbnail::SetExcludedFromPeek(HWND hwnd, bool excluded) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }
    const BOOL val = excluded ? TRUE : FALSE;
    (void)DwmSetWindowAttribute(hwnd, DWMWA_EXCLUDED_FROM_PEEK, &val, sizeof(val));
}

void DwmLivePreviewSession::Activate(HWND target_hwnd, HWND keep_topmost_hwnd) noexcept {
    if (target_hwnd == nullptr || !IsWindow(target_hwnd)) {
        Deactivate();
        return;
    }
    if (active_ && current_target_ == target_hwnd) {
        return;
    }
    if (auto fn = ResolveDwmpActivateLivePreview(); fn != nullptr) {
        if (SUCCEEDED(fn(TRUE, target_hwnd, keep_topmost_hwnd, kLivePreviewTaskbarThumbnail, 0U))) {
            active_ = true;
            current_target_ = target_hwnd;
            g_any_live_peek_active.store(true, std::memory_order_relaxed);
        }
    }
}

void DwmLivePreviewSession::Deactivate() noexcept {
    if (!active_) {
        return;
    }
    active_ = false;
    current_target_ = nullptr;
    g_any_live_peek_active.store(false, std::memory_order_relaxed);
    if (auto fn = ResolveDwmpActivateLivePreview(); fn != nullptr) {
        (void)fn(FALSE, nullptr, nullptr, kLivePreviewTaskbarThumbnail, 0U);
    }
}

void DwmLivePreviewSession::ForceDeactivateGlobal() noexcept {
    if (!g_any_live_peek_active.exchange(false, std::memory_order_relaxed)) {
        return;
    }
    if (auto fn = ResolveDwmpActivateLivePreview(); fn != nullptr) {
        (void)fn(FALSE, nullptr, nullptr, kLivePreviewTaskbarThumbnail, 0U);
    }
}

} // namespace peek::platform
