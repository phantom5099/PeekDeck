#pragma once

#include "core/ribbon_layout.hpp"
#include "platform/win32_raii.hpp"

#include <windows.h>

#include <string>
#include <vector>

namespace peek::platform {

enum class WindowSnapSide : std::uint8_t {
    LeftHalf = 0,
    RightHalf = 1,
};

struct TrackedWindow {
    HWND hwnd{nullptr};
    std::string title_utf8;
    std::string process_name_utf8;
    std::string exe_path_utf8;
    bool is_minimized{false};
    bool is_topmost{false};
    bool is_maximized{false};
    bool is_active{false};
    float aspect_ratio{1.6f};

    [[nodiscard]] core::WindowCardEntry ToCardEntry() const {
        return {
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hwnd)),
            title_utf8,
            process_name_utf8,
            is_minimized,
            is_topmost,
            is_maximized,
            is_active,
            aspect_ratio,
        };
    }
};

class WindowTracker {
public:
    [[nodiscard]] static std::vector<TrackedWindow> EnumerateUserWindows(
        DWORD exclude_pid = GetCurrentProcessId());

    [[nodiscard]] static UniqueHbitmap ExtractWindowIconBitmap(
        HWND hwnd,
        const std::string& exe_path_utf8,
        int icon_size_px = 48) noexcept;

    static void ActivateWindow(HWND hwnd) noexcept;
    static void ApplyWorkflowSwitch(
        const std::vector<HWND>& active_workflow_hwnds,
        const std::vector<HWND>& other_workflow_hwnds,
        HWND focus_hwnd) noexcept;
    static void SnapWindowAesthetic(HWND hwnd, WindowSnapSide side, float gap_dip = 12.0f) noexcept;
    static void ToggleMaximizeWindow(HWND hwnd) noexcept;
    static void ToggleShowDesktop(DWORD exclude_pid = GetCurrentProcessId()) noexcept;
    [[nodiscard]] static bool TogglePinWindowTopmost(HWND hwnd) noexcept;
    static void CloseWindowGracefully(HWND hwnd) noexcept;

    [[nodiscard]] static bool IsForegroundFullscreenApp(DWORD ignore_pid = GetCurrentProcessId()) noexcept;
    [[nodiscard]] static bool HasMaximizedOrBottomOverlappingWindow(
        int bottom_zone_px,
        DWORD ignore_pid = GetCurrentProcessId()) noexcept;
    [[nodiscard]] static bool IsImeCandidateOverlappingBottom(
        int bottom_zone_px,
        DWORD ignore_pid = GetCurrentProcessId()) noexcept;
};

} // namespace peek::platform
