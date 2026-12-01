#include "platform/system_controls.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"
#include "platform/win32_raii.hpp"

#include <dwmapi.h>
#include <endpointvolume.h>
#include <highlevelmonitorconfigurationapi.h>
#include <knownfolders.h>
#include <mmdeviceapi.h>
#include <oleauto.h>
#include <physicalmonitorenumerationapi.h>
#include <powrprof.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wbemidl.h>
#include <wlanapi.h>

#pragma warning(push, 3)
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>
#pragma warning(pop)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>

namespace peek::platform {

namespace {

std::atomic<bool> g_taskbar_hidden_by_peek{false};
std::atomic<bool> g_saved_work_area_valid{false};
RECT g_saved_work_area{};

std::uint64_t FileTimeToU64(FILETIME ft) noexcept {
    ULARGE_INTEGER u{};
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart;
}

float SampleCpuPercent() noexcept {
    static std::uint64_t prev_idle = 0;
    static std::uint64_t prev_kernel = 0;
    static std::uint64_t prev_user = 0;
    static float last_val = 0.0f;

    FILETIME idle{}, kernel{}, user{};
    if (!GetSystemTimes(&idle, &kernel, &user)) {
        return last_val;
    }
    const std::uint64_t cur_idle = FileTimeToU64(idle);
    const std::uint64_t cur_kernel = FileTimeToU64(kernel);
    const std::uint64_t cur_user = FileTimeToU64(user);

    if (prev_kernel != 0 || prev_user != 0) {
        const std::uint64_t d_idle = cur_idle - prev_idle;
        const std::uint64_t d_total = (cur_kernel - prev_kernel) + (cur_user - prev_user);
        if (d_total > 0) {
            const double busy = static_cast<double>(d_total > d_idle ? (d_total - d_idle) : 0);
            last_val = std::clamp(static_cast<float>(busy * 100.0 / static_cast<double>(d_total)), 0.0f, 100.0f);
        }
    }
    prev_idle = cur_idle;
    prev_kernel = cur_kernel;
    prev_user = cur_user;
    return last_val;
}

ComPtr<IAudioEndpointVolume> GetDefaultAudioEndpoint() noexcept {
    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || !enumerator) {
        return {};
    }
    ComPtr<IMMDevice> device;
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) {
        return {};
    }
    ComPtr<IAudioEndpointVolume> ep;
    void* raw_ep = nullptr;
    hr = device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &raw_ep);
    if (FAILED(hr) || raw_ep == nullptr) {
        return {};
    }
    ep.Attach(static_cast<IAudioEndpointVolume*>(raw_ep));
    return ep;
}

void SendMediaKey(WORD vk) noexcept {
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = vk;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}

void SendWinChord(WORD vk) noexcept {
    INPUT inputs[4]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_LWIN;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = vk;
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = vk;
    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = VK_LWIN;
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, inputs, sizeof(INPUT));
}

bool QueryWifiStatus(bool& out_connected, std::string& out_ssid) noexcept {
    out_connected = false;
    out_ssid.clear();

    DWORD negotiated = 0;
    HANDLE client = nullptr;
    if (WlanOpenHandle(2, nullptr, &negotiated, &client) != ERROR_SUCCESS || client == nullptr) {
        return false;
    }

    PWLAN_INTERFACE_INFO_LIST list = nullptr;
    if (WlanEnumInterfaces(client, nullptr, &list) == ERROR_SUCCESS && list != nullptr) {
        for (DWORD i = 0; i < list->dwNumberOfItems; ++i) {
            const auto& info = list->InterfaceInfo[i];
            if (info.isState == wlan_interface_state_connected) {
                out_connected = true;
                DWORD data_sz = 0;
                PWLAN_CONNECTION_ATTRIBUTES attr = nullptr;
                WLAN_OPCODE_VALUE_TYPE op_type = wlan_opcode_value_type_invalid;
                if (WlanQueryInterface(
                        client,
                        &info.InterfaceGuid,
                        wlan_intf_opcode_current_connection,
                        nullptr,
                        &data_sz,
                        reinterpret_cast<PVOID*>(&attr),
                        &op_type) == ERROR_SUCCESS &&
                    attr != nullptr) {
                    const auto& ssid = attr->wlanAssociationAttributes.dot11Ssid;
                    if (ssid.uSSIDLength > 0 && ssid.uSSIDLength <= DOT11_SSID_MAX_LENGTH) {
                        out_ssid.assign(reinterpret_cast<const char*>(ssid.ucSSID), ssid.uSSIDLength);
                    }
                    WlanFreeMemory(attr);
                }
                break;
            }
        }
        WlanFreeMemory(list);
    }
    WlanCloseHandle(client, nullptr);
    return true;
}

