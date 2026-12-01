#pragma once

#include "core/error.hpp"
#include "core/types.hpp"
#include "platform/win32_raii.hpp"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>

#include <string_view>

namespace peek::render {

class GraphicsDevice {
public:
    GraphicsDevice() = default;
    ~GraphicsDevice() = default;

    GraphicsDevice(const GraphicsDevice&) = delete;
    GraphicsDevice& operator=(const GraphicsDevice&) = delete;

    [[nodiscard]] core::Status Initialize();
    [[nodiscard]] core::Status Recreate();

    [[nodiscard]] core::Result<platform::ComPtr<ID2D1DeviceContext>> CreateD2DContext() const;

    [[nodiscard]] core::Result<platform::ComPtr<ID2D1Bitmap1>> CreateBitmapFromHBitmap(
        ID2D1DeviceContext* dc,
        HBITMAP hbitmap) const;

    // Loads current desktop wallpaper via WIC and pre-blurs it on GPU for zero-cost frosted desktop cards.
    [[nodiscard]] core::Result<platform::ComPtr<ID2D1Bitmap1>> CreateBlurredWallpaperBitmap(
        ID2D1DeviceContext* dc,
        core::PxSize target_px,
        float blur_sigma_dip = 22.0f) const;

    [[nodiscard]] core::Result<platform::ComPtr<IDWriteTextFormat>> CreateTextFormat(
        std::wstring_view family,
        float font_size_dip,
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL) const;

    [[nodiscard]] static bool IsDeviceLost(HRESULT hr) noexcept;

    [[nodiscard]] ID3D11Device* D3DDevice() const noexcept { return d3d_device_.Get(); }
    [[nodiscard]] IDXGIDevice* DxgiDevice() const noexcept { return dxgi_device_.Get(); }
    [[nodiscard]] IDXGIFactory2* DxgiFactory() const noexcept { return dxgi_factory_.Get(); }
    [[nodiscard]] ID2D1Factory1* D2DFactory() const noexcept { return d2d_factory_.Get(); }
    [[nodiscard]] ID2D1Device* D2DDevice() const noexcept { return d2d_device_.Get(); }
    [[nodiscard]] IDWriteFactory* DWriteFactory() const noexcept { return dwrite_factory_.Get(); }
    [[nodiscard]] IDCompositionDevice* DCompDevice() const noexcept { return dcomp_device_.Get(); }

private:
    platform::ComPtr<ID3D11Device> d3d_device_;
    platform::ComPtr<ID3D11DeviceContext> d3d_context_;
    platform::ComPtr<IDXGIDevice> dxgi_device_;
    platform::ComPtr<IDXGIFactory2> dxgi_factory_;
    platform::ComPtr<ID2D1Factory1> d2d_factory_;
    platform::ComPtr<ID2D1Device> d2d_device_;
    platform::ComPtr<IDWriteFactory> dwrite_factory_;
    platform::ComPtr<IDCompositionDevice> dcomp_device_;
};

} // namespace peek::render
