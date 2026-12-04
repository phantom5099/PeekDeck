#include "platform/system_controls.hpp"

#include "platform/desktop_host.hpp"
#include "platform/encoding.hpp"
#include "platform/win32_raii.hpp"

#include <audiopolicy.h>
#include <dwmapi.h>
#include <endpointvolume.h>
#include <highlevelmonitorconfigurationapi.h>
#include <imm.h>
#include <knownfolders.h>
#include <mmdeviceapi.h>
#include <oleauto.h>
#include <physicalmonitorenumerationapi.h>
#include <powrprof.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <uiautomation.h>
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
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace peek::platform {

namespace {

std::atomic<bool> g_taskbar_hidden_by_peek{false};
std::atomic<bool> g_taskbar_woken_for_overflow{false};
std::atomic<bool> g_taskbar_alpha_cloaked{false};
std::atomic<LONG_PTR> g_saved_tray_exstyle{0};
std::atomic<int> g_overflow_closed_grace_ticks{0};
std::atomic<bool> g_saved_abm_state_valid{false};
std::atomic<bool> g_saved_orig_autohide{false};
std::atomic<bool> g_saved_work_area_valid{false};
RECT g_saved_work_area{};

std::filesystem::path GetTaskbarBackupPath() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path dir = std::filesystem::path(raw) / L"PeekDeck";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir / L"taskbar_autohide.bak";
    }
    return L"taskbar_autohide.bak";
}

std::filesystem::path GetTaskbarWorkAreaBackupPath() {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw)) && raw != nullptr) {
        UniqueCoTaskMem<wchar_t> guard(raw);
        std::filesystem::path dir = std::filesystem::path(raw) / L"PeekDeck";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir / L"taskbar_workarea.bak";
    }
    return L"taskbar_workarea.bak";
}

bool QueryCurrentTaskbarAutoHide(HWND tray) noexcept {
    APPBARDATA abd{};
    abd.cbSize = sizeof(APPBARDATA);
    abd.hWnd = tray;
    const UINT cur = static_cast<UINT>(SHAppBarMessage(ABM_GETSTATE, &abd));
    if ((cur & static_cast<UINT>(ABS_AUTOHIDE)) != 0U) {
        return true;
    }
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StuckRects3",
            0,
            KEY_READ,
            &hkey) == ERROR_SUCCESS &&
        hkey != nullptr) {
        BYTE data[128]{};
        DWORD dtype = 0;
        DWORD dsize = sizeof(data);
        const LONG rc = RegQueryValueExW(hkey, L"Settings", nullptr, &dtype, data, &dsize);
        RegCloseKey(hkey);
        if (rc == ERROR_SUCCESS && dtype == REG_BINARY && dsize > 8) {
            return (data[8] & 0x01U) != 0U;
        }
    }
    return false;
}

void ApplyTaskbarAutoHideStateRaw(HWND tray, bool enable_autohide) noexcept {
    APPBARDATA abd{};
    abd.cbSize = sizeof(APPBARDATA);
    abd.hWnd = tray != nullptr ? tray : FindWindowW(L"Shell_TrayWnd", nullptr);
    // CRITICAL ON WINDOWS 11: Docked non-auto-hide state is ABS_ALWAYSONTOP (0x02), NOT 0x00!
    // Passing 0x00 fails to clear auto-hide in Windows 11 Explorer / StuckRects3.
    abd.lParam = static_cast<LPARAM>(
        enable_autohide
            ? (ABS_AUTOHIDE | ABS_ALWAYSONTOP)
            : ABS_ALWAYSONTOP);
    (void)SHAppBarMessage(ABM_SETSTATE, &abd);
}

void SyncStuckRects3AutoHideBit(bool enable_autohide) noexcept {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StuckRects3",
            0,
            KEY_READ | KEY_WRITE,
            &hkey) != ERROR_SUCCESS ||
        hkey == nullptr) {
        return;
    }
    BYTE data[256]{};
    DWORD dtype = 0;
    DWORD dsize = sizeof(data);
    if (RegQueryValueExW(hkey, L"Settings", nullptr, &dtype, data, &dsize) == ERROR_SUCCESS &&
        dtype == REG_BINARY && dsize >= 16 && data[0] >= 0x28U) {
        const BYTE target = enable_autohide
            ? static_cast<BYTE>((data[8] | 0x01U) | 0x02U)
            : static_cast<BYTE>((data[8] & ~0x01U) | 0x02U);
        if (data[8] != target) {
            data[8] = target;
            (void)RegSetValueExW(hkey, L"Settings", 0, REG_BINARY, data, dsize);
        }
    }
    RegCloseKey(hkey);
}

void ShowOrHideAllSecondaryTaskbars(int cmd_show) noexcept {
    HWND sec = nullptr;
    while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        ShowWindow(sec, cmd_show);
    }
}

RECT ComputeDefaultDockedWorkArea(HWND tray, const RECT& full_mon_rc) noexcept {
    RECT work = full_mon_rc;
    int tb_h = 0;
    if (tray != nullptr && IsWindow(tray)) {
        RECT tr{};
        if (GetWindowRect(tray, &tr)) {
            const int h = tr.bottom - tr.top;
            const int w = tr.right - tr.left;
            if (w >= (full_mon_rc.right - full_mon_rc.left) / 2 && h >= 24 && h <= 160) {
                tb_h = h;
            }
        }
    }
    if (tb_h <= 0) {
        const UINT dpi = (tray != nullptr && IsWindow(tray)) ? GetDpiForWindow(tray) : 96U;
        tb_h = std::max(40, MulDiv(48, static_cast<int>(dpi > 0 ? dpi : 96U), 96));
    }
    work.bottom = std::max(work.top + 200L, work.bottom - static_cast<LONG>(tb_h));
    return work;
}

void CloakTaskbarInvisible(HWND tray) noexcept {
    if (tray == nullptr || !IsWindow(tray)) return;
    if (!g_taskbar_alpha_cloaked.exchange(true, std::memory_order_relaxed)) {
        const LONG_PTR orig = GetWindowLongPtrW(tray, GWL_EXSTYLE);
        g_saved_tray_exstyle.store(orig, std::memory_order_relaxed);
        SetWindowLongPtrW(tray, GWL_EXSTYLE, orig | WS_EX_LAYERED | WS_EX_TRANSPARENT);
    }
    SetLayeredWindowAttributes(tray, 0, 0, LWA_ALPHA);
}

