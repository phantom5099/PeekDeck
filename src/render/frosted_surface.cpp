#include "render/frosted_surface.hpp"

#include "core/log.hpp"
#include "platform/desktop_host.hpp"

#include <d2d1effects.h>
#include <dispatcherqueue.h>
#include <dwmapi.h>
#include <roapi.h>

#pragma warning(push, 3)
#include <windows.graphics.effects.interop.h>
#include <windows.ui.composition.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Effects.h>
#include <winrt/Windows.UI.Composition.Desktop.h>
#include <winrt/Windows.UI.Composition.h>
#pragma warning(pop)

#include <algorithm>
#include <cmath>

namespace peek::render {

namespace {

constexpr DWORD kDwmwaNcRenderingPolicy = 2;
constexpr DWORD kDwmwaUseHostBackdropBrush = 17;
constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
constexpr DWORD kDwmwaWindowCornerPreference = 33;
constexpr DWORD kDwmwaBorderColor = 34;
constexpr DWORD kDwmwaSystemBackdropType = 38;

namespace Wuc = winrt::Windows::UI::Composition;
namespace Wucd = winrt::Windows::UI::Composition::Desktop;
namespace Wge = winrt::Windows::Graphics::Effects;
namespace Wf = winrt::Windows::Foundation;

struct GaussianBlurEffect : winrt::implements<
                                GaussianBlurEffect,
                                Wge::IGraphicsEffect,
                                Wge::IGraphicsEffectSource,
                                ABI::Windows::Graphics::Effects::IGraphicsEffectD2D1Interop> {
    winrt::hstring name{L"PeekBlur"};
    Wge::IGraphicsEffectSource source{nullptr};
    float blur_amount{26.0f};

    winrt::hstring Name() const { return name; }
    void Name(winrt::hstring const& value) { name = value; }

    STDMETHODIMP GetEffectId(GUID* id) noexcept override {
        if (!id) return E_POINTER;
        *id = CLSID_D2D1GaussianBlur;
        return S_OK;
    }

    STDMETHODIMP GetNamedPropertyMapping(
        LPCWSTR prop_name,
        UINT* index,
        ABI::Windows::Graphics::Effects::GRAPHICS_EFFECT_PROPERTY_MAPPING* mapping) noexcept override {
        if (!prop_name || !index || !mapping) return E_POINTER;
        if (wcscmp(prop_name, L"BlurAmount") == 0) {
            *index = D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION;
            *mapping = ABI::Windows::Graphics::Effects::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT;
            return S_OK;
        }
        return E_INVALIDARG;
    }

    STDMETHODIMP GetPropertyCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 3;
        return S_OK;
    }

    STDMETHODIMP GetProperty(UINT index, ABI::Windows::Foundation::IPropertyValue** value) noexcept override {
        if (!value) return E_POINTER;
        *value = nullptr;
        try {
            Wf::IInspectable boxed{nullptr};
            switch (index) {
                case D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION:
                    boxed = Wf::PropertyValue::CreateSingle(blur_amount);
                    break;
                case D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION:
                    boxed = Wf::PropertyValue::CreateUInt32(D2D1_GAUSSIANBLUR_OPTIMIZATION_BALANCED);
                    break;
                case D2D1_GAUSSIANBLUR_PROP_BORDER_MODE:
                    boxed = Wf::PropertyValue::CreateUInt32(D2D1_BORDER_MODE_HARD);
                    break;
                default:
                    return E_INVALIDARG;
            }
            boxed.as<ABI::Windows::Foundation::IPropertyValue>().copy_to(value);
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }

    STDMETHODIMP GetSourceCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 1;
        return S_OK;
    }

