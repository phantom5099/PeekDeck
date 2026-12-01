#include "render/graphics_device.hpp"

#include "core/log.hpp"

#include <d2d1effects.h>
#include <wincodec.h>

#include <algorithm>
#include <vector>

namespace peek::render {

core::Status GraphicsDevice::Initialize() {
    UINT creation_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    D3D_FEATURE_LEVEL achieved{};
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        creation_flags,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &d3d_device_,
        &achieved,
        &d3d_context_);

    if (FAILED(hr)) {
        // Headless / software WARP fallback so automated tests work even without hardware GPU.
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            creation_flags,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &d3d_device_,
            &achieved,
            &d3d_context_);
        if (FAILED(hr)) {
            return std::unexpected(
                platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "D3D11CreateDevice failed"));
        }
        core::LogWarn("D3D11 initialized using WARP software fallback.");
    }

    hr = d3d_device_.As(&dxgi_device_);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Query IDXGIDevice failed"));
    }

    platform::ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device_->GetAdapter(&adapter);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "GetAdapter failed"));
    }

    hr = adapter->GetParent(IID_PPV_ARGS(&dxgi_factory_));
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Get IDXGIFactory2 failed"));
    }

    D2D1_FACTORY_OPTIONS d2d_opts{};
    hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        __uuidof(ID2D1Factory1),
        &d2d_opts,
        reinterpret_cast<void**>(d2d_factory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "D2D1CreateFactory failed"));
    }

    hr = d2d_factory_->CreateDevice(dxgi_device_.Get(), &d2d_device_);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateD2DDevice failed"));
    }

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwrite_factory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "DWriteCreateFactory failed"));
    }

    hr = DCompositionCreateDevice(dxgi_device_.Get(), IID_PPV_ARGS(&dcomp_device_));
    if (FAILED(hr)) {
        return std::unexpected(
            platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "DCompositionCreateDevice failed"));
    }

    return {};
}

core::Status GraphicsDevice::Recreate() {
    dcomp_device_.Reset();
    dwrite_factory_.Reset();
    d2d_device_.Reset();
    d2d_factory_.Reset();
    dxgi_factory_.Reset();
    dxgi_device_.Reset();
    d3d_context_.Reset();
    d3d_device_.Reset();
    return Initialize();
}

core::Result<platform::ComPtr<ID2D1DeviceContext>> GraphicsDevice::CreateD2DContext() const {
    platform::ComPtr<ID2D1DeviceContext> dc;
    const HRESULT hr = d2d_device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &dc);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateDeviceContext failed"));
    }
    dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    return dc;
}

core::Result<platform::ComPtr<ID2D1Bitmap1>> GraphicsDevice::CreateBitmapFromHBitmap(
    ID2D1DeviceContext* dc,
    HBITMAP hbitmap) const {
    if (dc == nullptr || hbitmap == nullptr) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::GraphicsD3D,
            core::ErrorCode::InvalidArgument,
            "Null dc or hbitmap"));
    }

    BITMAP bm{};
    if (GetObjectW(hbitmap, sizeof(bm), &bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight <= 0) {
        return std::unexpected(platform::LastWin32Error("GetObjectW(HBITMAP) failed"));
    }

    const int width = bm.bmWidth;
    const int height = bm.bmHeight;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen_dc = GetDC(nullptr);
    const int rows = GetDIBits(screen_dc, hbitmap, 0, static_cast<UINT>(height), pixels.data(), &bmi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, screen_dc);
    if (rows == 0) {
        return std::unexpected(platform::LastWin32Error("GetDIBits failed"));
    }

    // Check if alpha channel is completely zero (legacy icon without alpha); if so, make non-black opaque.
    bool any_alpha = false;
    for (std::size_t i = 3; i < pixels.size(); i += 4) {
        if (pixels[i] != 0) {
            any_alpha = true;
            break;
        }
    }
    if (!any_alpha) {
        for (std::size_t i = 0; i < pixels.size(); i += 4) {
            if (pixels[i] != 0 || pixels[i + 1] != 0 || pixels[i + 2] != 0) {
                pixels[i + 3] = 255;
            }
        }
    } else {
        // Premultiply BGRA for Direct2D D2D1_ALPHA_MODE_PREMULTIPLIED.
        for (std::size_t i = 0; i < pixels.size(); i += 4) {
            const std::uint32_t a = pixels[i + 3];
            pixels[i + 0] = static_cast<std::uint8_t>((pixels[i + 0] * a + 127U) / 255U);
            pixels[i + 1] = static_cast<std::uint8_t>((pixels[i + 1] * a + 127U) / 255U);
            pixels[i + 2] = static_cast<std::uint8_t>((pixels[i + 2] * a + 127U) / 255U);
        }
    }

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    platform::ComPtr<ID2D1Bitmap1> bitmap;
    const HRESULT hr = dc->CreateBitmap(
        D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)),
        pixels.data(),
        static_cast<UINT32>(width * 4),
        &props,
        &bitmap);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateBitmap failed"));
    }

    return bitmap;
}