void HealAndUncloakTaskbar(HWND tray) noexcept {
    if (tray == nullptr || !IsWindow(tray)) return;
    LONG_PTR target_ex = GetWindowLongPtrW(tray, GWL_EXSTYLE) & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    if (g_taskbar_alpha_cloaked.exchange(false, std::memory_order_relaxed)) {
        target_ex = g_saved_tray_exstyle.load(std::memory_order_relaxed) & ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    }
    // MSDN requirement: after SetLayeredWindowAttributes(LWA_ALPHA), WS_EX_LAYERED must be
    // cleared and re-applied so Windows 11's DirectComposition XAML taskbar renders again!
    SetWindowLongPtrW(tray, GWL_EXSTYLE, target_ex & ~static_cast<LONG_PTR>(WS_EX_LAYERED));
    if ((target_ex & WS_EX_LAYERED) != 0) {
        SetWindowLongPtrW(tray, GWL_EXSTYLE, target_ex);
    }
    SetWindowPos(
        tray,
        HWND_TOPMOST,
        0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    RedrawWindow(tray, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
}

void UncloakTaskbar(HWND tray) noexcept {
    if (!g_taskbar_alpha_cloaked.load(std::memory_order_relaxed)) {
        return;
    }
    HealAndUncloakTaskbar(tray);
}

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

void FitMaximizedWindowsToWorkArea(const RECT& target_work_rc) noexcept {
    struct Ctx {
        RECT target_rc;
        DWORD self_pid;
        HMONITOR primary_mon;
    } ctx{target_work_rc, GetCurrentProcessId(), MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)};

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
            const int delta_bottom = c->target_rc.bottom - vis_rc.bottom;
            if (std::abs(delta_bottom) >= 12 && std::abs(delta_bottom) <= 160) {
                SetWindowPos(
                    hwnd,
                    nullptr,
                    win_rc.left,
                    win_rc.top,
                    win_rc.right - win_rc.left,
                    std::max<int>(120, (win_rc.bottom - win_rc.top) + delta_bottom),
                    SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
}

void SystemControls::SetNativeTaskbarHidden(bool hidden) noexcept {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);

    if (hidden) {
        const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
        RECT full_rc{mon.x, mon.y, mon.x + mon.width, mon.y + mon.height};

        if (!g_saved_abm_state_valid.load(std::memory_order_relaxed)) {
            bool orig_autohide = QueryCurrentTaskbarAutoHide(tray);
            RECT orig_wa{};
            if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &orig_wa, 0) && orig_wa.bottom < full_rc.bottom - 8) {
                g_saved_work_area = orig_wa;
            } else {
                g_saved_work_area = ComputeDefaultDockedWorkArea(tray, full_rc);
            }

            const std::filesystem::path bak = GetTaskbarBackupPath();
            std::error_code ec;
            if (std::filesystem::exists(bak, ec)) {
                std::ifstream in(bak, std::ios::in);
                UINT persisted_flag = 0;
                if (in >> persisted_flag) {
                    orig_autohide = (persisted_flag & static_cast<UINT>(ABS_AUTOHIDE)) != 0U;
                    RECT persisted_rc{};
                    if ((in >> persisted_rc.left >> persisted_rc.top >> persisted_rc.right >> persisted_rc.bottom) &&
                        persisted_rc.right > persisted_rc.left && persisted_rc.bottom > persisted_rc.top) {
                        g_saved_work_area = persisted_rc;
                    }
                }
            } else {
                std::ofstream out(bak, std::ios::out | std::ios::trunc);
                if (out) {
                    out << (orig_autohide ? 1U : 0U) << ' '
                        << g_saved_work_area.left << ' ' << g_saved_work_area.top << ' '
                        << g_saved_work_area.right << ' ' << g_saved_work_area.bottom << '\n';
                }
            }

            g_saved_orig_autohide.store(orig_autohide, std::memory_order_relaxed);
            g_saved_work_area_valid.store(true, std::memory_order_relaxed);
            g_saved_abm_state_valid.store(true, std::memory_order_relaxed);
        }

        // Step 1: Enable native AppBar auto-hide (ABS_AUTOHIDE | ABS_ALWAYSONTOP) while PeekDeck runs!
        // This ensures Windows 11 Explorer treats Shell_TrayWnd as a floating overlay so native XAML
        // flyouts (TopLevelWindowForOverflowXamlIsland, Quick Settings, IME) NEVER shrink SPI_SETWORKAREA
        // or cause a 48px wallpaper strip under maximized windows!
        ApplyTaskbarAutoHideStateRaw(tray, true);
        Sleep(65);

        // Step 2: Hide Shell_TrayWnd & secondary taskbars so touching the screen edge never pops them up.
        if (tray != nullptr) ShowWindow(tray, SW_HIDE);
        ShowOrHideAllSecondaryTaskbars(SW_HIDE);

        (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
        FitMaximizedWindowsToWorkArea(full_rc);
        g_taskbar_hidden_by_peek.store(true, std::memory_order_relaxed);
    } else {
        RestoreNativeTaskbarFailSafe();
    }
}

HWND FindVisibleNativeOverflowWindow() noexcept {
    if (HWND h = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
        h != nullptr && IsWindowVisible(h)) {
        return h;
    }
    if (HWND h = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
        h != nullptr && IsWindowVisible(h)) {
        return h;
    }
    return nullptr;
}

bool InvokeElementAction(IUIAutomationElement* elem) noexcept {
    if (elem == nullptr) return false;

    ComPtr<IUnknown> raw;
    if (SUCCEEDED(elem->GetCurrentPattern(UIA_InvokePatternId, &raw)) && raw) {
        ComPtr<IUIAutomationInvokePattern> invoke;
        if (SUCCEEDED(raw.As(&invoke)) && invoke && SUCCEEDED(invoke->Invoke())) {
            return true;
        }
    }
    raw.Reset();
    if (SUCCEEDED(elem->GetCurrentPattern(UIA_TogglePatternId, &raw)) && raw) {
        ComPtr<IUIAutomationTogglePattern> toggle;
        if (SUCCEEDED(raw.As(&toggle)) && toggle && SUCCEEDED(toggle->Toggle())) {
            return true;
        }
    }
    raw.Reset();
    if (SUCCEEDED(elem->GetCurrentPattern(UIA_ExpandCollapsePatternId, &raw)) && raw) {
        ComPtr<IUIAutomationExpandCollapsePattern> exp;
        if (SUCCEEDED(raw.As(&exp)) && exp && SUCCEEDED(exp->Expand())) {
            return true;
        }
    }
    return false;
}

bool InvokeWin11TrayChevronViaUIA(HWND tray_hwnd) noexcept {
    if (tray_hwnd == nullptr || !IsWindow(tray_hwnd)) return false;

    ComPtr<IUIAutomation> uia;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&uia))) || !uia) {
        return false;
    }
    ComPtr<IUIAutomationElement> root;
    if (FAILED(uia->ElementFromHandle(tray_hwnd, &root)) || !root) {
        return false;
    }

    auto find_by_prop = [&](PROPERTYID prop_id, const wchar_t* value) -> ComPtr<IUIAutomationElement> {
        VARIANT v{};
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(value);
        ComPtr<IUIAutomationCondition> cond;
        ComPtr<IUIAutomationElement> found;
        if (v.bstrVal != nullptr && SUCCEEDED(uia->CreatePropertyCondition(prop_id, v, &cond)) && cond) {
            (void)root->FindFirst(TreeScope_Descendants, cond.Get(), &found);
        }
        VariantClear(&v);
        return found;
    };

    // 1. Windows 11 22H2-25H2 XAML taskbar hidden-icons chevron
    if (auto btn = find_by_prop(UIA_AutomationIdPropertyId, L"SystemTray.ShowHiddenIconsButton"); btn) {
        if (InvokeElementAction(btn.Get())) return true;
    }
    // 2. Alternate Win11 XAML class name
    if (auto btn = find_by_prop(UIA_ClassNamePropertyId, L"SystemTray.ChevronIconView"); btn) {
        if (InvokeElementAction(btn.Get())) return true;
    }
    // 3. Localized button name search inside Shell_TrayWnd (CN / EN)
    VARIANT v_btn{};
    VariantInit(&v_btn);
    v_btn.vt = VT_I4;
    v_btn.lVal = UIA_ButtonControlTypeId;
    ComPtr<IUIAutomationCondition> btn_cond;
    ComPtr<IUIAutomationElementArray> buttons;
    if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, v_btn, &btn_cond)) && btn_cond &&
        SUCCEEDED(root->FindAll(TreeScope_Descendants, btn_cond.Get(), &buttons)) && buttons) {
        int count = 0;
        (void)buttons->get_Length(&count);
        for (int i = 0; i < count; ++i) {
            ComPtr<IUIAutomationElement> el;
            if (FAILED(buttons->GetElement(i, &el)) || !el) continue;
            BSTR bname = nullptr;
            if (SUCCEEDED(el->get_CurrentName(&bname)) && bname != nullptr) {
                std::wstring nm(bname);
                SysFreeString(bname);
                if (nm.find(L"隐藏的图标") != std::wstring::npos ||
                    nm.find(L"hidden icons") != std::wstring::npos ||
                    nm.find(L"Hidden Icons") != std::wstring::npos ||
                    nm.find(L"Notification Chevron") != std::wstring::npos) {
                    if (InvokeElementAction(el.Get())) {
                        VariantClear(&v_btn);
                        return true;
                    }
                }
            }
        }
    }
    VariantClear(&v_btn);
    return false;
}

bool IsSystemOrNonTrayExe(const std::wstring& exe_path_lower) noexcept {
    if (exe_path_lower.empty()) return true;
    if (exe_path_lower.find(L"\\windows\\system32\\") != std::wstring::npos ||
        exe_path_lower.find(L"\\windows\\syswow64\\") != std::wstring::npos ||
        exe_path_lower.find(L"\\windows\\systemapps\\") != std::wstring::npos ||
        exe_path_lower.find(L"\\windows\\immersivecontrolpanel\\") != std::wstring::npos) {
        return true;
    }
    static constexpr const wchar_t* kSkipNames[] = {
        L"\\explorer.exe",
        L"\\peekdeck.exe",
        L"\\textinputhost.exe",
        L"\\searchhost.exe",
        L"\\shellexperiencehost.exe",
        L"\\startmenuexperiencehost.exe",
        L"\\applicationframehost.exe",
        L"\\runtimebroker.exe",
        L"\\widgets.exe",
        L"\\widgetservice.exe",
        L"\\lockapp.exe",
        L"\\ctfmon.exe",
        L"\\conhost.exe",
        L"\\dllhost.exe",
        L"\\backgroundtaskhost.exe",
        L"\\msedgewebview2.exe",
        L"\\crashpad_handler.exe",
        L"\\wechatappex.exe",
        L"\\wechatplayer.exe",
        L"\\wechatbrowser.exe",
        L"\\qqsclauncher.exe",
        L"\\elevation_service.exe",
        L"\\nvcontainer.exe",
        L"\\nvdisplay.container.exe",
        L"\\rtkauduservice64.exe",
        L"\\igfxem.exe",
        L"\\igfxtray.exe",
        L"\\phoneexperiencehost.exe",
    };
    for (const wchar_t* s : kSkipNames) {
        if (exe_path_lower.ends_with(s)) return true;
    }
    return false;
}