    STDMETHODIMP GetSource(UINT index, ABI::Windows::Graphics::Effects::IGraphicsEffectSource** out_source) noexcept override {
        if (!out_source) return E_POINTER;
        *out_source = nullptr;
        if (index != 0 || !source) return E_INVALIDARG;
        source.as<ABI::Windows::Graphics::Effects::IGraphicsEffectSource>().copy_to(out_source);
        return S_OK;
    }
};

struct SaturationEffect : winrt::implements<
                              SaturationEffect,
                              Wge::IGraphicsEffect,
                              Wge::IGraphicsEffectSource,
                              ABI::Windows::Graphics::Effects::IGraphicsEffectD2D1Interop> {
    winrt::hstring name{L"PeekSaturation"};
    Wge::IGraphicsEffectSource source{nullptr};
    float saturation{1.35f};

    winrt::hstring Name() const { return name; }
    void Name(winrt::hstring const& value) { name = value; }

    STDMETHODIMP GetEffectId(GUID* id) noexcept override {
        if (!id) return E_POINTER;
        *id = CLSID_D2D1Saturation;
        return S_OK;
    }

    STDMETHODIMP GetNamedPropertyMapping(
        LPCWSTR prop_name,
        UINT* index,
        ABI::Windows::Graphics::Effects::GRAPHICS_EFFECT_PROPERTY_MAPPING* mapping) noexcept override {
        if (!prop_name || !index || !mapping) return E_POINTER;
        if (wcscmp(prop_name, L"Saturation") == 0) {
            *index = D2D1_SATURATION_PROP_SATURATION;
            *mapping = ABI::Windows::Graphics::Effects::GRAPHICS_EFFECT_PROPERTY_MAPPING_DIRECT;
            return S_OK;
        }
        return E_INVALIDARG;
    }

    STDMETHODIMP GetPropertyCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 1;
        return S_OK;
    }

    STDMETHODIMP GetProperty(UINT index, ABI::Windows::Foundation::IPropertyValue** value) noexcept override {
        if (!value) return E_POINTER;
        *value = nullptr;
        if (index != D2D1_SATURATION_PROP_SATURATION) return E_INVALIDARG;
        try {
            Wf::IInspectable boxed = Wf::PropertyValue::CreateSingle(saturation);
            boxed.as<ABI::Windows::Foundation::IPropertyValue>().copy_to(value);
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }

    STDMETHODIMP GetSourceCount(UINT* count) noexcept override {
        if (!count) return E_POINTER;
        *count = 1;
        return S_OK;
    }

    STDMETHODIMP GetSource(UINT index, ABI::Windows::Graphics::Effects::IGraphicsEffectSource** out_source) noexcept override {
        if (!out_source) return E_POINTER;
        *out_source = nullptr;
        if (index != 0 || !source) return E_INVALIDARG;
        source.as<ABI::Windows::Graphics::Effects::IGraphicsEffectSource>().copy_to(out_source);
        return S_OK;
    }
};

// Keep one DispatcherQueueController alive per UI thread for Windows.UI.Composition.
struct ThreadDispatcherQueue {
    ABI::Windows::System::IDispatcherQueueController* controller{nullptr};
    bool ro_initialized{false};

    bool EnsureInitialized() noexcept {
        if (controller != nullptr) {
            return true;
        }
        const HRESULT ro_hr = RoInitialize(RO_INIT_SINGLETHREADED);
        ro_initialized = SUCCEEDED(ro_hr);

        DispatcherQueueOptions opts{};
        opts.dwSize = sizeof(opts);
        opts.threadType = DQTYPE_THREAD_CURRENT;
        opts.apartmentType = DQTAT_COM_NONE;

        const HRESULT hr = CreateDispatcherQueueController(
            opts,
            reinterpret_cast<PDISPATCHERQUEUECONTROLLER*>(&controller));
        return SUCCEEDED(hr) && controller != nullptr;
    }
};

thread_local ThreadDispatcherQueue g_thread_dq;

} // namespace

struct FrostedGlassWindow::Impl {
    GraphicsDevice* gfx{nullptr};
    HWND hwnd{nullptr};
    core::PxSize size_px{};
    float dpi_scale{1.0f};
    bool has_live_blur{false};

    platform::ComPtr<IDXGISwapChain1> swap_chain;
    platform::ComPtr<ID2D1DeviceContext> d2d_context;
    platform::ComPtr<ID2D1Bitmap1> target_bitmap;

