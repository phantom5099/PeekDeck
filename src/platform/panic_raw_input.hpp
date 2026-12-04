#pragma once

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace peek::platform {

// Anti-cheat friendly, zero-hook, zero-injection multi-tap Esc (`VK_ESCAPE`) key detector.
// Uses standard read-only `RegisterRawInputDevices(RIDEV_INPUTSINK)` (identical to OBS / Discord),
// NEVER installs `WH_KEYBOARD_LL`, and NEVER calls `SendInput`.
class PanicRawInputDetector {
public:
    static constexpr std::uint64_t kTripleTapWindowMs = 680ULL;
    static constexpr std::uint64_t kTriggerCooldownMs = 750ULL;

    PanicRawInputDetector() noexcept = default;
    ~PanicRawInputDetector() { Unregister(); }

    PanicRawInputDetector(const PanicRawInputDetector&) = delete;
    PanicRawInputDetector& operator=(const PanicRawInputDetector&) = delete;

    [[nodiscard]] bool Register(HWND sink_hwnd) noexcept;
    void Unregister() noexcept;

    // Processes WM_INPUT; returns true when 3 pure `Esc` key taps occur within kTripleTapWindowMs.
    [[nodiscard]] bool OnRawInput(LPARAM lparam, std::uint64_t now_ms) noexcept;

    // Pure state-machine step (also exposed for deterministic verification)
    [[nodiscard]] bool FeedKeyEvent(USHORT vkey, bool is_key_down, std::uint64_t now_ms) noexcept;
    void ResetSequence() noexcept;

    [[nodiscard]] bool IsRegistered() const noexcept { return registered_; }

private:
    [[nodiscard]] bool AnyModifierHeld() const noexcept {
        return shift_down_ || ctrl_down_ || alt_down_ || win_down_;
    }

    bool registered_{false};
    bool esc_down_{false};
    bool shift_down_{false};
    bool ctrl_down_{false};
    bool alt_down_{false};
    bool win_down_{false};
    bool chord_tainted_{false};
    std::array<std::uint64_t, 3> tap_down_ms_{};
    std::size_t tap_count_{0};
    std::uint64_t last_trigger_ms_{0};
};

} // namespace peek::platform