std::wstring QueryExeFriendlyName(const std::wstring& exe_path) {
    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW(exe_path.c_str(), &dummy);
    if (size == 0) return {};

    std::vector<std::byte> buf(size);
    if (!GetFileVersionInfoW(exe_path.c_str(), 0, size, buf.data())) {
        return {};
    }

    struct LangCodePage {
        WORD lang;
        WORD code_page;
    };
    LangCodePage* trans = nullptr;
    UINT trans_len = 0;
    if (!VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&trans), &trans_len) ||
        trans == nullptr || trans_len < sizeof(LangCodePage)) {
        return {};
    }

    const std::wstring prefix = std::format(L"\\StringFileInfo\\{:04x}{:04x}\\", trans[0].lang, trans[0].code_page);
    for (const wchar_t* key : {L"ProductName", L"FileDescription"}) {
        const std::wstring query = prefix + key;
        wchar_t* val = nullptr;
        UINT val_len = 0;
        if (VerQueryValueW(buf.data(), query.c_str(), reinterpret_cast<LPVOID*>(&val), &val_len) &&
            val != nullptr && val_len > 1) {
            std::wstring s(val);
            while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'\n')) {
                s.pop_back();
            }
            if (!s.empty() && s.size() <= 40) {
                return s;
            }
        }
    }
    return {};
}

std::wstring LowerWide(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& c : out) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    return out;
}

std::wstring QueryProcessExePath(DWORD pid) {
    UniqueHandle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) return {};
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(buf));
    if (QueryFullProcessImageNameW(proc.get(), 0, buf, &len) && len > 0) {
        return std::wstring(buf, len);
    }
    return {};
}

void SystemControls::MaintainHiddenTaskbarWorkArea() noexcept {
    if (!g_taskbar_hidden_by_peek.load(std::memory_order_relaxed)) {
        return;
    }
    if (g_taskbar_woken_for_overflow.load(std::memory_order_relaxed) || IsNativeTrayOverflowOpen()) {
        return;
    }
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (tray != nullptr && IsWindowVisible(tray)) {
        ShowWindow(tray, SW_HIDE);
    }
    ShowOrHideAllSecondaryTaskbars(SW_HIDE);

    const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
    RECT full_rc{mon.x, mon.y, mon.x + mon.width, mon.y + mon.height};
    RECT cur_rc{};
    if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &cur_rc, 0) && cur_rc.bottom < full_rc.bottom) {
        if (cur_rc.bottom < full_rc.bottom - 8) {
            ApplyTaskbarAutoHideStateRaw(tray, true);
        }
        (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
        FitMaximizedWindowsToWorkArea(full_rc);
    }
}

void SystemControls::SyncHiddenTaskbarAfterOverflow() noexcept {
    if (!g_taskbar_woken_for_overflow.load(std::memory_order_relaxed)) {
        return;
    }
    // Keep Shell_TrayWnd awake while either the native overflow panel OR a tray app's right-click menu is open.
    if (IsNativeTrayOverflowOpen()) {
        g_overflow_closed_grace_ticks.store(0, std::memory_order_relaxed);
        return;
    }
    if (HWND fg = GetForegroundWindow(); fg != nullptr) {
        wchar_t cls[64]{};
        if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) > 0) {
            if (wcscmp(cls, L"#32768") == 0 ||
                wcscmp(cls, L"Shell_TrayWnd") == 0 ||
                wcsstr(cls, L"Menu") != nullptr) {
                g_overflow_closed_grace_ticks.store(0, std::memory_order_relaxed);
                return;
            }
        }
    }
    const int ticks = g_overflow_closed_grace_ticks.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ticks < 4) { // ~320ms grace after closing overflow / clicking a tray app
        return;
    }
    g_taskbar_woken_for_overflow.store(false, std::memory_order_relaxed);
    g_overflow_closed_grace_ticks.store(0, std::memory_order_relaxed);
    if (g_taskbar_hidden_by_peek.load(std::memory_order_relaxed)) {
        if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr); tray != nullptr) {
            ShowWindow(tray, SW_HIDE);
            UncloakTaskbar(tray);
        }
        if (HWND sec = FindWindowW(L"Shell_SecondaryTrayWnd", nullptr); sec != nullptr) {
            ShowWindow(sec, SW_HIDE);
        }
        const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
        RECT full_rc{mon.x, mon.y, mon.x + mon.width, mon.y + mon.height};
        (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
    } else if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr); tray != nullptr) {
        UncloakTaskbar(tray);
    }
}

bool SystemControls::IsNativeTrayOverflowOpen() noexcept {
    return FindVisibleNativeOverflowWindow() != nullptr;
}

