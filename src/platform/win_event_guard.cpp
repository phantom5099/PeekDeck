#include "platform/win_event_guard.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>

namespace peek::platform {

namespace {

std::atomic<int> g_programmatic_depth{0};
std::atomic<ULONGLONG> g_suppress_until_ms{0};

std::atomic<HWND> g_notify_hwnd{nullptr};
std::atomic<UINT> g_notify_msg{0};
std::atomic<bool> g_has_watched{false};

std::mutex g_watch_mutex;
std::array<HWND, 32> g_watched_hwnds{};
std::size_t g_watched_count{0};

bool IsWatchedHwnd(HWND hwnd) noexcept {
    if (hwnd == nullptr || !g_has_watched.load(std::memory_order_relaxed)) {
        return false;
    }
    std::scoped_lock lk(g_watch_mutex);
    for (std::size_t i = 0; i < g_watched_count; ++i) {
        if (g_watched_hwnds[i] == hwnd) {
            return true;
        }
    }
    return false;
}

} // namespace

ScopedProgrammaticWindowOp::ScopedProgrammaticWindowOp(ULONGLONG settle_grace_ms) noexcept {
    g_programmatic_depth.fetch_add(1, std::memory_order_acq_rel);
    const ULONGLONG deadline = GetTickCount64() + settle_grace_ms;
    ULONGLONG prev = g_suppress_until_ms.load(std::memory_order_relaxed);
    while (deadline > prev &&
           !g_suppress_until_ms.compare_exchange_weak(prev, deadline, std::memory_order_release, std::memory_order_relaxed)) {
    }
}

ScopedProgrammaticWindowOp::~ScopedProgrammaticWindowOp() {
    const ULONGLONG deadline = GetTickCount64() + 220ULL;
    ULONGLONG prev = g_suppress_until_ms.load(std::memory_order_relaxed);
    while (deadline > prev &&
           !g_suppress_until_ms.compare_exchange_weak(prev, deadline, std::memory_order_release, std::memory_order_relaxed)) {
    }
    g_programmatic_depth.fetch_sub(1, std::memory_order_acq_rel);
}

bool ScopedProgrammaticWindowOp::IsSuppressedNow() noexcept {
    if (g_programmatic_depth.load(std::memory_order_acquire) > 0) {
        return true;
    }
    return GetTickCount64() < g_suppress_until_ms.load(std::memory_order_acquire);
}

void WinEventCompositeGuard::SetWatchedHwnds(const std::vector<HWND>& hwnds) {
    std::scoped_lock lk(g_watch_mutex);
    g_watched_count = std::min(hwnds.size(), g_watched_hwnds.size());
    for (std::size_t i = 0; i < g_watched_count; ++i) {
        g_watched_hwnds[i] = hwnds[i];
    }
    g_has_watched.store(g_watched_count > 0U, std::memory_order_release);
}

void WinEventCompositeGuard::Start(HWND notify_hwnd, UINT notify_msg) noexcept {
    Stop();
    g_notify_hwnd.store(notify_hwnd, std::memory_order_release);
    g_notify_msg.store(notify_msg, std::memory_order_release);

    constexpr DWORD kFlags = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    hook_movesize_ = SetWinEventHook(
        EVENT_SYSTEM_MOVESIZEEND,
        EVENT_SYSTEM_MINIMIZEEND,
        nullptr,
        &WinEventCompositeGuard::WinEventProc,
        0,
        0,
        kFlags);
    hook_destroy_ = SetWinEventHook(
        EVENT_OBJECT_DESTROY,
        EVENT_OBJECT_DESTROY,
        nullptr,
        &WinEventCompositeGuard::WinEventProc,
        0,
        0,
        kFlags);
    hook_location_ = SetWinEventHook(
        EVENT_OBJECT_LOCATIONCHANGE,
        EVENT_OBJECT_LOCATIONCHANGE,
        nullptr,
        &WinEventCompositeGuard::WinEventProc,
        0,
        0,
        kFlags);
}

void WinEventCompositeGuard::Stop() noexcept {
    g_notify_hwnd.store(nullptr, std::memory_order_release);
    if (hook_movesize_ != nullptr) {
        UnhookWinEvent(hook_movesize_);
        hook_movesize_ = nullptr;
    }
    if (hook_destroy_ != nullptr) {
        UnhookWinEvent(hook_destroy_);
        hook_destroy_ = nullptr;
    }
    if (hook_location_ != nullptr) {
        UnhookWinEvent(hook_location_);
        hook_location_ = nullptr;
    }
}

void CALLBACK WinEventCompositeGuard::WinEventProc(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND hwnd,
    LONG id_object,
    LONG id_child,
    DWORD /*event_thread*/,
    DWORD /*event_time*/) noexcept {
    // Fast-path filter: ignore all child controls, carets, scrollbars, and unwatched windows!
    if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || hwnd == nullptr) {
        return;
    }
    if (!IsWatchedHwnd(hwnd)) {
        return;
    }

    const HWND target = g_notify_hwnd.load(std::memory_order_acquire);
    const UINT msg = g_notify_msg.load(std::memory_order_acquire);
    if (target == nullptr || msg == 0) {
        return;
    }

    if (event == EVENT_OBJECT_DESTROY) {
        PostMessageW(target, msg, reinterpret_cast<WPARAM>(hwnd), 1);
        return;
    }

    if (ScopedProgrammaticWindowOp::IsSuppressedNow()) {
        return;
    }

    if (event == EVENT_SYSTEM_MOVESIZEEND ||
        event == EVENT_SYSTEM_MINIMIZESTART ||
        event == EVENT_OBJECT_LOCATIONCHANGE) {
        PostMessageW(target, msg, reinterpret_cast<WPARAM>(hwnd), 0);
    }
}

} // namespace peek::platform
