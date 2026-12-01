#pragma once

#include "platform/win32_raii.hpp"

#include <windows.h>

#include <string>
#include <thread>

namespace peek::platform {

class DesktopWatcher {
public:
    DesktopWatcher() = default;
    ~DesktopWatcher();

    DesktopWatcher(const DesktopWatcher&) = delete;
    DesktopWatcher& operator=(const DesktopWatcher&) = delete;

    void Start(HWND notify_hwnd, UINT notify_msg, std::string user_desktop_utf8);
    void Stop() noexcept;

private:
    UniqueHandle stop_event_;
    std::jthread worker_;
};

} // namespace peek::platform