bool QueryWmiLaptopBrightness(float& out_0_to_1) noexcept {
    ComPtr<IWbemLocator> loc;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&loc))) || !loc) {
        return false;
    }
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    ComPtr<IWbemServices> svc;
    HRESULT hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc);
    SysFreeString(ns);
    if (FAILED(hr) || !svc) {
        return false;
    }
    (void)CoSetProxyBlanket(
        svc.Get(),
        RPC_C_AUTHN_WINNT,
        RPC_C_AUTHZ_NONE,
        nullptr,
        RPC_C_AUTHN_LEVEL_CALL,
        RPC_C_IMP_LEVEL_IMPERSONATE,
        nullptr,
        EOAC_NONE);

    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT CurrentBrightness FROM WmiMonitorBrightness");
    ComPtr<IEnumWbemClassObject> enumer;
    hr = svc->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &enumer);
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr) || !enumer) {
        return false;
    }

    ComPtr<IWbemClassObject> obj;
    ULONG returned = 0;
    if (SUCCEEDED(enumer->Next(150, 1, &obj, &returned)) && returned > 0 && obj) {
        VARIANT vt{};
        VariantInit(&vt);
        if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &vt, nullptr, nullptr))) {
            if (vt.vt == VT_UI1) {
                out_0_to_1 = std::clamp(static_cast<float>(vt.bVal) / 100.0f, 0.0f, 1.0f);
                VariantClear(&vt);
                return true;
            }
            if (vt.vt == VT_I4) {
                out_0_to_1 = std::clamp(static_cast<float>(vt.lVal) / 100.0f, 0.0f, 1.0f);
                VariantClear(&vt);
                return true;
            }
        }
        VariantClear(&vt);
    }
    return false;
}

bool SetWmiLaptopBrightness(float brightness_0_to_1) noexcept {
    ComPtr<IWbemLocator> loc;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&loc))) || !loc) {
        return false;
    }
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    ComPtr<IWbemServices> svc;
    HRESULT hr = loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc);
    SysFreeString(ns);
    if (FAILED(hr) || !svc) {
        return false;
    }
    (void)CoSetProxyBlanket(
        svc.Get(),
        RPC_C_AUTHN_WINNT,
        RPC_C_AUTHZ_NONE,
        nullptr,
        RPC_C_AUTHN_LEVEL_CALL,
        RPC_C_IMP_LEVEL_IMPERSONATE,
        nullptr,
        EOAC_NONE);

    BSTR cls_name = SysAllocString(L"WmiMonitorBrightnessMethods");
    ComPtr<IWbemClassObject> cls;
    hr = svc->GetObject(cls_name, 0, nullptr, &cls, nullptr);
    if (FAILED(hr) || !cls) {
        SysFreeString(cls_name);
        return false;
    }
    ComPtr<IWbemClassObject> in_def;
    hr = cls->GetMethod(L"WmiSetBrightness", 0, &in_def, nullptr);
    if (FAILED(hr) || !in_def) {
        SysFreeString(cls_name);
        return false;
    }
    ComPtr<IWbemClassObject> in_inst;
    hr = in_def->SpawnInstance(0, &in_inst);
    if (FAILED(hr) || !in_inst) {
        SysFreeString(cls_name);
        return false;
    }

    VARIANT v_timeout{};
    v_timeout.vt = VT_I4;
    v_timeout.lVal = 0;
    (void)in_inst->Put(L"Timeout", 0, &v_timeout, CIM_UINT32);

    VARIANT v_bright{};
    v_bright.vt = VT_UI1;
    v_bright.bVal = static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(brightness_0_to_1 * 100.0f)), 0, 100));
    (void)in_inst->Put(L"Brightness", 0, &v_bright, CIM_UINT8);

    ComPtr<IEnumWbemClassObject> enumer;
    hr = svc->CreateInstanceEnum(cls_name, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &enumer);
    SysFreeString(cls_name);
    if (FAILED(hr) || !enumer) {
        return false;
    }

    bool applied = false;
    ComPtr<IWbemClassObject> inst;
    ULONG returned = 0;
    while (SUCCEEDED(enumer->Next(150, 1, &inst, &returned)) && returned > 0 && inst) {
        VARIANT path_vt{};
        VariantInit(&path_vt);
        if (SUCCEEDED(inst->Get(L"__PATH", 0, &path_vt, nullptr, nullptr)) && path_vt.vt == VT_BSTR && path_vt.bstrVal) {
            BSTR method = SysAllocString(L"WmiSetBrightness");
            if (SUCCEEDED(svc->ExecMethod(path_vt.bstrVal, method, 0, nullptr, in_inst.Get(), nullptr, nullptr))) {
                applied = true;
            }
            SysFreeString(method);
        }
        VariantClear(&path_vt);
        inst.Reset();
    }
    return applied;
}

