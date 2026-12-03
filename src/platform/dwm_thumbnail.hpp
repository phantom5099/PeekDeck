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

    // Marks a PeekDeck shell window with DWMWA_EXCLUDED_FROM_PEEK so DWM Aero Peek never glassifies/fades it.
    static void SetExcludedFromPeek(HWND hwnd, bool excluded = true) noexcept;

private:
    HTHUMBNAIL handle_{nullptr};
    HWND source_hwnd_{nullptr};
};

// RAII wrapper for Windows 11 DWM Live Preview ("Aero Peek", dwmapi.dll ordinal #113).
// Guaranteed to restore normal desktop window composition on Deactivate() / destruction / process exit.
class DwmLivePreviewSession {
public:
    DwmLivePreviewSession() = default;
    ~DwmLivePreviewSession() { Deactivate(); }

    DwmLivePreviewSession(const DwmLivePreviewSession&) = delete;
    DwmLivePreviewSession& operator=(const DwmLivePreviewSession&) = delete;

    void Activate(HWND target_hwnd, HWND keep_topmost_hwnd) noexcept;
    void Deactivate() noexcept;

    [[nodiscard]] bool IsActive() const noexcept { return active_; }
    [[nodiscard]] HWND CurrentTarget() const noexcept { return current_target_; }

    static void ForceDeactivateGlobal() noexcept;

private:
    bool active_{false};
    HWND current_target_{nullptr};
};

} // namespace peek::platform
