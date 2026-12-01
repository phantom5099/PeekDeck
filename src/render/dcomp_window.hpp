#pragma once

#include "core/error.hpp"
#include "core/types.hpp"
#include "render/graphics_device.hpp"

#include <windows.h>

namespace peek::render {

class DCompSurfaceWindow {
public:
    DCompSurfaceWindow() = default;
    ~DCompSurfaceWindow() = default;

    DCompSurfaceWindow(const DCompSurfaceWindow&) = delete;
    DCompSurfaceWindow& operator=(const DCompSurfaceWindow&) = delete;

    [[nodiscard]] core::Status Bind(GraphicsDevice& gfx, HWND hwnd, core::PxSize size_px);
    [[nodiscard]] core::Status Resize(core::PxSize size_px);

    void SetDpiScale(float dpi_scale) noexcept;
    void ApplyWin11Backdrop(bool acrylic, bool dark_mode, bool rounded_corners) noexcept;

    [[nodiscard]] ID2D1DeviceContext* BeginDraw() noexcept;
    [[nodiscard]] core::Status EndDrawAndPresent(bool vsync = false) noexcept;

    void SetVisualTransform(
        float scale,
        float pivot_x_px,
        float pivot_y_px,
        float offset_x_px,
        float offset_y_px) noexcept;

    void SetVisualOpacity(float opacity) noexcept;

    [[nodiscard]] core::Status CommitComposition() noexcept;

    [[nodiscard]] core::PxSize SizePx() const noexcept { return size_px_; }
    [[nodiscard]] float DpiScale() const noexcept { return dpi_scale_; }
    [[nodiscard]] ID2D1DeviceContext* D2DContext() const noexcept { return d2d_context_.Get(); }

private:
    [[nodiscard]] core::Status BindSwapChainTarget();

    GraphicsDevice* gfx_{nullptr};
    HWND hwnd_{nullptr};
    core::PxSize size_px_{};
    float dpi_scale_{1.0f};

    platform::ComPtr<IDXGISwapChain1> swap_chain_;
    platform::ComPtr<ID2D1DeviceContext> d2d_context_;
    platform::ComPtr<ID2D1Bitmap1> target_bitmap_;
    platform::ComPtr<IDCompositionTarget> dcomp_target_;
    platform::ComPtr<IDCompositionVisual> root_visual_;
    platform::ComPtr<IDCompositionScaleTransform> scale_transform_;
    platform::ComPtr<IDCompositionTranslateTransform> translate_transform_;
    platform::ComPtr<IDCompositionTransform> transform_group_;
    platform::ComPtr<IDCompositionEffectGroup> effect_group_;
};

} // namespace peek::render
