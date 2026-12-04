#pragma once

#include "core/composite_group.hpp"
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

    [[nodiscard]] static core::PxRect GetWindowVisualBoundsPx(HWND hwnd) noexcept;

    static void ActivateWindow(HWND hwnd) noexcept;
    static void ApplyWorkflowSwitch(
        const std::vector<HWND>& active_workflow_hwnds,
        const std::vector<HWND>& other_workflow_hwnds,
        HWND focus_hwnd) noexcept;

    // Isolates windows across Isolated Desktops:
    // - Suppresses 250ms DWM shrink animation when `instant_no_animation` is true
    // - Removes outgoing space windows from native taskbar via official COM ITaskbarList::DeleteTab
    // - Restores incoming space taskbar tabs via ITaskbarList::AddTab
    // - Persists isolated HWNDs to `isolated_tabs.bak` for 4-layer crash fail-safe recovery
    static void ApplySpaceIsolationSwitch(
        const std::vector<HWND>& active_workflow_hwnds,
        const std::vector<HWND>& inactive_hwnds,
        const std::vector<HWND>& active_space_all_hwnds,
        const std::vector<HWND>& other_spaces_hwnds,
        HWND focus_hwnd,
        bool instant_no_animation) noexcept;

    // Atomically snaps all 2/3/4 member windows of a CompositeGroup into their exact spec layout
    // in a single DeferWindowPos transaction, compensating for Win11 DWM invisible frame borders.
    static void ApplyCompositeGroupAtomic(
        core::CompositeGroup& group,
        float gap_dip = 10.0f,
        bool activate_focused_pane = true) noexcept;

    // Reads back settled visual bounds of each pane so character-grid-snapping terminals never false-dissolve.
    static void CalibrateCompositeGroupBounds(core::CompositeGroup& group) noexcept;

    // Safe to call from SEH CrashFilter / std::atexit / WM_ENDSESSION / startup self-heal
    static void RestoreIsolatedWindowsFailSafe() noexcept;
    static void RecoverStaleIsolatedWindowsOnStartup() noexcept;
    static void UnisolateWindows(const std::vector<HWND>& hwnds) noexcept;

    static void SnapWindowAesthetic(HWND hwnd, WindowSnapSide side, float gap_dip = 12.0f) noexcept;
    static void ToggleMaximizeWindow(HWND hwnd) noexcept;
    static void ToggleShowDesktop(DWORD exclude_pid = GetCurrentProcessId()) noexcept;
    static bool ToggleShowDesktopForSpace(
        std::uint32_t space_id,
        std::size_t workflow_index,
        const std::vector<HWND>& allowed_workflow_hwnds,
        DWORD exclude_pid = GetCurrentProcessId()) noexcept;
    static void ResetShowDesktopState() noexcept;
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