bool SystemControls::ToggleNativeTrayOverflow() noexcept {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (tray == nullptr) {
        return false;
    }

    // If native overflow is already open, close it cleanly and re-hide Shell_TrayWnd!
    if (HWND open_ov = FindVisibleNativeOverflowWindow(); open_ov != nullptr) {
        if (!InvokeWin11TrayChevronViaUIA(tray)) {
            PostMessageW(open_ov, WM_KEYDOWN, VK_ESCAPE, 0);
            PostMessageW(open_ov, WM_KEYUP, VK_ESCAPE, 0);
        }
        g_overflow_closed_grace_ticks.store(4, std::memory_order_relaxed);
        SyncHiddenTaskbarAfterOverflow();
        return true;
    }

    // Cloak Shell_TrayWnd to alpha=0 + WS_EX_TRANSPARENT BEFORE waking it, so Windows 11 spawns
    // the 100% genuine native TopLevelWindowForOverflowXamlIsland (real 16px icons + real WeChat/QQ
    // right-click menus!) with ZERO visible native bottom taskbar!
    const bool was_hidden = g_taskbar_hidden_by_peek.load(std::memory_order_relaxed);
    if (was_hidden) {
        CloakTaskbarInvisible(tray);
        g_taskbar_woken_for_overflow.store(true, std::memory_order_relaxed);
        g_overflow_closed_grace_ticks.store(0, std::memory_order_relaxed);
        ShowWindow(tray, SW_SHOWNA);
        Sleep(35);
    }

    bool invoked = InvokeWin11TrayChevronViaUIA(tray);
    if (!invoked) {
        SendWinChord('B');
        Sleep(85);
        INPUT sp[2]{};
        sp[0].type = INPUT_KEYBOARD;
        sp[0].ki.wVk = VK_SPACE;
        sp[1].type = INPUT_KEYBOARD;
        sp[1].ki.wVk = VK_SPACE;
        sp[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, sp, sizeof(INPUT));
    }

    for (int i = 0; i < 9; ++i) {
        Sleep(20);
        if (HWND ov = FindVisibleNativeOverflowWindow(); ov != nullptr) {
            SetWindowPos(ov, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            SetForegroundWindow(ov);
            return true;
        }
    }

    // Overflow did not appear (e.g., user has zero icons in overflow) -> clean up immediately
    if (was_hidden) {
        g_taskbar_woken_for_overflow.store(false, std::memory_order_relaxed);
        ShowWindow(tray, SW_HIDE);
        UncloakTaskbar(tray);
        const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
        RECT full_rc{mon.x, mon.y, mon.x + mon.width, mon.y + mon.height};
        (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
    }
    return false;
}

std::vector<BackgroundTrayApp> SystemControls::QueryBackgroundTrayApps() {
    struct ProcInfo {
        DWORD pid{0};
        HWND best_hwnd{nullptr};
        std::wstring exe_path;
        std::wstring title;
        bool has_visible_window{false};
    };

    struct EnumCtx {
        DWORD self_pid;
        std::unordered_map<std::wstring, ProcInfo> by_exe;
    } ctx{GetCurrentProcessId(), {}};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || pid == c->self_pid) return TRUE;

            const std::wstring exe = QueryProcessExePath(pid);
            const std::wstring key = LowerWide(exe);
            if (IsSystemOrNonTrayExe(key)) return TRUE;

            const bool vis = IsWindowVisible(hwnd) != FALSE && !IsIconic(hwnd);
            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            const bool is_tool = (ex & WS_EX_TOOLWINDOW) != 0;
            const bool has_owner = GetWindow(hwnd, GW_OWNER) != nullptr;
            const bool substantial_vis = vis && !is_tool && !has_owner;

            wchar_t title_buf[256]{};
            const int tlen = GetWindowTextW(hwnd, title_buf, static_cast<int>(std::size(title_buf)));
            std::wstring title = tlen > 0 ? std::wstring(title_buf, static_cast<std::size_t>(tlen)) : L"";

            auto& info = c->by_exe[key];
            if (info.pid == 0) {
                info.pid = pid;
                info.exe_path = exe;
            }
            if (substantial_vis) {
                info.has_visible_window = true;
                if (info.best_hwnd == nullptr || !title.empty()) {
                    info.best_hwnd = hwnd;
                    if (!title.empty()) info.title = title;
                }
            } else if (!info.has_visible_window) {
                if (info.best_hwnd == nullptr || (!title.empty() && info.title.empty())) {
                    info.best_hwnd = hwnd;
                    if (!title.empty()) info.title = title;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    std::vector<BackgroundTrayApp> out;
    out.reserve(ctx.by_exe.size());
    for (auto& [key, info] : ctx.by_exe) {
        BackgroundTrayApp app{};
        app.pid = info.pid;
        app.hwnd = info.best_hwnd;
        app.exe_path_utf8 = WideToUtf8(info.exe_path);
        app.is_background_only = !info.has_visible_window;

        std::wstring friendly = QueryExeFriendlyName(info.exe_path);
        std::wstring stem = std::filesystem::path(info.exe_path).stem().wstring();
        app.name_utf8 = WideToUtf8(!friendly.empty() ? friendly : (!stem.empty() ? stem : info.title));
        out.push_back(std::move(app));
    }

    // Sort background-only (tray-resident) apps first, then alphabetically
    std::sort(out.begin(), out.end(), [](const BackgroundTrayApp& a, const BackgroundTrayApp& b) {
        if (a.is_background_only != b.is_background_only) {
            return a.is_background_only > b.is_background_only;
        }
        return a.name_utf8 < b.name_utf8;
    });
    if (out.size() > 16) {
        out.resize(16);
    }
    return out;
}

void SystemControls::WakeBackgroundApp(const BackgroundTrayApp& app) noexcept {
    // 1. If it already has a visible or minimized main window, restore & activate it directly
    if (app.hwnd != nullptr && IsWindow(app.hwnd) && !app.is_background_only) {
        if (IsIconic(app.hwnd)) {
            ShowWindow(app.hwnd, SW_RESTORE);
        } else {
            ShowWindow(app.hwnd, SW_SHOW);
        }
        SetForegroundWindow(app.hwnd);
        return;
    }
    // 2. For tray-resident single-instance apps (WeChat, QQ, Clash, Steam, etc.), re-executing their
    //    .exe triggers their built-in single-instance IPC to pop their main window cleanly!
    if (!app.exe_path_utf8.empty()) {
        const std::wstring wexe = Utf8ToWide(app.exe_path_utf8);
        ShellExecuteW(nullptr, L"open", wexe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    if (app.hwnd != nullptr && IsWindow(app.hwnd)) {
        ShowWindow(app.hwnd, SW_SHOW);
        ShowWindow(app.hwnd, SW_RESTORE);
        SetForegroundWindow(app.hwnd);
    }
}

void SystemControls::CloseBackgroundApp(const BackgroundTrayApp& app, bool force_terminate) noexcept {
    if (app.pid == 0 && app.exe_path_utf8.empty()) return;
    const std::wstring target_exe_lower = LowerWide(Utf8ToWide(app.exe_path_utf8));

    if (!force_terminate) {
        // First try graceful WM_CLOSE to all windows owned by this process / exe
        struct CloseCtx {
            DWORD pid;
            std::wstring exe_lower;
        } ctx{app.pid, target_exe_lower};
        EnumWindows(
            [](HWND hwnd, LPARAM lp) -> BOOL {
                const auto* c = reinterpret_cast<const CloseCtx*>(lp);
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (pid == c->pid || (!c->exe_lower.empty() && LowerWide(QueryProcessExePath(pid)) == c->exe_lower)) {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
        return;
    }

    // Force exit: cleanly terminate all processes sharing this app's exact executable (e.g. WeChat/QQ)
    if (!target_exe_lower.empty()) {
        UniqueHandle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
        if (snap && snap.get() != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap.get(), &pe)) {
                do {
                    if (pe.th32ProcessID == GetCurrentProcessId()) continue;
                    if (LowerWide(QueryProcessExePath(pe.th32ProcessID)) == target_exe_lower) {
                        UniqueHandle proc(OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID));
                        if (proc) {
                            TerminateProcess(proc.get(), 0);
                        }
                    }
                } while (Process32NextW(snap.get(), &pe));
            }
            return;
        }
    }
    if (app.pid != 0) {
        UniqueHandle proc(OpenProcess(PROCESS_TERMINATE, FALSE, app.pid));
        if (proc) {
            TerminateProcess(proc.get(), 0);
        }
    }
}

void SystemControls::OpenTaskbarSettings() noexcept {
    ShellExecuteW(nullptr, L"open", L"ms-settings:taskbar", nullptr, nullptr, SW_SHOWNORMAL);
}

bool SystemControls::IsNativeTaskbarHidden() noexcept {
    return g_taskbar_hidden_by_peek.load(std::memory_order_relaxed);
}

void RestoreTaskbarImpl(HWND tray, bool orig_autohide, const RECT* saved_work_rc) noexcept {
    // 1. Uncloak and SHOW Shell_TrayWnd + secondary taskbars FIRST!
    // Windows 11 Explorer ignores ABM_SETSTATE(ABS_ALWAYSONTOP) docking if Shell_TrayWnd is still SW_HIDE!
    if (tray != nullptr && IsWindow(tray)) {
        HealAndUncloakTaskbar(tray);
        ShowWindow(tray, SW_SHOW);
        SetWindowPos(
            tray,
            HWND_TOPMOST,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    ShowOrHideAllSecondaryTaskbars(SW_SHOW);

    // 2. Restore live AppBar state (0x02 = ABS_ALWAYSONTOP when non-auto-hide) + StuckRects3 registry!
    ApplyTaskbarAutoHideStateRaw(tray, orig_autohide);
    SyncStuckRects3AutoHideBit(orig_autohide);
    DWORD_PTR sr_res = 0;
    (void)SendMessageTimeoutW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"TraySettings"),
        SMTO_ABORTIFHUNG,
        120,
        &sr_res);

    if (tray != nullptr && IsWindow(tray)) {
        Sleep(35);
        ShowWindow(tray, SW_SHOW);
        RedrawWindow(tray, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
    }

    // 3. If user's original setting was non-auto-hide, restore docked SPI_SETWORKAREA & maximized windows!
    if (!orig_autohide) {
        const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
        const RECT full_rc{mon.x, mon.y, mon.x + mon.width, mon.y + mon.height};
        RECT restore_rc = (saved_work_rc != nullptr &&
                           saved_work_rc->right > saved_work_rc->left &&
                           saved_work_rc->bottom > saved_work_rc->top)
            ? *saved_work_rc
            : ComputeDefaultDockedWorkArea(tray, full_rc);
        if (restore_rc.bottom < full_rc.bottom) {
            (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &restore_rc, 0);
            (void)SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
            FitMaximizedWindowsToWorkArea(restore_rc);
        }
    }
}

void SystemControls::RestoreNativeTaskbarFailSafe() noexcept {
    g_taskbar_woken_for_overflow.store(false, std::memory_order_relaxed);
    const bool was_hidden = g_taskbar_hidden_by_peek.exchange(false, std::memory_order_relaxed);
    const bool had_saved = g_saved_abm_state_valid.exchange(false, std::memory_order_relaxed);
    if (!was_hidden && !had_saved) {
        return;
    }

    const bool orig_autohide = g_saved_orig_autohide.load(std::memory_order_relaxed);
    const RECT* saved_ptr = g_saved_work_area_valid.load(std::memory_order_relaxed) ? &g_saved_work_area : nullptr;
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);

    RestoreTaskbarImpl(tray, orig_autohide, saved_ptr);

    std::error_code ec;
    std::filesystem::remove(GetTaskbarBackupPath(), ec);
    std::filesystem::remove(GetTaskbarWorkAreaBackupPath(), ec);
}

void SystemControls::RecoverStaleTaskbarOnStartup() noexcept {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (tray == nullptr || !IsWindow(tray)) {
        // Headless / sandbox desktop without Explorer's Shell_TrayWnd: do NOT touch backup files!
        return;
    }
    std::error_code ec;
    const auto ah_bak = GetTaskbarBackupPath();
    const auto wa_bak = GetTaskbarWorkAreaBackupPath();
    const bool has_ah = std::filesystem::exists(ah_bak, ec);
    const bool has_wa = std::filesystem::exists(wa_bak, ec);
    if (!has_ah && !has_wa) {
        return;
    }

    bool orig_autohide = false;
    RECT saved{};
    bool has_saved_rc = false;

    if (has_ah) {
        std::ifstream in(ah_bak, std::ios::in);
        UINT persisted_flag = 0;
        if (in >> persisted_flag) {
            orig_autohide = (persisted_flag & static_cast<UINT>(ABS_AUTOHIDE)) != 0U;
            if ((in >> saved.left >> saved.top >> saved.right >> saved.bottom) &&
                saved.right > saved.left && saved.bottom > saved.top) {
                has_saved_rc = true;
            }
        }
    }
    if (!has_saved_rc && has_wa) {
        std::ifstream in(wa_bak, std::ios::in);
        if ((in >> saved.left >> saved.top >> saved.right >> saved.bottom) &&
            saved.right > saved.left && saved.bottom > saved.top) {
            has_saved_rc = true;
        }
    }

    RestoreTaskbarImpl(tray, orig_autohide, has_saved_rc ? &saved : nullptr);

    std::filesystem::remove(ah_bak, ec);
    std::filesystem::remove(wa_bak, ec);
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
void SystemControls::OpenNativeStartMenu() noexcept {
    Sleep(15);
    const WORD sc = static_cast<WORD>(MapVirtualKeyW(VK_LWIN, MAPVK_VK_TO_VSC));
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_LWIN;
    inputs[0].ki.wScan = sc;
    inputs[0].ki.dwFlags = KEYEVENTF_EXTENDEDKEY;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = VK_LWIN;
    inputs[1].ki.wScan = sc;
    inputs[1].ki.dwFlags = KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));

    for (int i = 0; i < 4; ++i) {
        Sleep(20);
        if (const HWND fg = GetForegroundWindow(); fg != nullptr) {
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            if (pid != 0) {
                const std::wstring exe_l = LowerWide(QueryProcessExePath(pid));
                if (exe_l.ends_with(L"\\startmenuexperiencehost.exe") ||
                    exe_l.ends_with(L"\\searchhost.exe")) {
                    return;
                }
            }
        }
    }
    if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr); tray != nullptr) {
        PostMessageW(tray, WM_SYSCOMMAND, SC_TASKLIST, 0);
    } else if (HWND prog = FindWindowW(L"Progman", nullptr); prog != nullptr) {
        PostMessageW(prog, WM_SYSCOMMAND, SC_TASKLIST, 0);
    }
}
void SystemControls::OpenNativePowerUserMenu() noexcept { SendWinChord('X'); }

namespace {

constexpr WPARAM kImcGetConversionMode = 0x0001;
constexpr WPARAM kImcSetConversionMode = 0x0002;
constexpr WPARAM kImcGetOpenStatus = 0x0005;
constexpr WPARAM kImcSetOpenStatus = 0x0006;

std::atomic<HWND> g_last_external_fg_hwnd{nullptr};
std::atomic<HWND> g_last_external_focus_hwnd{nullptr};

bool IsCloakedWindow(HWND hwnd) noexcept {
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != 0;
    }
    return false;
}

bool IsNativeShellFlyoutHwnd(HWND hwnd) noexcept {
    if (hwnd == nullptr || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsCloakedWindow(hwnd)) {
        return false;
    }
    wchar_t cls[96]{};
    const int clen = GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    const std::wstring cls_l = LowerWide(std::wstring_view(cls, clen > 0 ? static_cast<std::size_t>(clen) : 0));
    if (cls_l == L"controlcenterwindow" ||
        cls_l == L"toplevelwindowforoverflowxamlisland" ||
        cls_l == L"notifyiconoverflowwindow" ||
        cls_l == L"#32768") {
        return true;
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return false;
    }
    const std::wstring exe_l = LowerWide(QueryProcessExePath(pid));
    return exe_l.ends_with(L"\\shellexperiencehost.exe") ||
           exe_l.ends_with(L"\\startmenuexperiencehost.exe") ||
           exe_l.ends_with(L"\\searchhost.exe") ||
           exe_l.ends_with(L"\\screenclippinghost.exe") ||
           exe_l.ends_with(L"\\textinputhost.exe") ||
           exe_l.ends_with(L"\\lockapp.exe");
}

struct NativeTrayImeUiaCache {
    HWND tray_hwnd{nullptr};
    ComPtr<IUIAutomation> uia;
    ComPtr<IUIAutomationElement> ime_btn;
    ComPtr<IUIAutomationElement> lang_btn;
    ComPtr<IUIAutomationCondition> text_cond;
    std::uint64_t last_bind_ms{0};
};

NativeTrayImeUiaCache& GetTrayImeUiaCache() noexcept {
    thread_local NativeTrayImeUiaCache cache{};
    return cache;
}

bool EnsureTrayImeUiaBound(NativeTrayImeUiaCache& c) noexcept {
    const HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (tray == nullptr || !IsWindow(tray)) {
        c.tray_hwnd = nullptr;
        c.ime_btn.Reset();
        c.lang_btn.Reset();
        return false;
    }
    if (c.tray_hwnd == tray && (c.ime_btn != nullptr || c.lang_btn != nullptr)) {
        return true;
    }

    const std::uint64_t now_ms = GetTickCount64();
    if (c.tray_hwnd == tray && now_ms - c.last_bind_ms < 2000ULL) {
        return false;
    }
    c.tray_hwnd = tray;
    c.last_bind_ms = now_ms;
    c.ime_btn.Reset();
    c.lang_btn.Reset();

    if (!c.uia) {
        if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&c.uia))) || !c.uia) {
            return false;
        }
    }
    if (!c.text_cond) {
        VARIANT vt{};
        VariantInit(&vt);
        vt.vt = VT_I4;
        vt.lVal = UIA_TextControlTypeId;
        (void)c.uia->CreatePropertyCondition(UIA_ControlTypePropertyId, vt, &c.text_cond);
        VariantClear(&vt);
    }

    ComPtr<IUIAutomationElement> root;
    if (FAILED(c.uia->ElementFromHandle(tray, &root)) || !root) {
        return false;
    }

    auto find_prop = [&](PROPERTYID pid, const wchar_t* val) -> ComPtr<IUIAutomationElement> {
        VARIANT v{};
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(val);
        ComPtr<IUIAutomationCondition> cond;
        ComPtr<IUIAutomationElement> found;
        if (v.bstrVal != nullptr && SUCCEEDED(c.uia->CreatePropertyCondition(pid, v, &cond)) && cond) {
            (void)root->FindFirst(TreeScope_Descendants, cond.Get(), &found);
        }
        VariantClear(&v);
        return found;
    };

    c.ime_btn = find_prop(UIA_AutomationIdPropertyId, L"SystemTray.IMEButton");
    if (!c.ime_btn) {
        c.ime_btn = find_prop(UIA_ClassNamePropertyId, L"SystemTray.IMEButton");
    }
    c.lang_btn = find_prop(UIA_AutomationIdPropertyId, L"SystemTray.InputIndicatorButton");
    if (!c.lang_btn) {
        c.lang_btn = find_prop(UIA_ClassNamePropertyId, L"SystemTray.InputIndicatorButton");
    }
    return c.ime_btn != nullptr || c.lang_btn != nullptr;
}