    // Windows.UI.Composition tree (real-time GPU HostBackdropBrush + GaussianBlur + RoundedClip)
    Wuc::Compositor compositor{nullptr};
    Wucd::DesktopWindowTarget target{nullptr};
    Wuc::ContainerVisual root_container{nullptr};
    Wuc::SpriteVisual blur_visual{nullptr};
    Wuc::CompositionRoundedRectangleGeometry clip_geometry{nullptr};
    Wuc::SpriteVisual content_visual{nullptr};
    Wuc::CompositionSurfaceBrush content_brush{nullptr};

    // Fallback plain DirectComposition if WinRT Compositor is unavailable
    platform::ComPtr<IDCompositionTarget> fallback_target;
    platform::ComPtr<IDCompositionVisual> fallback_visual;

    core::Status BindSwapChainTarget() {
        d2d_context->SetTarget(nullptr);
        target_bitmap.Reset();

        platform::ComPtr<IDXGISurface> surface;
        HRESULT hr = swap_chain->GetBuffer(0, IID_PPV_ARGS(&surface));
        if (FAILED(hr)) {
            return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "SwapChain GetBuffer failed"));
        }

        const float dpi = dpi_scale * 96.0f;
        const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            dpi,
            dpi);

        hr = d2d_context->CreateBitmapFromDxgiSurface(surface.Get(), &props, &target_bitmap);
        if (FAILED(hr)) {
            return std::unexpected(
                platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateBitmapFromDxgiSurface failed"));
        }

        d2d_context->SetTarget(target_bitmap.Get());
        d2d_context->SetDpi(dpi, dpi);
        return {};
    }

    bool TryInitWinRtFrostedTree() noexcept {
        try {
            if (!g_thread_dq.EnsureInitialized()) {
                return false;
            }

            // Tell Win11 DWM to allow real-time HostBackdropBrush sampling on this Win32 window,
            // while disabling the rectangular grey DWM system backdrop and default square shadow.
            const DWORD nc_disabled = 1U; // DWMNCRP_DISABLED
            DwmSetWindowAttribute(hwnd, kDwmwaNcRenderingPolicy, &nc_disabled, sizeof(nc_disabled));

            const BOOL dark = TRUE;
            DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &dark, sizeof(dark));

            const UINT corner_none = 1U; // DWMWCP_DONOTROUND
            DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &corner_none, sizeof(corner_none));

            const UINT border_none = 0xFFFFFFFEU;
            DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &border_none, sizeof(border_none));

            const int backdrop_none = 1; // DWMSBT_DISABLE (never show grey Win11 inactive rectangle!)
            DwmSetWindowAttribute(hwnd, kDwmwaSystemBackdropType, &backdrop_none, sizeof(backdrop_none));

            const BOOL use_host_backdrop = TRUE;
            DwmSetWindowAttribute(hwnd, kDwmwaUseHostBackdropBrush, &use_host_backdrop, sizeof(use_host_backdrop));

            compositor = Wuc::Compositor();

            // Attach Compositor target to Win32 HWND
            auto desktop_interop = compositor.as<ABI::Windows::UI::Composition::Desktop::ICompositorDesktopInterop>();
            ABI::Windows::UI::Composition::Desktop::IDesktopWindowTarget* raw_target = nullptr;
            HRESULT hr = desktop_interop->CreateDesktopWindowTarget(hwnd, TRUE, &raw_target);
            if (FAILED(hr) || raw_target == nullptr) {
                return false;
            }
            winrt::attach_abi(target, raw_target);

            root_container = compositor.CreateContainerVisual();
            root_container.Size({static_cast<float>(size_px.width), static_cast<float>(size_px.height)});

            // Build GPU Effect Graph: HostBackdropBrush -> GaussianBlur(26) -> Saturation(1.35)
            auto blur_effect = winrt::make_self<GaussianBlurEffect>();
            blur_effect->source = Wuc::CompositionEffectSourceParameter(L"backdrop");
            blur_effect->blur_amount = 26.0f;

            auto sat_effect = winrt::make_self<SaturationEffect>();
            sat_effect->source = *blur_effect;
            sat_effect->saturation = 1.35f;

            auto effect_factory = compositor.CreateEffectFactory(*sat_effect);
            auto effect_brush = effect_factory.CreateBrush();
            auto host_backdrop = compositor.CreateHostBackdropBrush();
            effect_brush.SetSourceParameter(L"backdrop", host_backdrop);

            // Clipped rounded-rectangle frosted glass layer
            blur_visual = compositor.CreateSpriteVisual();
            blur_visual.Brush(effect_brush);

            clip_geometry = compositor.CreateRoundedRectangleGeometry();
            clip_geometry.CornerRadius({24.0f * dpi_scale, 24.0f * dpi_scale});
            blur_visual.Clip(compositor.CreateGeometricClip(clip_geometry));

            // Direct2D SwapChain content layer on top of the live frosted glass
            auto comp_interop = compositor.as<ABI::Windows::UI::Composition::ICompositorInterop>();
            ABI::Windows::UI::Composition::ICompositionSurface* raw_surface = nullptr;
            hr = comp_interop->CreateCompositionSurfaceForSwapChain(swap_chain.Get(), &raw_surface);
            if (FAILED(hr) || raw_surface == nullptr) {
                return false;
            }
            Wuc::ICompositionSurface comp_surface{nullptr};
            winrt::attach_abi(comp_surface, raw_surface);

            content_brush = compositor.CreateSurfaceBrush(comp_surface);
            content_brush.Stretch(Wuc::CompositionStretch::Fill);

            content_visual = compositor.CreateSpriteVisual();
            content_visual.Brush(content_brush);
            content_visual.Size({static_cast<float>(size_px.width), static_cast<float>(size_px.height)});

            auto children = root_container.Children();
            children.InsertAtBottom(blur_visual);
            children.InsertAtTop(content_visual);

            target.Root(root_container);
            has_live_blur = true;
            core::LogInfo("FrostedGlassWindow initialized with live GPU HostBackdropBrush + GaussianBlur + Saturation.");
            return true;
        } catch (...) {
            has_live_blur = false;
            core::LogWarn("WinRT HostBackdropBrush unavailable in this session; falling back to plain DirectComposition.");
            return false;
        }
    }
};