bool QueryDdcBrightness(float& out_0_to_1) noexcept {
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    DWORD count = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(mon, &count) || count == 0) {
        return false;
    }
    PHYSICAL_MONITOR pm{};
    if (!GetPhysicalMonitorsFromHMONITOR(mon, 1, &pm)) {
        return false;
    }
    DWORD mn = 0, cur = 0, mx = 0;
    const BOOL ok = GetMonitorBrightness(pm.hPhysicalMonitor, &mn, &cur, &mx);
    DestroyPhysicalMonitors(1, &pm);
    if (!ok || mx <= mn) {
        return false;
    }
    out_0_to_1 = std::clamp(static_cast<float>(cur - mn) / static_cast<float>(mx - mn), 0.0f, 1.0f);
    return true;
}

} // namespace

SystemTelemetrySnapshot SystemControls::QueryTelemetry() noexcept {
    SystemTelemetrySnapshot s{};
    s.cpu_percent = SampleCpuPercent();

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        s.ram_percent = static_cast<float>(ms.dwMemoryLoad);
    }

    SYSTEM_POWER_STATUS pwr{};
    if (GetSystemPowerStatus(&pwr) && pwr.BatteryLifePercent <= 100 && (pwr.BatteryFlag & 128) == 0) {
        s.battery_percent = static_cast<int>(pwr.BatteryLifePercent);
        s.battery_charging = (pwr.ACLineStatus == 1);
        if (!s.battery_charging && pwr.BatteryLifeTime != static_cast<DWORD>(-1) && pwr.BatteryLifeTime > 60) {
            s.battery_life_minutes = static_cast<int>(pwr.BatteryLifeTime / 60U);
        }
    }

    // Cache Wi-Fi & brightness gently (every 2.5s) to keep idle polling near zero cost
    static bool cached_wifi_conn = false;
    static std::string cached_wifi_ssid;
    static std::uint64_t last_wifi_ms = 0;
    const std::uint64_t now_ms = GetTickCount64();
    if (last_wifi_ms == 0 || (now_ms - last_wifi_ms) > 2500ULL) {
        (void)QueryWifiStatus(cached_wifi_conn, cached_wifi_ssid);
        last_wifi_ms = now_ms;
    }
    s.wifi_connected = cached_wifi_conn;
    s.wifi_ssid_utf8 = cached_wifi_ssid;

    if (auto ep = GetDefaultAudioEndpoint(); ep) {
        float vol = 0.5f;
        BOOL muted = FALSE;
        if (SUCCEEDED(ep->GetMasterVolumeLevelScalar(&vol))) {
            s.master_volume = std::clamp(vol, 0.0f, 1.0f);
        }
        if (SUCCEEDED(ep->GetMute(&muted))) {
            s.master_muted = (muted != FALSE);
        }
    }

    static bool brightness_checked = false;
    static bool brightness_ok = false;
    static float cached_brightness = 0.8f;
    static std::uint64_t last_bright_ms = 0;
    if (!brightness_checked || (brightness_ok && (now_ms - last_bright_ms) > 3000ULL)) {
        brightness_checked = true;
        brightness_ok = QueryWmiLaptopBrightness(cached_brightness) || QueryDdcBrightness(cached_brightness);
        last_bright_ms = now_ms;
    }
    s.brightness_supported = brightness_ok;
    s.brightness = cached_brightness;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    static constexpr const char* kWeekdays[7] = {
        "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"
    };
    static constexpr const char* kShortWeekdays[7] = {
        "周日", "周一", "周二", "周三", "周四", "周五", "周六"
    };
    s.year = st.wYear;
    s.month = st.wMonth;
    s.day = st.wDay;
    s.time_hhmm = std::format("{:02}:{:02}", st.wHour, st.wMinute);
    s.time_hhmmss = std::format("{:02}:{:02}:{:02}", st.wHour, st.wMinute, st.wSecond);
    s.short_date = std::format("{}/{} {}", st.wMonth, st.wDay, kShortWeekdays[st.wDayOfWeek % 7]);
    s.date_chinese = std::format("{}年{}月{}日 {}", st.wYear, st.wMonth, st.wDay, kWeekdays[st.wDayOfWeek % 7]);
    return s;
}