bool ReadElementNameSafe(ComPtr<IUIAutomationElement>& el, std::wstring& out_name) noexcept {
    out_name.clear();
    if (!el) return false;
    BSTR bstr = nullptr;
    const HRESULT hr = el->get_CurrentName(&bstr);
    if (FAILED(hr)) {
        el.Reset();
        return false;
    }
    if (bstr != nullptr) {
        out_name.assign(bstr, SysStringLen(bstr));
        SysFreeString(bstr);
    }
    return true;
}

bool IsPrintableShortBadge(std::wstring_view s) noexcept {
    if (s.empty() || s.size() > 6) return false;
    for (wchar_t ch : s) {
        if (ch < 0x20 || (ch >= 0xE000 && ch <= 0xF8FF) || ch == 0xFFFD) {
            return false;
        }
    }
    return true;
}

std::vector<std::wstring> ReadElementTextBlocks(IUIAutomationElement* el, IUIAutomationCondition* text_cond) {
    std::vector<std::wstring> out;
    if (el == nullptr || text_cond == nullptr) return out;
    ComPtr<IUIAutomationElementArray> arr;
    if (FAILED(el->FindAll(TreeScope_Descendants, text_cond, &arr)) || !arr) {
        return out;
    }
    int count = 0;
    (void)arr->get_Length(&count);
    for (int i = 0; i < count && out.size() < 2; ++i) {
        ComPtr<IUIAutomationElement> child;
        if (FAILED(arr->GetElement(i, &child)) || !child) continue;
        BSTR bstr = nullptr;
        if (SUCCEEDED(child->get_CurrentName(&bstr)) && bstr != nullptr) {
            std::wstring txt(bstr, SysStringLen(bstr));
            SysFreeString(bstr);
            while (!txt.empty() && (txt.front() == L' ' || txt.front() == L'\t' || txt.front() == L'\r' || txt.front() == L'\n')) {
                txt.erase(txt.begin());
            }
            while (!txt.empty() && (txt.back() == L' ' || txt.back() == L'\t' || txt.back() == L'\r' || txt.back() == L'\n')) {
                txt.pop_back();
            }
            if (IsPrintableShortBadge(txt)) {
                if (out.empty() || out.back() != txt) {
                    out.push_back(std::move(txt));
                }
            }
        }
    }
    return out;
}

std::atomic<bool> g_last_cn_native{true};
std::atomic<int> g_last_jp_mode{1}; // 0=A, 1=あ, 2=カ, 3=ｶ
std::atomic<bool> g_last_kr_native{true};

