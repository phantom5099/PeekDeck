#include "platform/panic_raw_input.hpp"

#include <memory>

namespace peek::platform {

bool PanicRawInputDetector::Register(HWND sink_hwnd) noexcept {
    if (sink_hwnd == nullptr || !IsWindow(sink_hwnd)) {
        return false;
    }
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rid.usUsage = 0x06;     // HID_USAGE_GENERIC_KEYBOARD
    rid.dwFlags = RIDEV_INPUTSINK;
    rid.hwndTarget = sink_hwnd;

    if (RegisterRawInputDevices(&rid, 1, sizeof(rid)) == FALSE) {
        return false;
    }
    registered_ = true;
    ResetSequence();
    return true;
}

void PanicRawInputDetector::Unregister() noexcept {
    if (!registered_) {
        return;
    }
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x06;
    rid.dwFlags = RIDEV_REMOVE;
    rid.hwndTarget = nullptr;
    (void)RegisterRawInputDevices(&rid, 1, sizeof(rid));
    registered_ = false;
    ResetSequence();
}

void PanicRawInputDetector::ResetSequence() noexcept {
    tap_count_ = 0;
    chord_tainted_ = false;
    esc_down_ = false;
    shift_down_ = false;
    ctrl_down_ = false;
    alt_down_ = false;
    win_down_ = false;
}

bool PanicRawInputDetector::FeedKeyEvent(USHORT vkey, bool is_key_down, std::uint64_t now_ms) noexcept {
    // Ignore hardware extended scan-code padding packets (0xFF)
    if (vkey == 0 || vkey == 0xFF) {
        return false;
    }

    // Track modifiers so Ctrl+Esc (Start Menu), Ctrl+Shift+Esc (Task Manager), and Alt+Esc never misfire!
    if (vkey == VK_SHIFT || vkey == VK_LSHIFT || vkey == VK_RSHIFT) {
        shift_down_ = is_key_down;
        if (is_key_down) {
            tap_count_ = 0;
            chord_tainted_ = true;
        } else if (!AnyModifierHeld() && !esc_down_) {
            chord_tainted_ = false;
        }
        return false;
    }
    if (vkey == VK_CONTROL || vkey == VK_LCONTROL || vkey == VK_RCONTROL) {
        ctrl_down_ = is_key_down;
        if (is_key_down) {
            tap_count_ = 0;
            chord_tainted_ = true;
        } else if (!AnyModifierHeld() && !esc_down_) {
            chord_tainted_ = false;
        }
        return false;
    }
    if (vkey == VK_MENU || vkey == VK_LMENU || vkey == VK_RMENU) {
        alt_down_ = is_key_down;
        if (is_key_down) {
            tap_count_ = 0;
            chord_tainted_ = true;
        } else if (!AnyModifierHeld() && !esc_down_) {
            chord_tainted_ = false;
        }
        return false;
    }
    if (vkey == VK_LWIN || vkey == VK_RWIN) {
        win_down_ = is_key_down;
        if (is_key_down) {
            tap_count_ = 0;
            chord_tainted_ = true;
        } else if (!AnyModifierHeld() && !esc_down_) {
            chord_tainted_ = false;
        }
        return false;
    }

    if (vkey == VK_ESCAPE) {
        if (is_key_down) {
            if (esc_down_) {
                // Ignore keyboard auto-repeat while holding Esc down!
                return false;
            }
            esc_down_ = true;

            if (AnyModifierHeld() || chord_tainted_) {
                tap_count_ = 0;
                chord_tainted_ = AnyModifierHeld();
                return false;
            }

            if (tap_count_ > 0 && (now_ms - tap_down_ms_[tap_count_ - 1U]) > kTripleTapWindowMs) {
                tap_count_ = 0;
            }

            if (tap_count_ < tap_down_ms_.size()) {
                tap_down_ms_[tap_count_++] = now_ms;
            } else {
                tap_down_ms_[0] = tap_down_ms_[1];
                tap_down_ms_[1] = tap_down_ms_[2];
                tap_down_ms_[2] = now_ms;
            }

            if (tap_count_ == 3U) {
                const std::uint64_t span_ms = tap_down_ms_[2] - tap_down_ms_[0];
                if (span_ms <= kTripleTapWindowMs &&
                    (now_ms - last_trigger_ms_) >= kTriggerCooldownMs) {
                    tap_count_ = 0;
                    last_trigger_ms_ = now_ms;
                    return true;
                }
            }
        } else {
            esc_down_ = false;
            if (!AnyModifierHeld()) {
                chord_tainted_ = false;
            }
        }
        return false;
    }

    // Any other key pressed cancels the isolated Esc triple-tap sequence!
    if (is_key_down) {
        tap_count_ = 0;
        if (esc_down_ || AnyModifierHeld()) {
            chord_tainted_ = true;
        }
    }
    return false;
}

bool PanicRawInputDetector::OnRawInput(LPARAM lparam, std::uint64_t now_ms) noexcept {
    UINT sz = 0;
    if (GetRawInputData(
            reinterpret_cast<HRAWINPUT>(lparam),
            RID_INPUT,
            nullptr,
            &sz,
            sizeof(RAWINPUTHEADER)) != 0 ||
        sz == 0) {
        return false;
    }

    std::array<BYTE, 128> stack_buf{};
    std::unique_ptr<BYTE[]> heap_buf;
    BYTE* ptr = stack_buf.data();
    if (sz > stack_buf.size()) {
        heap_buf = std::make_unique_for_overwrite<BYTE[]>(sz);
        ptr = heap_buf.get();
    }

    if (GetRawInputData(
            reinterpret_cast<HRAWINPUT>(lparam),
            RID_INPUT,
            ptr,
            &sz,
            sizeof(RAWINPUTHEADER)) != sz) {
        return false;
    }

    const auto* raw = reinterpret_cast<const RAWINPUT*>(ptr);
    if (raw->header.dwType != RIM_TYPEKEYBOARD) {
        return false;
    }

    const RAWKEYBOARD& kb = raw->data.keyboard;
    const bool is_down = (kb.Flags & RI_KEY_BREAK) == 0;
    return FeedKeyEvent(kb.VKey, is_down, now_ms);
}

} // namespace peek::platform