void SystemControls::SetMasterVolume(float volume_0_to_1) noexcept {
    if (auto ep = GetDefaultAudioEndpoint(); ep) {
        const float clamped = std::clamp(volume_0_to_1, 0.0f, 1.0f);
        (void)ep->SetMasterVolumeLevelScalar(clamped, nullptr);
        if (clamped > 0.01f) {
            (void)ep->SetMute(FALSE, nullptr);
        }
    }
}

void SystemControls::AdjustMasterVolume(float delta) noexcept {
    if (auto ep = GetDefaultAudioEndpoint(); ep) {
        float cur = 0.5f;
        if (SUCCEEDED(ep->GetMasterVolumeLevelScalar(&cur))) {
            const float next = std::clamp(cur + delta, 0.0f, 1.0f);
            (void)ep->SetMasterVolumeLevelScalar(next, nullptr);
            if (next > 0.01f) {
                (void)ep->SetMute(FALSE, nullptr);
            }
        }
    }
}

void SystemControls::ToggleMasterMute() noexcept {
    if (auto ep = GetDefaultAudioEndpoint(); ep) {
        BOOL muted = FALSE;
        if (SUCCEEDED(ep->GetMute(&muted))) {
            (void)ep->SetMute(muted ? FALSE : TRUE, nullptr);
        }
    }
}

void SystemControls::SetMonitorBrightness(float brightness_0_to_1) noexcept {
    if (SetWmiLaptopBrightness(brightness_0_to_1)) {
        return;
    }
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    DWORD count = 0;
    if (!GetNumberOfPhysicalMonitorsFromHMONITOR(mon, &count) || count == 0) {
        return;
    }
    PHYSICAL_MONITOR pm{};
    if (!GetPhysicalMonitorsFromHMONITOR(mon, 1, &pm)) {
        return;
    }
    DWORD mn = 0, cur = 0, mx = 0;
    if (GetMonitorBrightness(pm.hPhysicalMonitor, &mn, &cur, &mx) && mx > mn) {
        const float clamped = std::clamp(brightness_0_to_1, 0.0f, 1.0f);
        const DWORD val = mn + static_cast<DWORD>(std::lround(clamped * static_cast<float>(mx - mn)));
        (void)::SetMonitorBrightness(pm.hPhysicalMonitor, val);
    }
    DestroyPhysicalMonitors(1, &pm);
}

MediaSessionSnapshot SystemControls::QueryMediaSession() noexcept {
    MediaSessionSnapshot snap{};
    try {
        using namespace winrt::Windows::Media::Control;
        auto op = GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
        if (op.wait_for(std::chrono::milliseconds(40)) != winrt::Windows::Foundation::AsyncStatus::Completed) {
            return snap;
        }
        auto mgr = op.GetResults();
        if (!mgr) return snap;
        auto session = mgr.GetCurrentSession();
        if (!session) return snap;

        snap.has_session = true;
        if (auto info = session.GetPlaybackInfo(); info) {
            snap.is_playing =
                info.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
        }
        auto prop_op = session.TryGetMediaPropertiesAsync();
        if (prop_op.wait_for(std::chrono::milliseconds(40)) == winrt::Windows::Foundation::AsyncStatus::Completed) {
            auto props = prop_op.GetResults();
            if (props) {
                snap.title_utf8 = WideToUtf8(props.Title().c_str());
                snap.artist_utf8 = WideToUtf8(props.Artist().c_str());
            }
        }
    } catch (...) {
    }
    return snap;
}