HWND ResolveActiveInputTargetWindow(DWORD ignore_pid, HWND& out_focus_hwnd, DWORD& out_tid) noexcept {
    HWND fg = GetForegroundWindow();
    if (fg != nullptr && IsWindow(fg)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        wchar_t cls[64]{};
        GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
        const std::wstring cls_l = LowerWide(cls);
        if (pid != 0 && pid != ignore_pid &&
            !IsNativeShellFlyoutHwnd(fg) &&
            cls_l != L"shell_traywnd" &&
            cls_l != L"shell_secondarytraywnd" &&
            cls_l != L"progman" && cls_l != L"workerw") {
            g_last_external_fg_hwnd.store(fg, std::memory_order_relaxed);

            HWND best_focus = nullptr;
            GUITHREADINFO gti_sys{};
            gti_sys.cbSize = sizeof(gti_sys);
            if (GetGUIThreadInfo(0, &gti_sys) && gti_sys.hwndFocus != nullptr && IsWindow(gti_sys.hwndFocus)) {
                DWORD fpid = 0;
                GetWindowThreadProcessId(gti_sys.hwndFocus, &fpid);
                if (fpid != 0 && fpid != ignore_pid) {
                    best_focus = gti_sys.hwndFocus;
                }
            }
            if (best_focus == nullptr) {
                HWND root_probe = fg;
                wchar_t rcls[64]{};
                GetClassNameW(root_probe, rcls, static_cast<int>(std::size(rcls)));
                if (_wcsicmp(rcls, L"ApplicationFrameWindow") == 0) {
                    if (HWND core_w = FindWindowExW(root_probe, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
                        core_w != nullptr && IsWindowVisible(core_w)) {
                        root_probe = core_w;
                    }
                }
                const DWORD rtid = GetWindowThreadProcessId(root_probe, nullptr);
                GUITHREADINFO gti{};
                gti.cbSize = sizeof(gti);
                if (rtid != 0 && GetGUIThreadInfo(rtid, &gti) && gti.hwndFocus != nullptr && IsWindow(gti.hwndFocus)) {
                    best_focus = gti.hwndFocus;
                } else {
                    best_focus = root_probe;
                }
            }
            g_last_external_focus_hwnd.store(best_focus, std::memory_order_relaxed);
        }
    }

    HWND root = g_last_external_fg_hwnd.load(std::memory_order_relaxed);
    if (root != nullptr && !IsWindow(root)) {
        root = nullptr;
    }
    if (root == nullptr && fg != nullptr && IsWindow(fg)) {
        root = fg;
    }

    HWND focus = g_last_external_focus_hwnd.load(std::memory_order_relaxed);
    if (focus != nullptr && !IsWindow(focus)) {
        focus = nullptr;
    }
    if (focus == nullptr) {
        focus = root;
    }

    out_focus_hwnd = focus;
    out_tid = focus != nullptr
        ? GetWindowThreadProcessId(focus, nullptr)
        : (root != nullptr ? GetWindowThreadProcessId(root, nullptr) : 0);
    return root;
}

} // namespace

bool SystemControls::IsNativeShellFlyoutOpen() noexcept {
    if (IsNativeShellFlyoutHwnd(GetForegroundWindow())) {
        return true;
    }
    if (HWND cc = FindWindowW(L"ControlCenterWindow", nullptr);
        cc != nullptr && IsWindowVisible(cc) && !IsCloakedWindow(cc)) {
        return true;
    }
    if (FindVisibleNativeOverflowWindow() != nullptr) {
        return true;
    }
    return false;
}

void SystemControls::DismissNativeShellFlyouts() noexcept {
    if (FindVisibleNativeOverflowWindow() != nullptr) {
        (void)ToggleNativeTrayOverflow();
    }
    const HWND fg = GetForegroundWindow();
    if (IsNativeShellFlyoutHwnd(fg)) {
        SendMediaKey(VK_ESCAPE);
        for (int i = 0; i < 10; ++i) {
            Sleep(12);
            if (!IsNativeShellFlyoutOpen()) {
                break;
            }
        }
    }
    if (HWND cc = FindWindowW(L"ControlCenterWindow", nullptr);
        cc != nullptr && IsWindowVisible(cc) && !IsCloakedWindow(cc)) {
        HWND target = FindWindowExW(cc, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
        if (target == nullptr) target = cc;
        PostMessageW(target, WM_KEYDOWN, VK_ESCAPE, 0);
        PostMessageW(target, WM_KEYUP, VK_ESCAPE, 0);
        PostMessageW(cc, WM_ACTIVATE, WA_INACTIVE, 0);
    }
}

InputMethodSnapshot SystemControls::QueryActiveInputMethod(DWORD ignore_pid) noexcept {
    InputMethodSnapshot snap{};
    HWND focus_hwnd = nullptr;
    DWORD tid = 0;
    HWND root_hwnd = ResolveActiveInputTargetWindow(ignore_pid, focus_hwnd, tid);

    const HKL hkl = GetKeyboardLayout(tid);
    const WORD lang_id = LOWORD(reinterpret_cast<std::uintptr_t>(hkl));
    const WORD prim = PRIMARYLANGID(lang_id);

    auto query_imm = [&](DWORD_PTR& out_open, DWORD_PTR& out_conv, bool& out_valid) {
        out_valid = false;
        HWND ime_wnd = focus_hwnd != nullptr ? ImmGetDefaultIMEWnd(focus_hwnd) : nullptr;
        if (ime_wnd == nullptr && root_hwnd != nullptr && root_hwnd != focus_hwnd) {
            ime_wnd = ImmGetDefaultIMEWnd(root_hwnd);
        }
        if (ime_wnd != nullptr && IsWindow(ime_wnd)) {
            DWORD_PTR ro = 0;
            DWORD_PTR rc = 0;
            const bool ok_o = SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcGetOpenStatus, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, &ro) != 0;
            const bool ok_c = SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcGetConversionMode, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, &rc) != 0;
            if (ok_o || ok_c) {
                out_open = ro;
                out_conv = rc;
                out_valid = true;
            }
        }
    };

    // 1. Read verbatim native Windows 11 SystemTray.IMEButton & SystemTray.InputIndicatorButton when synced
    bool native_tray_lang_synced = false;
    std::wstring tray_lang_name;
    std::vector<std::wstring> tray_lang_texts;
    std::wstring tray_ime_name;
    std::vector<std::wstring> tray_ime_texts;

    auto& uia_c = GetTrayImeUiaCache();
    if (EnsureTrayImeUiaBound(uia_c)) {
        if (ReadElementNameSafe(uia_c.lang_btn, tray_lang_name)) {
            tray_lang_texts = ReadElementTextBlocks(uia_c.lang_btn.Get(), uia_c.text_cond.Get());
            const std::wstring ln = LowerWide(tray_lang_name);
            if (prim == LANG_CHINESE) {
                native_tray_lang_synced =
                    ln.find(L"中文") != std::wstring::npos ||
                    ln.find(L"chinese") != std::wstring::npos ||
                    ln.find(L"拼") != std::wstring::npos ||
                    ln.find(L"五笔") != std::wstring::npos ||
                    ln.find(L"注音") != std::wstring::npos ||
                    ln.find(L"仓颉") != std::wstring::npos ||
                    ln.find(L"速成") != std::wstring::npos;
            } else if (prim == LANG_JAPANESE) {
                native_tray_lang_synced =
                    ln.find(L"日") != std::wstring::npos ||
                    ln.find(L"japanese") != std::wstring::npos;
            } else if (prim == LANG_ENGLISH || lang_id == 0) {
                native_tray_lang_synced =
                    ln.find(L"英") != std::wstring::npos ||
                    ln.find(L"english") != std::wstring::npos ||
                    ln.find(L"eng") != std::wstring::npos;
            } else if (prim == LANG_KOREAN) {
                native_tray_lang_synced =
                    ln.find(L"韩") != std::wstring::npos ||
                    ln.find(L"韓") != std::wstring::npos ||
                    ln.find(L"korean") != std::wstring::npos;
            }
        }
        if (native_tray_lang_synced && uia_c.ime_btn) {
            if (ReadElementNameSafe(uia_c.ime_btn, tray_ime_name)) {
                tray_ime_texts = ReadElementTextBlocks(uia_c.ime_btn.Get(), uia_c.text_cond.Get());
            }
        }
    }

    auto apply_native_lang_texts = [&](std::string_view fallback_l1, std::string_view fallback_l2 = {}) {
        if (native_tray_lang_synced && !tray_lang_texts.empty()) {
            snap.lang_line1_utf8 = WideToUtf8(tray_lang_texts[0]);
            snap.lang_line2_utf8 = tray_lang_texts.size() >= 2 ? WideToUtf8(tray_lang_texts[1]) : std::string{};
        } else {
            snap.lang_line1_utf8 = std::string(fallback_l1);
            snap.lang_line2_utf8 = std::string(fallback_l2);
        }
    };

    if (prim == LANG_ENGLISH || lang_id == 0) {
        snap.has_mode_badge = false;
        snap.mode_badge_utf8.clear();
        snap.is_native_conversion = false;
        apply_native_lang_texts("ENG");
        return snap;
    }

    if (prim == LANG_CHINESE) {
        snap.has_mode_badge = true;
        std::string cn_kb = "拼";
        if (tray_lang_name.find(L"五笔") != std::wstring::npos || tray_lang_name.find(L"五筆") != std::wstring::npos) {
            cn_kb = "五";
        } else if (tray_lang_name.find(L"注音") != std::wstring::npos) {
            cn_kb = "注";
        } else if (tray_lang_name.find(L"仓颉") != std::wstring::npos || tray_lang_name.find(L"倉頡") != std::wstring::npos) {
            cn_kb = "仓";
        } else if (tray_lang_name.find(L"速成") != std::wstring::npos) {
            cn_kb = "速";
        }
        apply_native_lang_texts(cn_kb);

        bool resolved = false;
        bool cn_mode = g_last_cn_native.load(std::memory_order_relaxed);
        if (native_tray_lang_synced) {
            if (!tray_ime_texts.empty() && (tray_ime_texts[0] == L"中" || tray_ime_texts[0] == L"英")) {
                cn_mode = (tray_ime_texts[0] == L"中");
                resolved = true;
            } else if (!tray_ime_name.empty() &&
                       tray_ime_name.find(L"禁用") == std::wstring::npos &&
                       tray_ime_name.find(L"disabled") == std::wstring::npos &&
                       tray_ime_name.find(L"Disabled") == std::wstring::npos) {
                if (tray_ime_name.find(L"中文模式") != std::wstring::npos ||
                    tray_ime_name.find(L"簡體中文") != std::wstring::npos ||
                    tray_ime_name.find(L"繁體中文") != std::wstring::npos ||
                    tray_ime_name.find(L"Chinese") != std::wstring::npos) {
                    cn_mode = true;
                    resolved = true;
                } else if (tray_ime_name.find(L"英语模式") != std::wstring::npos ||
                           tray_ime_name.find(L"英數") != std::wstring::npos ||
                           tray_ime_name.find(L"English") != std::wstring::npos) {
                    cn_mode = false;
                    resolved = true;
                }
            }
        }
        if (!resolved) {
            DWORD_PTR open_st = 0;
            DWORD_PTR conv_st = 0;
            bool imm_ok = false;
            query_imm(open_st, conv_st, imm_ok);
            // Only trust IMM32 when IME context is initialized (open_st != 0); open_st==0 && conv_st==0
            // occurs on pure-TSF / non-focused windows and must NOT falsely flip "中" to "英"!
            if (imm_ok && open_st != 0) {
                cn_mode = (conv_st & 0x0001U) != 0;
                resolved = true;
            }
        }
        if (resolved) {
            g_last_cn_native.store(cn_mode, std::memory_order_relaxed);
        }
        snap.mode_badge_utf8 = cn_mode ? "中" : "英";
        snap.is_native_conversion = cn_mode;
        return snap;
    }

    if (prim == LANG_JAPANESE) {
        snap.has_mode_badge = true;
        apply_native_lang_texts("日");

        bool resolved = false;
        int jp_mode = g_last_jp_mode.load(std::memory_order_relaxed);
        if (native_tray_lang_synced) {
            if (!tray_ime_texts.empty()) {
                const auto& t = tray_ime_texts[0];
                if (t == L"あ") { jp_mode = 1; resolved = true; }
                else if (t == L"カ") { jp_mode = 2; resolved = true; }
                else if (t == L"ｶ") { jp_mode = 3; resolved = true; }
                else if (t == L"A" || t == L"Ａ") { jp_mode = 0; resolved = true; }
            }
            if (!resolved && !tray_ime_name.empty() &&
                tray_ime_name.find(L"禁用") == std::wstring::npos &&
                tray_ime_name.find(L"disabled") == std::wstring::npos) {
                if (tray_ime_name.find(L"平假名") != std::wstring::npos ||
                    tray_ime_name.find(L"Hiragana") != std::wstring::npos) {
                    jp_mode = 1; resolved = true;
                } else if (tray_ime_name.find(L"半角片假名") != std::wstring::npos ||
                           tray_ime_name.find(L"半形片假名") != std::wstring::npos) {
                    jp_mode = 3; resolved = true;
                } else if (tray_ime_name.find(L"片假名") != std::wstring::npos ||
                           tray_ime_name.find(L"Katakana") != std::wstring::npos) {
                    jp_mode = 2; resolved = true;
                } else if (tray_ime_name.find(L"字母数字") != std::wstring::npos ||
                           tray_ime_name.find(L"Alphanumeric") != std::wstring::npos ||
                           tray_ime_name.find(L"Direct") != std::wstring::npos) {
                    jp_mode = 0; resolved = true;
                }
            }
        }
        if (!resolved) {
            DWORD_PTR open_st = 0;
            DWORD_PTR conv_st = 0;
            bool imm_ok = false;
            query_imm(open_st, conv_st, imm_ok);
            if (imm_ok && (open_st != 0 || conv_st != 0)) {
                if (open_st == 0 || (conv_st & 0x0001U) == 0) jp_mode = 0;
                else if ((conv_st & 0x0002U) != 0) jp_mode = 2;
                else jp_mode = 1;
                resolved = true;
            }
        }
        if (resolved) {
            g_last_jp_mode.store(jp_mode, std::memory_order_relaxed);
        }
        if (jp_mode == 1) { snap.mode_badge_utf8 = "あ"; snap.is_native_conversion = true; }
        else if (jp_mode == 2) { snap.mode_badge_utf8 = "カ"; snap.is_native_conversion = true; }
        else if (jp_mode == 3) { snap.mode_badge_utf8 = "ｶ"; snap.is_native_conversion = true; }
        else { snap.mode_badge_utf8 = "A"; snap.is_native_conversion = false; }
        return snap;
    }

    if (prim == LANG_KOREAN) {
        snap.has_mode_badge = true;
        apply_native_lang_texts("한");
        bool kr_mode = g_last_kr_native.load(std::memory_order_relaxed);
        DWORD_PTR open_st = 0;
        DWORD_PTR conv_st = 0;
        bool imm_ok = false;
        query_imm(open_st, conv_st, imm_ok);
        if (imm_ok && open_st != 0) {
            kr_mode = (conv_st & 0x0001U) != 0;
            g_last_kr_native.store(kr_mode, std::memory_order_relaxed);
        }
        snap.mode_badge_utf8 = kr_mode ? "한" : "A";
        snap.is_native_conversion = kr_mode;
        return snap;
    }

    snap.has_mode_badge = false;
    snap.mode_badge_utf8.clear();
    snap.is_native_conversion = false;
    wchar_t iso[16]{};
    if (GetLocaleInfoW(MAKELCID(lang_id, SORT_DEFAULT), LOCALE_SISO639LANGNAME, iso, static_cast<int>(std::size(iso))) > 0) {
        for (wchar_t& c : iso) {
            if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
        }
        apply_native_lang_texts(WideToUtf8(iso));
    } else {
        apply_native_lang_texts("ENG");
    }
    return snap;
}

