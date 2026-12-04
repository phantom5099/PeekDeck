#pragma once

#include <windows.h>

#include <vector>

namespace peek::platform {

// RAII guard suppressing false-positive Composite Page spec violations while PeekDeck itself
// is programmatically snapping, minimizing, or switching isolated desktops/workflows.
class ScopedProgrammaticWindowOp {
public:
    explicit ScopedProgrammaticWindowOp(ULONGLONG settle_grace_ms = 220ULL) noexcept;
    ~ScopedProgrammaticWindowOp();

    ScopedProgrammaticWindowOp(const ScopedProgrammaticWindowOp&) = delete;
    ScopedProgrammaticWindowOp& operator=(const ScopedProgrammaticWindowOp&) = delete;

    [[nodiscard]] static bool IsSuppressedNow() noexcept;
};

// Zero-polling WinEventHook watcher monitoring ONLY the HWNDs belonging to active Composite Pages.
// Notifies `notify_hwnd` via `notify_msg` (`wp = reinterpret_cast<WPARAM>(hwnd)`, `lp = is_destroy ? 1 : 0`)
// when a member window closes, minimizes, maximizes, or resizes outside spec.
class WinEventCompositeGuard {
public:
    WinEventCompositeGuard() noexcept = default;
    ~WinEventCompositeGuard() { Stop(); }

    WinEventCompositeGuard(const WinEventCompositeGuard&) = delete;
    WinEventCompositeGuard& operator=(const WinEventCompositeGuard&) = delete;

    void Start(HWND notify_hwnd, UINT notify_msg) noexcept;
    void Stop() noexcept;

    // Updates the small set of composite member HWNDs to watch. When empty, hook callback exits in ~2ns.
    static void SetWatchedHwnds(const std::vector<HWND>& hwnds);

private:
    static void CALLBACK WinEventProc(
        HWINEVENTHOOK hook,
        DWORD event,
        HWND hwnd,
        LONG id_object,
        LONG id_child,
        DWORD event_thread,
        DWORD event_time) noexcept;

    HWINEVENTHOOK hook_movesize_{nullptr};
    HWINEVENTHOOK hook_destroy_{nullptr};
    HWINEVENTHOOK hook_location_{nullptr};
};

} // namespace peek::platform
