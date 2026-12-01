#include "render/dcomp_window.hpp"

#include "platform/desktop_host.hpp"

#include <dwmapi.h>

#include <algorithm>

namespace peek::render {

namespace {

constexpr DWORD kDwmwaNcRenderingPolicy = 2;
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwaBorderColor = 34;
constexpr DWORD kDwmwaSystemBackdropType = 38;

} // namespace

core::Status DCompSurfaceWindow::Bind(GraphicsDevice& gfx, HWND hwnd, core::PxSize size_px) {
    gfx_ = &gfx;
    hwnd_ = hwnd;
    size_px_ = {std::max(1, size_px.width), std::max(1, size_px.height)};
    dpi_scale_ = platform::DesktopHost::GetWindowDpiScale(hwnd);

    auto dc_res = gfx.CreateD2DContext();
    if (!dc_res) {
        return std::unexpected(std::move(dc_res.error()));
    }
    d2d_context_ = std::move(*dc_res);

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = static_cast<UINT>(size_px_.width);
    desc.Height = static_cast<UINT>(size_px_.height);
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    HRESULT hr = gfx.DxgiFactory()->CreateSwapChainForComposition(
        gfx.D3DDevice(),
        &desc,
        nullptr,
        &swap_chain_);
    if (FAILED(hr)) {
        return std::unexpected(
            platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateSwapChainForComposition failed"));
    }

    PEEK_TRY(BindSwapChainTarget());

    IDCompositionDevice* dcomp = gfx.DCompDevice();
    hr = dcomp->CreateTargetForHwnd(hwnd_, TRUE, &dcomp_target_);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateTargetForHwnd failed"));
    }

    hr = dcomp->CreateVisual(&root_visual_);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateVisual failed"));
    }

    hr = dcomp->CreateScaleTransform(&scale_transform_);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateScaleTransform failed"));
    }
    hr = dcomp->CreateTranslateTransform(&translate_transform_);
    if (FAILED(hr)) {
        return std::unexpected(
            platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateTranslateTransform failed"));
    }

    IDCompositionTransform* transforms[2] = {scale_transform_.Get(), translate_transform_.Get()};
    hr = dcomp->CreateTransformGroup(transforms, 2, &transform_group_);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateTransformGroup failed"));
    }

    hr = dcomp->CreateEffectGroup(&effect_group_);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateEffectGroup failed"));
    }
    effect_group_->SetOpacity(1.0f);

    root_visual_->SetTransform(transform_group_.Get());
    root_visual_->SetEffect(effect_group_.Get());
    root_visual_->SetContent(swap_chain_.Get());
    dcomp_target_->SetRoot(root_visual_.Get());

    return CommitComposition();
}

core::Status DCompSurfaceWindow::BindSwapChainTarget() {
    d2d_context_->SetTarget(nullptr);
    target_bitmap_.Reset();

    platform::ComPtr<IDXGISurface> surface;
    HRESULT hr = swap_chain_->GetBuffer(0, IID_PPV_ARGS(&surface));
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "SwapChain GetBuffer failed"));
    }

    const float dpi = dpi_scale_ * 96.0f;
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi,
        dpi);

    hr = d2d_context_->CreateBitmapFromDxgiSurface(surface.Get(), &props, &target_bitmap_);
    if (FAILED(hr)) {
        return std::unexpected(
            platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateBitmapFromDxgiSurface failed"));
    }

    d2d_context_->SetTarget(target_bitmap_.Get());
    d2d_context_->SetDpi(dpi, dpi);
    return {};
}

core::Status DCompSurfaceWindow::Resize(core::PxSize size_px) {
    const core::PxSize clamped{std::max(1, size_px.width), std::max(1, size_px.height)};
    if (clamped == size_px_ || !swap_chain_) {
        return {};
    }
    size_px_ = clamped;
    d2d_context_->SetTarget(nullptr);
    target_bitmap_.Reset();

    const HRESULT hr = swap_chain_->ResizeBuffers(
        0,
        static_cast<UINT>(size_px_.width),
        static_cast<UINT>(size_px_.height),
        DXGI_FORMAT_UNKNOWN,
        0);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "ResizeBuffers failed"));
    }

    return BindSwapChainTarget();
}

void DCompSurfaceWindow::SetDpiScale(float dpi_scale) noexcept {
    dpi_scale_ = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    if (d2d_context_) {
        const float dpi = dpi_scale_ * 96.0f;
        d2d_context_->SetDpi(dpi, dpi);
    }
}

void DCompSurfaceWindow::ApplyWin11Backdrop(bool acrylic, bool dark_mode, bool rounded_corners) noexcept {
    if (hwnd_ == nullptr) {
        return;
    }
    const DWORD nc_policy = (!acrylic && !rounded_corners) ? 1U : 0U; // DWMNCRP_DISABLED : DWMNCRP_USEWINDOWSTYLE
    DwmSetWindowAttribute(hwnd_, kDwmwaNcRenderingPolicy, &nc_policy, sizeof(nc_policy));

    const BOOL dark = dark_mode ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd_, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));

    const UINT corner = rounded_corners ? 2U : 1U; // DWMWCP_ROUND / DWMWCP_DONOTROUND
    DwmSetWindowAttribute(hwnd_, kDwmwaWindowCornerPreference, &corner, sizeof(corner));

    const UINT border_none = 0xFFFFFFFEU;
    DwmSetWindowAttribute(hwnd_, kDwmwaBorderColor, &border_none, sizeof(border_none));

    const int backdrop = acrylic ? 3 : 1; // DWMSBT_TRANSIENTWINDOW / DWMSBT_DISABLE
    DwmSetWindowAttribute(hwnd_, kDwmwaSystemBackdropType, &backdrop, sizeof(backdrop));
}

ID2D1DeviceContext* DCompSurfaceWindow::BeginDraw() noexcept {
    if (!d2d_context_) {
        return nullptr;
    }
    d2d_context_->BeginDraw();
    d2d_context_->SetTransform(D2D1::Matrix3x2F::Identity());
    return d2d_context_.Get();
}

core::Status DCompSurfaceWindow::EndDrawAndPresent(bool vsync) noexcept {
    if (!d2d_context_ || !swap_chain_) {
        return {};
    }
    HRESULT hr = d2d_context_->EndDraw();
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "D2D EndDraw failed"));
    }
    hr = swap_chain_->Present(vsync ? 1U : 0U, 0U);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "DXGI Present failed"));
    }
    return {};
}

void DCompSurfaceWindow::SetVisualTransform(
    float scale,
    float pivot_x_px,
    float pivot_y_px,
    float offset_x_px,
    float offset_y_px) noexcept {
    if (!scale_transform_ || !translate_transform_) {
        return;
    }
    scale_transform_->SetCenterX(pivot_x_px);
    scale_transform_->SetCenterY(pivot_y_px);
    scale_transform_->SetScaleX(scale);
    scale_transform_->SetScaleY(scale);
    translate_transform_->SetOffsetX(offset_x_px);
    translate_transform_->SetOffsetY(offset_y_px);
}

void DCompSurfaceWindow::SetVisualOpacity(float opacity) noexcept {
    if (effect_group_) {
        effect_group_->SetOpacity(std::clamp(opacity, 0.0f, 1.0f));
    }
}

core::Status DCompSurfaceWindow::CommitComposition() noexcept {
    if (gfx_ == nullptr || gfx_->DCompDevice() == nullptr) {
        return {};
    }
    const HRESULT hr = gfx_->DCompDevice()->Commit();
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "DComp Commit failed"));
    }
    return {};
}

} // namespace peek::render