void SystemControls::SwitchInputLanguageOverlay() noexcept {
    SendWinChord(VK_SPACE);
}

void SystemControls::ToggleImeConversionMode(DWORD ignore_pid) noexcept {
    HWND focus_hwnd = nullptr;
    DWORD tid = 0;
    HWND root_hwnd = ResolveActiveInputTargetWindow(ignore_pid, focus_hwnd, tid);
    const HKL hkl = GetKeyboardLayout(tid);
    const WORD prim = PRIMARYLANGID(LOWORD(reinterpret_cast<std::uintptr_t>(hkl)));

    if (prim != LANG_CHINESE && prim != LANG_JAPANESE && prim != LANG_KOREAN) {
        SendWinChord(VK_SPACE);
        return;
    }

    const auto before = QueryActiveInputMethod(ignore_pid);

    // 1. Try invoking Windows 11's native SystemTray.IMEButton directly over UIAutomation!
    auto& uia_c = GetTrayImeUiaCache();
    if (EnsureTrayImeUiaBound(uia_c) && uia_c.ime_btn) {
        if (InvokeElementAction(uia_c.ime_btn.Get())) {
            Sleep(25);
            const auto after_uia = QueryActiveInputMethod(ignore_pid);
            if (after_uia.mode_badge_utf8 != before.mode_badge_utf8) {
                return;
            }
        }
    }

    // 2. Fallback: IMM32 WM_IME_CONTROL + TSF Left-Shift tap
    HWND ime_wnd = focus_hwnd != nullptr ? ImmGetDefaultIMEWnd(focus_hwnd) : nullptr;
    if (ime_wnd == nullptr && root_hwnd != nullptr && root_hwnd != focus_hwnd) {
        ime_wnd = ImmGetDefaultIMEWnd(root_hwnd);
    }

    if (prim == LANG_JAPANESE) {
        const int next_jp = before.is_native_conversion ? 0 : 1;
        g_last_jp_mode.store(next_jp, std::memory_order_relaxed);
        if (ime_wnd != nullptr && IsWindow(ime_wnd)) {
            (void)SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcSetOpenStatus, next_jp != 0 ? 1 : 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, nullptr);
            if (next_jp != 0) {
                (void)SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcSetConversionMode, 0x0009, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, nullptr);
            }
        }
    } else {
        const bool next_native = !before.is_native_conversion;
        if (prim == LANG_CHINESE) {
            g_last_cn_native.store(next_native, std::memory_order_relaxed);
        } else {
            g_last_kr_native.store(next_native, std::memory_order_relaxed);
        }

        bool imm_changed = false;
        if (ime_wnd != nullptr && IsWindow(ime_wnd)) {
            DWORD_PTR open_st = 0;
            DWORD_PTR conv_st = 0;
            (void)SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcGetOpenStatus, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, &open_st);
            (void)SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcGetConversionMode, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, &conv_st);
            if (!next_native) {
                (void)SendMessageTimeoutW(
                    ime_wnd,
                    WM_IME_CONTROL,
                    kImcSetConversionMode,
                    static_cast<LPARAM>(conv_st & ~static_cast<DWORD_PTR>(0x0001U)),
                    SMTO_ABORTIFHUNG | SMTO_NORMAL,
                    25,
                    nullptr);
            } else {
                (void)SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcSetOpenStatus, 1, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, nullptr);
                (void)SendMessageTimeoutW(
                    ime_wnd,
                    WM_IME_CONTROL,
                    kImcSetConversionMode,
                    static_cast<LPARAM>(conv_st | 0x0001U | 0x0400U),
                    SMTO_ABORTIFHUNG | SMTO_NORMAL,
                    25,
                    nullptr);
            }
            DWORD_PTR after_open = 0;
            DWORD_PTR after_conv = 0;
            (void)SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcGetOpenStatus, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, &after_open);
            (void)SendMessageTimeoutW(ime_wnd, WM_IME_CONTROL, kImcGetConversionMode, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 25, &after_conv);
            if (after_open != 0 && (((after_conv & 0x0001U) != 0) == next_native) && after_conv != conv_st) {
                imm_changed = true;
            }
        }

        if (!imm_changed && prim == LANG_CHINESE && root_hwnd != nullptr && GetForegroundWindow() == root_hwnd) {
            const WORD sc = static_cast<WORD>(MapVirtualKeyW(VK_LSHIFT, MAPVK_VK_TO_VSC));
            INPUT tap[2]{};
            tap[0].type = INPUT_KEYBOARD;
            tap[0].ki.wVk = VK_LSHIFT;
            tap[0].ki.wScan = sc;
            tap[1].type = INPUT_KEYBOARD;
            tap[1].ki.wVk = VK_LSHIFT;
            tap[1].ki.wScan = sc;
            tap[1].ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(2, tap, sizeof(INPUT));
            Sleep(18);
        }
    }
}