core::Result<platform::ComPtr<ID2D1Bitmap1>> GraphicsDevice::CreateBlurredWallpaperBitmap(
    ID2D1DeviceContext* dc,
    core::PxSize target_px,
    float blur_sigma_dip) const {
    if (dc == nullptr || target_px.IsEmpty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::GraphicsD3D,
            core::ErrorCode::InvalidArgument,
            "Invalid target for blurred wallpaper"));
    }

    wchar_t wall_path[MAX_PATH * 2]{};
    if (!SystemParametersInfoW(SPI_GETDESKWALLPAPER, static_cast<UINT>(std::size(wall_path)), wall_path, 0) ||
        wall_path[0] == L'\0') {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::NotFound,
            "Wallpaper path unavailable"));
    }

    platform::ComPtr<IWICImagingFactory> wic;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Create WIC factory failed"));
    }

    platform::ComPtr<IWICBitmapDecoder> decoder;
    hr = wic->CreateDecoderFromFilename(wall_path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Decode wallpaper failed"));
    }

    platform::ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Wallpaper GetFrame failed"));
    }

    platform::ComPtr<IWICFormatConverter> converter;
    hr = wic->CreateFormatConverter(&converter);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateFormatConverter failed"));
    }

    hr = converter->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "WIC converter init failed"));
    }

    platform::ComPtr<ID2D1Bitmap1> src_bmp;
    hr = dc->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &src_bmp);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateBitmapFromWicBitmap failed"));
    }

    // Create offscreen GPU target at exact desktop size and render Fill-cropped + GaussianBlur + Saturation once.
    platform::ComPtr<ID2D1DeviceContext> off_dc;
    hr = d2d_device_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &off_dc);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Create offscreen D2D context failed"));
    }

    // Downsample to 1/4 resolution before GaussianBlur: visually identical frost with ~16x less GPU/RAM cost!
    const int blur_w = std::max(64, target_px.width / 4);
    const int blur_h = std::max(64, target_px.height / 4);
    const float scaled_sigma = std::max(2.0f, blur_sigma_dip * 0.25f);

    const D2D1_BITMAP_PROPERTIES1 rt_props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f,
        96.0f);

    platform::ComPtr<ID2D1Bitmap1> cropped_bmp;
    hr = off_dc->CreateBitmap(
        D2D1::SizeU(static_cast<UINT32>(blur_w), static_cast<UINT32>(blur_h)),
        nullptr,
        0,
        &rt_props,
        &cropped_bmp);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Create cropped wallpaper target failed"));
    }

    // Step 1: Aspect-fill draw wallpaper into downsampled dimensions (matching Windows Fill mode)
    const D2D1_SIZE_F src_sz = src_bmp->GetSize();
    const float dst_w = static_cast<float>(blur_w);
    const float dst_h = static_cast<float>(blur_h);
    const float scale = std::max(dst_w / std::max(1.0f, src_sz.width), dst_h / std::max(1.0f, src_sz.height));
    const float draw_w = src_sz.width * scale;
    const float draw_h = src_sz.height * scale;
    const float ox = (dst_w - draw_w) * 0.5f;
    const float oy = (dst_h - draw_h) * 0.5f;

    off_dc->SetTarget(cropped_bmp.Get());
    off_dc->BeginDraw();
    off_dc->Clear(D2D1::ColorF(0.05f, 0.07f, 0.12f, 1.0f));
    off_dc->DrawBitmap(
        src_bmp.Get(),
        D2D1::RectF(ox, oy, ox + draw_w, oy + draw_h),
        1.0f,
        D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    hr = off_dc->EndDraw();
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Wallpaper crop EndDraw failed"));
    }

    // Step 2: Run GPU GaussianBlur + Saturation into final cached frosted-wallpaper texture
    platform::ComPtr<ID2D1Bitmap1> blurred_bmp;
    hr = off_dc->CreateBitmap(
        D2D1::SizeU(static_cast<UINT32>(blur_w), static_cast<UINT32>(blur_h)),
        nullptr,
        0,
        &rt_props,
        &blurred_bmp);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Create blurred wallpaper target failed"));
    }

    platform::ComPtr<ID2D1Effect> blur_fx;
    hr = off_dc->CreateEffect(CLSID_D2D1GaussianBlur, &blur_fx);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Create GaussianBlur effect failed"));
    }
    blur_fx->SetInput(0, cropped_bmp.Get());
    blur_fx->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, scaled_sigma);
    blur_fx->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);

    platform::ComPtr<ID2D1Effect> sat_fx;
    hr = off_dc->CreateEffect(CLSID_D2D1Saturation, &sat_fx);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Create Saturation effect failed"));
    }
    sat_fx->SetInputEffect(0, blur_fx.Get());
    sat_fx->SetValue(D2D1_SATURATION_PROP_SATURATION, 1.32f);

    off_dc->SetTarget(blurred_bmp.Get());
    off_dc->BeginDraw();
    off_dc->DrawImage(sat_fx.Get());
    hr = off_dc->EndDraw();
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "Wallpaper blur EndDraw failed"));
    }

    return blurred_bmp;
}

core::Result<platform::ComPtr<IDWriteTextFormat>> GraphicsDevice::CreateTextFormat(
    std::wstring_view family,
    float font_size_dip,
    DWRITE_FONT_WEIGHT weight) const {
    platform::ComPtr<IDWriteTextFormat> fmt;
    const std::wstring fam(family);
    const HRESULT hr = dwrite_factory_->CreateTextFormat(
        fam.c_str(),
        nullptr,
        weight,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        font_size_dip,
        L"zh-CN",
        &fmt);
    if (FAILED(hr)) {
        return std::unexpected(platform::HrToError(hr, core::ErrorDomain::GraphicsD3D, "CreateTextFormat failed"));
    }
    return fmt;
}

bool GraphicsDevice::IsDeviceLost(HRESULT hr) noexcept {
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == D2DERR_RECREATE_TARGET;
}

} // namespace peek::render