FrostedGlassWindow::FrostedGlassWindow() : impl_(std::make_unique<Impl>()) {}
FrostedGlassWindow::~FrostedGlassWindow() = default;

core::Status FrostedGlassWindow::Bind(GraphicsDevice& gfx, HWND hwnd, core::PxSize size_px) {
    impl_->gfx = &gfx;
    impl_->hwnd = hwnd;
    impl_->size_px = {std::max(1, size_px.width), std::max(1, size_px.height)};
    impl_->dpi_scale = platform::DesktopHost::GetWindowDpiScale(hwnd);

    auto dc_res = gfx.CreateD2DContext();
    if (!dc_res) {
        return std::unexpected(std::move(dc_res.error()));
    }
    impl_->d2d_context = std::move(*dc_res);

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = static_cast<UINT>(impl_->size_px.width);
    desc.Height = static_cast<UINT>(impl_->size_px.height);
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
        &impl_->swap_chain);
    if (FAILED(hr)) {
        return std::unexpected(
            platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateSwapChainForComposition failed"));
    }

    PEEK_TRY(impl_->BindSwapChainTarget());

    if (!impl_->TryInitWinRtFrostedTree()) {
        // Fallback plain DirectComposition so headless benchmarks still succeed cleanly.
        IDCompositionDevice* dcomp = gfx.DCompDevice();
        hr = dcomp->CreateTargetForHwnd(hwnd, TRUE, &impl_->fallback_target);
        if (FAILED(hr)) {
            return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateTargetForHwnd failed"));
        }
        hr = dcomp->CreateVisual(&impl_->fallback_visual);
        if (FAILED(hr)) {
            return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateVisual failed"));
        }
        impl_->fallback_visual->SetContent(impl_->swap_chain.Get());
        impl_->fallback_target->SetRoot(impl_->fallback_visual.Get());
        dcomp->Commit();
    }

    return {};
}