void SystemControls::MediaPlayPause() noexcept { SendMediaKey(VK_MEDIA_PLAY_PAUSE); }
void SystemControls::MediaNextTrack() noexcept { SendMediaKey(VK_MEDIA_NEXT_TRACK); }
void SystemControls::MediaPrevTrack() noexcept { SendMediaKey(VK_MEDIA_PREV_TRACK); }

void ExpandAlreadyMaximizedWindowsToFullScreen(const RECT& full_rc) noexcept {
    struct Ctx {
        RECT full_rc;
        DWORD self_pid;
        HMONITOR primary_mon;
    } ctx{full_rc, GetCurrentProcessId(), MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            const auto* c = reinterpret_cast<const Ctx*>(lp);
            if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || !IsZoomed(hwnd)) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == c->self_pid) {
                return TRUE;
            }
            if (MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != c->primary_mon) {
                return TRUE;
            }
            RECT win_rc{};
            if (!GetWindowRect(hwnd, &win_rc)) {
                return TRUE;
            }
            RECT vis_rc = win_rc;
            if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &vis_rc, sizeof(vis_rc)))) {
                vis_rc = win_rc;
            }
            // If this maximized window stopped short at the old native taskbar boundary, stretch it cleanly!
            const int gap_bottom = c->full_rc.bottom - vis_rc.bottom;
            if (gap_bottom >= 16 && gap_bottom <= 160) {
                SetWindowPos(
                    hwnd,
                    nullptr,
                    win_rc.left,
                    win_rc.top,
                    win_rc.right - win_rc.left,
                    (win_rc.bottom - win_rc.top) + gap_bottom,
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
}

void SystemControls::SetNativeTaskbarHidden(bool hidden) noexcept {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    HWND sec_tray = FindWindowW(L"Shell_SecondaryTrayWnd", nullptr);

    if (hidden) {
        const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
        RECT full_rc{mon.x, mon.y, mon.x + mon.width, mon.y + mon.height};

        if (!g_saved_work_area_valid.load(std::memory_order_relaxed)) {
            RECT orig{};
            if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &orig, 0) && orig.bottom < full_rc.bottom) {
                g_saved_work_area = orig;
                g_saved_work_area_valid.store(true, std::memory_order_relaxed);
            }
        }
        if (tray != nullptr) ShowWindow(tray, SW_HIDE);
        if (sec_tray != nullptr) ShowWindow(sec_tray, SW_HIDE);

        // CRITICAL on Windows 11: pass flags = 0 (NOT SPIF_SENDCHANGE) so Shell_TrayWnd does NOT
        // immediately intercept WM_SETTINGCHANGE and revert rcWork back to bottom - 48 DIP!
        (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
        ExpandAlreadyMaximizedWindowsToFullScreen(full_rc);
        g_taskbar_hidden_by_peek.store(true, std::memory_order_relaxed);
    } else {
        RestoreNativeTaskbarFailSafe();
    }
}

void SystemControls::MaintainHiddenTaskbarWorkArea() noexcept {
    if (!g_taskbar_hidden_by_peek.load(std::memory_order_relaxed)) {
        return;
    }
    if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr); tray != nullptr && IsWindowVisible(tray)) {
        ShowWindow(tray, SW_HIDE);
    }
    if (HWND sec = FindWindowW(L"Shell_SecondaryTrayWnd", nullptr); sec != nullptr && IsWindowVisible(sec)) {
        ShowWindow(sec, SW_HIDE);
    }

    const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
    RECT full_rc{mon.x, mon.y, mon.x + mon.width, mon.y + mon.height};
    RECT cur_rc{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &cur_rc, 0) && cur_rc.bottom < full_rc.bottom) {
        (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
        ExpandAlreadyMaximizedWindowsToFullScreen(full_rc);
    }
}

