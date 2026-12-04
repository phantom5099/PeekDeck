#include "core/log.hpp"
#include "platform/desktop_host.hpp"
#include "platform/dwm_thumbnail.hpp"
#include "platform/encoding.hpp"
#include "platform/shell_context_menu.hpp"
#include "platform/system_controls.hpp"
#include "platform/win32_raii.hpp"
#include "platform/window_tracker.hpp"
#include "ui/desktop_canvas.hpp"

#include <windows.h>
#include <dbghelp.h>
#include <dwmapi.h>
#include <knownfolders.h>
#include <ole2.h>
#include <shlobj.h>

#include <chrono>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

namespace {

std::wstring GetAppDataDir() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        peek::platform::UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path p = std::filesystem::path(raw) / L"PeekDeck";
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        return p.wstring();
    }
    return L".";
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ex_info) noexcept {
    // CRITICAL FAIL-SAFE: Always restore native Windows desktop icons, taskbar, isolated tabs, muted audio & DWM Peek state!
    peek::platform::DwmLivePreviewSession::ForceDeactivateGlobal();
    peek::platform::WindowTracker::RestoreIsolatedWindowsFailSafe();
    peek::platform::SystemControls::RestoreMutedProcessesFailSafe();
    peek::platform::DesktopHost::RestoreNativeIconsFailSafe();
    peek::platform::SystemControls::RestoreNativeTaskbarFailSafe();

    const std::wstring dump_path = GetAppDataDir() + L"\\crash.dmp";
    peek::platform::UniqueHandle file(CreateFileW(
        dump_path.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (file && file.get() != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{};
        mei.ThreadId = GetCurrentThreadId();
        mei.ExceptionPointers = ex_info;
        mei.ClientPointers = FALSE;
        MiniDumpWriteDump(
            GetCurrentProcess(),
            GetCurrentProcessId(),
            file.get(),
            MiniDumpNormal,
            &mei,
            nullptr,
            nullptr);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

double QueryProcessCpuSeconds() noexcept {
    FILETIME create_t{}, exit_t{}, kernel_t{}, user_t{};
    if (!GetProcessTimes(GetCurrentProcess(), &create_t, &exit_t, &kernel_t, &user_t)) {
        return 0.0;
    }
    ULARGE_INTEGER k{}, u{};
    k.LowPart = kernel_t.dwLowDateTime;
    k.HighPart = kernel_t.dwHighDateTime;
    u.LowPart = user_t.dwLowDateTime;
    u.HighPart = user_t.dwHighDateTime;
    return static_cast<double>(k.QuadPart + u.QuadPart) * 1e-7;
}

int RunBenchmark(HINSTANCE instance, const std::wstring& report_path) {
    const auto t_start = std::chrono::steady_clock::now();

    peek::ui::DesktopCanvasWindow desktop;
    auto init_res = desktop.Initialize(instance, false, false);
    const auto t_first_frame = std::chrono::steady_clock::now();
    if (!init_res) {
        std::ofstream out(report_path, std::ios::out | std::ios::trunc);
        out << "BENCH_FAILED: " << init_res.error().Format() << "\n";
        return 2;
    }
    const auto mem_after_init = peek::platform::QueryProcessMemory();

    const auto t_icons_begin = std::chrono::steady_clock::now();
    desktop.LoadIconsSynchronouslyForBench();
    const auto t_icons_end = std::chrono::steady_clock::now();
    const auto mem_after_icons = peek::platform::QueryProcessMemory();

    // Benchmark 120 desktop canvas frames
    constexpr int kDesktopFrames = 120;
    double desktop_sum_ms = 0.0;
    double desktop_max_ms = 0.0;
    for (int i = 0; i < kDesktopFrames; ++i) {
        const auto f0 = std::chrono::steady_clock::now();
        (void)desktop.RenderDesktop();
        const auto f1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(f1 - f0).count();
        desktop_sum_ms += ms;
        desktop_max_ms = std::max(desktop_max_ms, ms);
    }

    // Benchmark 120 spring-animated popup frames (open -> settle -> close)
    desktop.OpenDeckForBench(0);
    constexpr int kPopupFrames = 120;
    double popup_sum_ms = 0.0;
    double popup_max_ms = 0.0;
    for (int i = 0; i < kPopupFrames; ++i) {
        const auto f0 = std::chrono::steady_clock::now();
        (void)desktop.Popup().TickAnimation(1.0f / 120.0f);
        (void)desktop.Popup().Render();
        const auto f1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(f1 - f0).count();
        popup_sum_ms += ms;
        popup_max_ms = std::max(popup_max_ms, ms);
    }
    desktop.ClosePopupImmediate();

    // Trim unused working set pages upon entering idle, then measure 1s idle CPU & memory.
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    const double cpu0 = QueryProcessCpuSeconds();
    Sleep(1000);
    const double cpu1 = QueryProcessCpuSeconds();
    const double idle_cpu_pct = (cpu1 - cpu0) * 100.0;
    const auto mem = peek::platform::QueryProcessMemory();
    const auto tel = desktop.Telemetry();

    const double cold_start_ms = std::chrono::duration<double, std::milli>(t_first_frame - t_start).count();
    const double icon_load_ms = std::chrono::duration<double, std::milli>(t_icons_end - t_icons_begin).count();

    const auto shell_menu_items = peek::platform::ProbeDesktopBackgroundMenuLabels(desktop.Hwnd());
    std::string menu_dump;
    for (const auto& lbl : shell_menu_items) {
        if (!menu_dump.empty()) menu_dump += " | ";
        menu_dump += lbl;
    }

    const std::string report = std::format(
        "BENCH_STATUS=OK\n"
        "COLD_START_FIRST_FRAME_MS={:.2f}\n"
        "ICON_EXTRACT_TOTAL_MS={:.2f}\n"
        "DESKTOP_DECKS={}\n"
        "DESKTOP_ITEMS={}\n"
        "LOADED_ICONS={}\n"
        "DESKTOP_AVG_FRAME_MS={:.3f}\n"
        "DESKTOP_MAX_FRAME_MS={:.3f}\n"
        "POPUP_AVG_FRAME_MS={:.3f}\n"
        "POPUP_MAX_FRAME_MS={:.3f}\n"
        "RAM_AFTER_INIT_WS_MB={:.2f}\n"
        "RAM_AFTER_INIT_PRIV_MB={:.2f}\n"
        "RAM_AFTER_ICONS_WS_MB={:.2f}\n"
        "RAM_AFTER_ICONS_PRIV_MB={:.2f}\n"
        "IDLE_WORKING_SET_MB={:.2f}\n"
        "IDLE_PRIVATE_MB={:.2f}\n"
        "IDLE_CPU_PCT={:.3f}\n"
        "ATTACH_MODE={}\n"
        "SHELL_BG_MENU_COUNT={}\n"
        "SHELL_BG_MENU_ITEMS={}\n",
        cold_start_ms,
        icon_load_ms,
        tel.deck_count,
        tel.total_items,
        tel.loaded_icons,
        desktop_sum_ms / static_cast<double>(kDesktopFrames),
        desktop_max_ms,
        popup_sum_ms / static_cast<double>(kPopupFrames),
        popup_max_ms,
        mem_after_init.working_set_mb,
        mem_after_init.private_usage_mb,
        mem_after_icons.working_set_mb,
        mem_after_icons.private_usage_mb,
        mem.working_set_mb,
        mem.private_usage_mb,
        idle_cpu_pct,
        static_cast<int>(tel.attach_mode),
        shell_menu_items.size(),
        menu_dump);

    std::ofstream out(report_path, std::ios::out | std::ios::trunc);
    out << report;
    return 0;
}

} // namespace

struct ScopedOleInit {
    bool initialized{false};
    ScopedOleInit() noexcept { initialized = SUCCEEDED(OleInitialize(nullptr)); }
    ~ScopedOleInit() {
        if (initialized) OleUninitialize();
    }
    ScopedOleInit(const ScopedOleInit&) = delete;
    ScopedOleInit& operator=(const ScopedOleInit&) = delete;
};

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

void SpawnOutOfProcessFailSafeGuard() noexcept {
    wchar_t self_path[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, self_path, static_cast<DWORD>(std::size(self_path)));
    if (len == 0 || len >= std::size(self_path)) {
        return;
    }

    const DWORD my_pid = GetCurrentProcessId();
    const std::filesystem::path self_fs(self_path);
    const std::filesystem::path guard_fs = self_fs.parent_path() / L"PeekDeckGuard.exe";

    std::error_code ec;
    std::wstring app_exe;
    std::wstring cmd_str;
    if (std::filesystem::exists(guard_fs, ec)) {
        app_exe = guard_fs.wstring();
        cmd_str = std::format(L"\"{}\" {}", app_exe, my_pid);
    } else {
        app_exe = self_path;
        cmd_str = std::format(L"\"{}\" --watchdog {}", app_exe, my_pid);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> mutable_cmd(cmd_str.begin(), cmd_str.end());
    mutable_cmd.push_back(L'\0');

    // Try CREATE_BREAKAWAY_FROM_JOB first so Task Manager group-kill won't terminate the guard;
    // fall back to CREATE_NO_WINDOW when running inside a non-breakaway Job Object.
    BOOL spawned = CreateProcessW(
        app_exe.c_str(),
        mutable_cmd.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_BREAKAWAY_FROM_JOB | CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    if (!spawned) {
        mutable_cmd.assign(cmd_str.begin(), cmd_str.end());
        mutable_cmd.push_back(L'\0');
        spawned = CreateProcessW(
            app_exe.c_str(),
            mutable_cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW,
            nullptr,
            nullptr,
            &si,
            &pi);
    }
    if (spawned) {
        if (pi.hThread != nullptr) CloseHandle(pi.hThread);
        if (pi.hProcess != nullptr) CloseHandle(pi.hProcess);
    }
}

int RunSelfWatchdogFallback(std::wstring_view tail) noexcept {
    while (!tail.empty() && tail.front() == L' ') {
        tail.remove_prefix(1);
    }
    const std::wstring s(tail);
    wchar_t* end_ptr = nullptr;
    const unsigned long raw_pid = std::wcstoul(s.c_str(), &end_ptr, 10);
    if (raw_pid == 0UL || raw_pid == GetCurrentProcessId()) {
        return 0;
    }
    if (HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(raw_pid)); parent != nullptr) {
        (void)WaitForSingleObject(parent, INFINITE);
        CloseHandle(parent);
    }
    const std::wstring mutex_name = BuildSingleInstanceMutexName();
    peek::platform::UniqueHandle live_mtx(OpenMutexW(SYNCHRONIZE, FALSE, mutex_name.c_str()));
    if (live_mtx) {
        return 0;
    }
    peek::platform::WindowTracker::RecoverStaleIsolatedWindowsOnStartup();
    peek::platform::DesktopHost::RecoverStaleNativeIconsOnStartup();
    peek::platform::SystemControls::RecoverStaleTaskbarOnStartup();
    return 0;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmd_line, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    const std::wstring args = cmd_line != nullptr ? std::wstring(cmd_line) : std::wstring();
    if (const auto wd_pos = args.find(L"--watchdog"); wd_pos != std::wstring::npos) {
        return RunSelfWatchdogFallback(std::wstring_view(args).substr(wd_pos + 10));
    }

    SetUnhandledExceptionFilter(&CrashFilter);
    std::atexit(&peek::platform::DwmLivePreviewSession::ForceDeactivateGlobal);
    std::atexit(&peek::platform::WindowTracker::RestoreIsolatedWindowsFailSafe);
    std::atexit(&peek::platform::SystemControls::RestoreMutedProcessesFailSafe);
    std::atexit(&peek::platform::DesktopHost::RestoreNativeIconsFailSafe);
    std::atexit(&peek::platform::SystemControls::RestoreNativeTaskbarFailSafe);

    ScopedOleInit ole_init;
    peek::platform::DesktopHost::RecoverStaleNativeIconsOnStartup();
    peek::platform::SystemControls::RecoverStaleTaskbarOnStartup();
    peek::platform::WindowTracker::RecoverStaleIsolatedWindowsOnStartup();
    peek::platform::EnableDarkContextMenus(true);
    const std::wstring app_dir = GetAppDataDir();
    peek::core::Logger::Instance().SetLogFile(peek::platform::WideToUtf8(app_dir + L"\\peekdeck.log"));
    peek::core::LogInfo("PeekDeck starting...");

    const bool bench_mode = args.find(L"--bench") != std::wstring::npos;
    const bool start_native =
        args.find(L"--native") != std::wstring::npos ||
        args.find(L"--no-hide-native") != std::wstring::npos;

    if (bench_mode) {
        std::wstring report_path = app_dir + L"\\bench_result.txt";
        if (const auto pos = args.find(L"--report="); pos != std::wstring::npos) {
            report_path = args.substr(pos + 9);
            if (!report_path.empty() && report_path.front() == L'"' && report_path.back() == L'"') {
                report_path = report_path.substr(1, report_path.size() - 2);
            }
        }
        return RunBenchmark(instance, report_path);
    }

    const std::wstring mutex_name = BuildSingleInstanceMutexName();
    peek::platform::UniqueHandle single_mutex(CreateMutexW(nullptr, TRUE, mutex_name.c_str()));
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        peek::core::LogInfo("PeekDeck already running on this desktop; exiting duplicate launch.");
        return 0;
    }

    if (!start_native) {
        SpawnOutOfProcessFailSafeGuard();
    }

    peek::ui::DesktopCanvasWindow desktop;
    auto init_res = desktop.Initialize(instance, !start_native, true);
    if (!init_res) {
        peek::core::LogError(init_res.error().Format());
        MessageBoxW(
            nullptr,
            peek::platform::Utf8ToWide("PeekDeck 初始化失败:\n" + init_res.error().Format()).c_str(),
            L"PeekDeck Error",
            MB_ICONERROR | MB_OK);
        return 1;
    }

    MSG msg{};
    auto prev_tick = std::chrono::steady_clock::now();

    for (;;) {
        if (!desktop.IsAnimating()) {
            // Zero-CPU idle state: block inside kernel until next Win32 event!
            const BOOL ret = GetMessageW(&msg, nullptr, 0, 0);
            if (ret <= 0) {
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            prev_tick = std::chrono::steady_clock::now();
            if (desktop.IsAnimating()) {
                desktop.TickFrame(1.0f / 60.0f);
            }
        } else {
            // Active spring animation: drain messages and step cleanly at DWM VSync cadence.
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    goto exit_loop;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            const auto now = std::chrono::steady_clock::now();
            const float dt = std::chrono::duration<float>(now - prev_tick).count();
            prev_tick = now;
            desktop.TickFrame(dt);

            if (FAILED(DwmFlush())) {
                Sleep(8);
            }
        }
    }

exit_loop:
    peek::platform::WindowTracker::RestoreIsolatedWindowsFailSafe();
    peek::platform::SystemControls::RestoreMutedProcessesFailSafe();
    peek::platform::DesktopHost::RestoreNativeIconsFailSafe();
    peek::platform::SystemControls::RestoreNativeTaskbarFailSafe();
    peek::core::LogInfo("PeekDeck exited cleanly.");
    return static_cast<int>(msg.wParam);
}