void SystemControls::OpenImeSettings(DWORD ignore_pid) noexcept {
    HWND focus_hwnd = nullptr;
    DWORD tid = 0;
    (void)ResolveActiveInputTargetWindow(ignore_pid, focus_hwnd, tid);
    const HKL hkl = GetKeyboardLayout(tid);
    const WORD prim = PRIMARYLANGID(LOWORD(reinterpret_cast<std::uintptr_t>(hkl)));
    const wchar_t* uri = L"ms-settings:typing";
    if (prim == LANG_CHINESE) {
        uri = L"ms-settings:regionlanguage-chsime-pinyin";
    } else if (prim == LANG_JAPANESE) {
        uri = L"ms-settings:regionlanguage-jpnime";
    } else if (prim == LANG_KOREAN) {
        uri = L"ms-settings:regionlanguage-korime";
    }
    ShellExecuteW(nullptr, L"open", uri, nullptr, nullptr, SW_SHOWNORMAL);
}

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

namespace {

std::mutex g_muted_pids_mutex;
std::unordered_set<DWORD> g_muted_by_peek_pids;

std::unordered_set<DWORD> CollectPidsFromHwnds(const std::vector<HWND>& hwnds, DWORD ignore_pid) {
    std::unordered_set<DWORD> out;
    for (HWND h : hwnds) {
        if (h == nullptr || !IsWindow(h)) continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != 0 && pid != ignore_pid) {
            out.insert(pid);
        }
    }
    return out;
}

ComPtr<IAudioSessionEnumerator> QueryAudioSessionEnumerator() noexcept {
    ComPtr<IMMDeviceEnumerator> dev_enum;
    if (FAILED(CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&dev_enum))) ||
        !dev_enum) {
        return {};
    }
    ComPtr<IMMDevice> device;
    if (FAILED(dev_enum->GetDefaultAudioEndpoint(eRender, eConsole, &device)) || !device) {
        return {};
    }
    ComPtr<IAudioSessionManager2> mgr2;
    void* raw_mgr = nullptr;
    if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &raw_mgr)) ||
        raw_mgr == nullptr) {
        return {};
    }
    mgr2.Attach(static_cast<IAudioSessionManager2*>(raw_mgr));
    ComPtr<IAudioSessionEnumerator> sess_enum;
    if (FAILED(mgr2->GetSessionEnumerator(&sess_enum)) || !sess_enum) {
        return {};
    }
    return sess_enum;
}

} // namespace

void SystemControls::ApplySpaceAudioIsolation(
    const std::vector<HWND>& outgoing_space_hwnds,
    const std::vector<HWND>& incoming_space_hwnds) noexcept {
    const DWORD self_pid = GetCurrentProcessId();
    const auto out_pids = CollectPidsFromHwnds(outgoing_space_hwnds, self_pid);
    const auto in_pids = CollectPidsFromHwnds(incoming_space_hwnds, self_pid);

    if (out_pids.empty() && in_pids.empty()) {
        return;
    }

    auto sess_enum = QueryAudioSessionEnumerator();
    if (!sess_enum) {
        return;
    }

    int count = 0;
    if (FAILED(sess_enum->GetCount(&count)) || count <= 0) {
        return;
    }

    std::scoped_lock lk(g_muted_pids_mutex);
    for (int i = 0; i < count; ++i) {
        ComPtr<IAudioSessionControl> ctrl;
        if (FAILED(sess_enum->GetSession(i, &ctrl)) || !ctrl) {
            continue;
        }
        ComPtr<IAudioSessionControl2> ctrl2;
        if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) {
            continue;
        }
        DWORD pid = 0;
        if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0 || pid == self_pid) {
            continue;
        }
        ComPtr<ISimpleAudioVolume> vol;
        if (FAILED(ctrl.As(&vol)) || !vol) {
            continue;
        }

        // 1. If PID belongs to the incoming active space and was muted by PeekDeck earlier -> unmute!
        if (in_pids.contains(pid)) {
            if (g_muted_by_peek_pids.erase(pid) > 0) {
                (void)vol->SetMute(FALSE, nullptr);
            }
            continue;
        }

        // 2. If PID belongs exclusively to the outgoing space -> mute ONLY if not already user-muted!
        if (out_pids.contains(pid)) {
            BOOL already_muted = FALSE;
            if (SUCCEEDED(vol->GetMute(&already_muted)) && !already_muted) {
                if (SUCCEEDED(vol->SetMute(TRUE, nullptr))) {
                    g_muted_by_peek_pids.insert(pid);
                }
            }
        }
    }
}

void SystemControls::RestoreMutedProcessesFailSafe() noexcept {
    std::unordered_set<DWORD> pids;
    {
        std::scoped_lock lk(g_muted_pids_mutex);
        if (g_muted_by_peek_pids.empty()) {
            return;
        }
        pids.swap(g_muted_by_peek_pids);
    }

    const bool com_init = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
    if (auto sess_enum = QueryAudioSessionEnumerator(); sess_enum) {
        int count = 0;
        if (SUCCEEDED(sess_enum->GetCount(&count))) {
            for (int i = 0; i < count; ++i) {
                ComPtr<IAudioSessionControl> ctrl;
                if (FAILED(sess_enum->GetSession(i, &ctrl)) || !ctrl) continue;
                ComPtr<IAudioSessionControl2> ctrl2;
                if (FAILED(ctrl.As(&ctrl2)) || !ctrl2) continue;
                DWORD pid = 0;
                if (SUCCEEDED(ctrl2->GetProcessId(&pid)) && pids.contains(pid)) {
                    ComPtr<ISimpleAudioVolume> vol;
                    if (SUCCEEDED(ctrl.As(&vol)) && vol) {
                        (void)vol->SetMute(FALSE, nullptr);
                    }
                }
            }
        }
    }
    if (com_init) {
        CoUninitialize();
    }
}

void SystemControls::DismissStartMenuZeroInjection(HWND fallback_focus_hwnd) noexcept {
    // Zero SendInput calls (100% anti-cheat safe):
    // Windows 11 Start Menu & Search Host are light-dismiss popups that immediately hide
    // the moment foreground focus moves to any non-shell window.
    const HWND fg = GetForegroundWindow();
    if (!IsNativeShellFlyoutHwnd(fg)) {
        return;
    }
    if (fallback_focus_hwnd != nullptr && IsWindow(fallback_focus_hwnd)) {
        const DWORD cur_tid = GetCurrentThreadId();
        const DWORD fg_tid = GetWindowThreadProcessId(fg, nullptr);
        const bool attached = (fg_tid != 0 && fg_tid != cur_tid)
            ? (AttachThreadInput(cur_tid, fg_tid, TRUE) != FALSE)
            : false;
        SetForegroundWindow(fallback_focus_hwnd);
        if (attached) {
            AttachThreadInput(cur_tid, fg_tid, FALSE);
        }
    }
}

bool SystemControls::IsRunningAsAdministrator() noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) || token == nullptr) {
        return false;
    }
    UniqueHandle guard(token);
    TOKEN_ELEVATION elev{};
    DWORD ret_len = 0;
    if (GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &ret_len)) {
        return elev.TokenIsElevated != 0;
    }
    return false;
}

bool SystemControls::RelaunchAsAdministrator(HWND main_hwnd) noexcept {
    if (IsRunningAsAdministrator()) {
        return false;
    }
    wchar_t self_path[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, self_path, static_cast<DWORD>(std::size(self_path)));
    if (len == 0 || len >= std::size(self_path)) {
        return false;
    }

    // Release desktop hooks cleanly before spawning elevated instance so single-instance mutex hands off!
    DesktopHost::RestoreNativeIconsFailSafe();
    RestoreMutedProcessesFailSafe();
    RestoreNativeTaskbarFailSafe();

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"runas";
    sei.lpFile = self_path;
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei) != FALSE) {
        if (main_hwnd != nullptr && IsWindow(main_hwnd)) {
            PostMessageW(main_hwnd, WM_CLOSE, 0, 0);
        }
        return true;
    }
    return false;
}

} // namespace peek::platform