core::Status FrostedGlassWindow::Resize(core::PxSize size_px) {
    const core::PxSize clamped{std::max(1, size_px.width), std::max(1, size_px.height)};
    if (clamped == impl_->size_px || !impl_->swap_chain) {
        return {};
    }
    impl_->size_px = clamped;
    impl_->d2d_context->SetTarget(nullptr);
    impl_->target_bitmap.Reset();

    const HRESULT hr = impl_->swap_chain->ResizeBuffers(
        0,
        static_cast<UINT>(impl_->size_px.width),
        static_cast<UINT>(impl_->size_px.height),
        DXGI_FORMAT_UNKNOWN,
        0);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "ResizeBuffers failed"));
    }

    PEEK_TRY(impl_->BindSwapChainTarget());

    if (impl_->has_live_blur && impl_->root_container && impl_->content_visual) {
        const winrt::Windows::Foundation::Numerics::float2 fsize{
            static_cast<float>(impl_->size_px.width),
            static_cast<float>(impl_->size_px.height),
        };
        impl_->root_container.Size(fsize);
        impl_->content_visual.Size(fsize);
    }
    return {};
}

void FrostedGlassWindow::SetDpiScale(float dpi_scale) noexcept {
    impl_->dpi_scale = dpi_scale > 0.0f ? dpi_scale : 1.0f;
    if (impl_->d2d_context) {
        const float dpi = impl_->dpi_scale * 96.0f;
        impl_->d2d_context->SetDpi(dpi, dpi);
    }
}

void FrostedGlassWindow::SetGlassCardRect(core::DipRect card_rect_dip, float corner_radius_dip) noexcept {
    if (!impl_->has_live_blur || !impl_->blur_visual || !impl_->clip_geometry) {
        return;
    }
    try {
        const float s = impl_->dpi_scale;
        const float x = card_rect_dip.x * s;
        const float y = card_rect_dip.y * s;
        const float w = card_rect_dip.width * s;
        const float h = card_rect_dip.height * s;
        const float r = corner_radius_dip * s;

        impl_->blur_visual.Offset({x, y, 0.0f});
        impl_->blur_visual.Size({w, h});
        impl_->clip_geometry.Offset({0.0f, 0.0f});
        impl_->clip_geometry.Size({w, h});
        impl_->clip_geometry.CornerRadius({r, r});
    } catch (...) {
    }
}

void FrostedGlassWindow::SetVisualTransform(
    float scale,
    float pivot_x_px,
    float pivot_y_px,
    float opacity) noexcept {
    if (!impl_->has_live_blur || !impl_->root_container) {
        return;
    }
    try {
        impl_->root_container.CenterPoint({pivot_x_px, pivot_y_px, 0.0f});
        impl_->root_container.Scale({scale, scale, 1.0f});
        impl_->root_container.Opacity(std::clamp(opacity, 0.0f, 1.0f));
    } catch (...) {
    }
}

ID2D1DeviceContext* FrostedGlassWindow::BeginDraw() noexcept {
    if (!impl_->d2d_context) {
        return nullptr;
    }
    impl_->d2d_context->BeginDraw();
    impl_->d2d_context->SetTransform(D2D1::Matrix3x2F::Identity());
    return impl_->d2d_context.Get();
}

core::Status FrostedGlassWindow::EndDrawAndPresent(bool vsync) noexcept {
    if (!impl_->d2d_context || !impl_->swap_chain) {
        return {};
    }
    HRESULT hr = impl_->d2d_context->EndDraw();
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "D2D EndDraw failed"));
    }
    hr = impl_->swap_chain->Present(vsync ? 1U : 0U, 0U);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "DXGI Present failed"));
    }
    if (!impl_->has_live_blur && impl_->gfx != nullptr && impl_->gfx->DCompDevice() != nullptr) {
        impl_->gfx->DCompDevice()->Commit();
    }
    return {};
}

core::PxSize FrostedGlassWindow::SizePx() const noexcept { return impl_->size_px; }
float FrostedGlassWindow::DpiScale() const noexcept { return impl_->dpi_scale; }
ID2D1DeviceContext* FrostedGlassWindow::D2DContext() const noexcept { return impl_->d2d_context.Get(); }
bool FrostedGlassWindow::HasLiveBackdropBlur() const noexcept { return impl_->has_live_blur; }

} // namespace peek::render
