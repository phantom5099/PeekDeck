#include "platform/desktop_host.hpp"
#include "platform/system_controls.hpp"
#include "platform/win32_raii.hpp"
#include "platform/window_tracker.hpp"

#include <windows.h>

#include <cwchar>
#include <string>

namespace {

std::wstring BuildSingleInstanceMutexName() {
    std::wstring mutex_name = L"Local\\PeekDeck_SingleInstance_v1";
    if (HDESK hdesk = GetThreadDesktop(GetCurrentThreadId()); hdesk != nullptr) {
        wchar_t dname[64]{};
        DWORD needed = 0;
        if (GetUserObjectInformationW(hdesk, UOI_NAME, dname, sizeof(dname), &needed) && dname[0] != L'\0') {
            for (wchar_t& ch : dname) {
                if (ch == L'\\' || ch == L'/') ch = L'_';
            }
            mutex_name += L"_";
            mutex_name += dname;
        }
    }
    return mutex_name;
}

} // namespace

int WINAPI wWinMain(
    _In_ HINSTANCE /*instance*/,
    _In_opt_ HINSTANCE /*prev_instance*/,
    _In_ PWSTR cmd_line,
    _In_ int /*cmd_show*/) {
    if (cmd_line == nullptr || cmd_line[0] == L'\0') {
        return 0;
    }

    wchar_t* end_ptr = nullptr;
    const unsigned long raw_pid = std::wcstoul(cmd_line, &end_ptr, 10);
    if (raw_pid == 0UL || raw_pid == GetCurrentProcessId()) {
        return 0;
    }

    // Wait inside NT kernel with 0.00% CPU until PeekDeck.exe exits or is terminated.
    if (HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(raw_pid)); parent != nullptr) {
        (void)WaitForSingleObject(parent, INFINITE);
        CloseHandle(parent);
    }

    // If another PeekDeck instance is already running on this desktop, let it own shell state.
    const std::wstring mutex_name = BuildSingleInstanceMutexName();
    peek::platform::UniqueHandle live_mtx(OpenMutexW(SYNCHRONIZE, FALSE, mutex_name.c_str()));
    if (live_mtx) {
        return 0;
    }

    // If PeekDeck exited cleanly, all `.bak` files are already removed and these are <0.1ms no-ops.
    // If PeekDeck was force-killed (Task Manager / TerminateProcess), immediately restore everything!
    peek::platform::WindowTracker::RecoverStaleIsolatedWindowsOnStartup();
    peek::platform::DesktopHost::RecoverStaleNativeIconsOnStartup();
    peek::platform::SystemControls::RecoverStaleTaskbarOnStartup();
    return 0;
}
