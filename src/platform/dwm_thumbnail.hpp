#pragma once

#include "core/error.hpp"
#include "core/types.hpp"

#include <windows.h>
#include <dwmapi.h>

#include <cstdint>

namespace peek::platform {

class DwmThumbnail {
public:
    DwmThumbnail() = default;
    ~DwmThumbnail() { Reset(); }

    DwmThumbnail(const DwmThumbnail&) = delete;
    DwmThumbnail& operator=(const DwmThumbnail&) = delete;

    DwmThumbnail(DwmThumbnail&& other) noexcept
        : handle_(other.handle_), source_hwnd_(other.source_hwnd_) {
        other.handle_ = nullptr;
        other.source_hwnd_ = nullptr;
    }

    DwmThumbnail& operator=(DwmThumbnail&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_ = other.handle_;
            source_hwnd_ = other.source_hwnd_;
            other.handle_ = nullptr;
            other.source_hwnd_ = nullptr;
        }
        return *this;
    }

    [[nodiscard]] core::Status Register(HWND dest_hwnd, HWND src_hwnd) noexcept;
    void Reset() noexcept;

    [[nodiscard]] core::PxSize QuerySourceSize() const noexcept;
    void Update(
        core::PxRect dest_px,
        core::PxRect src_px,
        std::uint8_t opacity,
        bool visible) const noexcept;
    void Hide() const noexcept;

    [[nodiscard]] bool IsValid() const noexcept { return handle_ != nullptr; }
    [[nodiscard]] HWND SourceHwnd() const noexcept { return source_hwnd_; }

private:
    HTHUMBNAIL handle_{nullptr};
    HWND source_hwnd_{nullptr};
};

} // namespace peek::platform