bool SystemControls::IsNativeTaskbarHidden() noexcept {
    return g_taskbar_hidden_by_peek.load(std::memory_order_relaxed);
}

void SystemControls::RestoreNativeTaskbarFailSafe() noexcept {
    if (g_taskbar_hidden_by_peek.exchange(false, std::memory_order_relaxed)) {
        if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr); tray != nullptr) {
            ShowWindow(tray, SW_SHOWNA);
        }
        if (HWND sec = FindWindowW(L"Shell_SecondaryTrayWnd", nullptr); sec != nullptr) {
            ShowWindow(sec, SW_SHOWNA);
        }
        if (g_saved_work_area_valid.load(std::memory_order_relaxed)) {
            RECT restore_rc = g_saved_work_area;
            (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &restore_rc, SPIF_SENDCHANGE);
        }
    }
}

void SystemControls::LockScreen() noexcept { LockWorkStation(); }
void SystemControls::SleepSystem() noexcept { SetSuspendState(FALSE, FALSE, FALSE); }
void SystemControls::RestartSystem() noexcept {
    ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/r /t 0", nullptr, SW_HIDE);
}
void SystemControls::ShutdownSystem() noexcept {
    ShellExecuteW(nullptr, L"open", L"shutdown.exe", L"/s /t 0", nullptr, SW_HIDE);
}
void SystemControls::OpenTaskManager() noexcept {
    ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL);
}
void SystemControls::TriggerScreenSnip() noexcept {
    ShellExecuteW(nullptr, L"open", L"ms-screenclip:", nullptr, nullptr, SW_SHOWNORMAL);
}
void SystemControls::OpenNativeWifiFlyout() noexcept {
    ShellExecuteW(nullptr, L"open", L"ms-availablenetworks:", nullptr, nullptr, SW_SHOWNORMAL);
}
void SystemControls::OpenNativeQuickSettings() noexcept { SendWinChord('A'); }
void SystemControls::OpenNativeNotifications() noexcept { SendWinChord('N'); }

std::vector<core::DockPinnedApp> SystemControls::DiscoverWindowsPinnedTaskbarApps() {
    std::vector<core::DockPinnedApp> out;
    PWSTR raw_roaming = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &raw_roaming)) || raw_roaming == nullptr) {
        return out;
    }
    UniqueCoTaskMem<wchar_t> guard(raw_roaming);
    const std::filesystem::path dir =
        std::filesystem::path(raw_roaming) / L"Microsoft" / L"Internet Explorer" / L"Quick Launch" / L"User Pinned" / L"TaskBar";
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) {
        return out;
    }

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const auto ext = entry.path().extension().wstring();
        if (_wcsicmp(ext.c_str(), L".lnk") != 0) continue;

        const std::wstring lnk_w = entry.path().wstring();
        std::wstring label_w = entry.path().stem().wstring();
        std::wstring target_w;

        ComPtr<IShellLinkW> link;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) && link) {
            ComPtr<IPersistFile> pf;
            if (SUCCEEDED(link.As(&pf)) && pf && SUCCEEDED(pf->Load(lnk_w.c_str(), STGM_READ))) {
                wchar_t tbuf[MAX_PATH * 2]{};
                if (SUCCEEDED(link->GetPath(tbuf, static_cast<int>(std::size(tbuf)), nullptr, 0)) && tbuf[0] != L'\0') {
                    target_w = tbuf;
                }
            }
        }

        std::string key;
        if (!target_w.empty()) {
            key = core::DockPinStore::NormalizePathKey(WideToUtf8(std::filesystem::path(target_w).stem().wstring()));
        } else {
            key = core::DockPinStore::NormalizePathKey(WideToUtf8(label_w));
        }

        core::DockPinnedApp pin{};
        pin.key_lower = std::move(key);
        pin.label_utf8 = WideToUtf8(label_w);
        pin.launch_path_utf8 = WideToUtf8(lnk_w);
        out.push_back(std::move(pin));
        if (out.size() >= 10) break;
    }
    return out;
}

std::string SystemControls::GetAppDataFileUtf8(std::string_view filename) {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path dir = std::filesystem::path(raw) / L"PeekDeck";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return WideToUtf8((dir / Utf8ToWide(filename)).wstring());
    }
    return std::string(filename);
}

} // namespace peek::platform
