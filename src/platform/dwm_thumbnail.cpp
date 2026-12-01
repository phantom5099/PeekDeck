#include "platform/dwm_thumbnail.hpp"

#include "platform/win32_raii.hpp"

namespace peek::platform {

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

} // namespace peek::platform
