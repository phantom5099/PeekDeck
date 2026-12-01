#pragma once

#include "core/error.hpp"
#include "core/types.hpp"
#include "render/graphics_device.hpp"

#include <windows.h>

#include <memory>

namespace peek::render {

// Hardware-accelerated true frosted glass (real-time GPU HostBackdropBrush + GaussianBlur + Saturation)
// clipped to an exact rounded rectangle with ZERO DWM grey fallback box.
class FrostedGlassWindow {
public:
    FrostedGlassWindow();
    ~FrostedGlassWindow();

    FrostedGlassWindow(const FrostedGlassWindow&) = delete;
    FrostedGlassWindow& operator=(const FrostedGlassWindow&) = delete;

    [[nodiscard]] core::Status Bind(GraphicsDevice& gfx, HWND hwnd, core::PxSize size_px);
    [[nodiscard]] core::Status Resize(core::PxSize size_px);

    void SetDpiScale(float dpi_scale) noexcept;
    void SetGlassCardRect(core::DipRect card_rect_dip, float corner_radius_dip) noexcept;

    void SetVisualTransform(
        float scale,
        float pivot_x_px,
        float pivot_y_px,
        float opacity) noexcept;

    [[nodiscard]] ID2D1DeviceContext* BeginDraw() noexcept;
    [[nodiscard]] core::Status EndDrawAndPresent(bool vsync = false) noexcept;

    [[nodiscard]] core::PxSize SizePx() const noexcept;
    [[nodiscard]] float DpiScale() const noexcept;
    [[nodiscard]] ID2D1DeviceContext* D2DContext() const noexcept;
    [[nodiscard]] bool HasLiveBackdropBlur() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace peek::render
