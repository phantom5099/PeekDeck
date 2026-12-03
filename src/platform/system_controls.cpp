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
#include <unordered_map>

namespace peek::platform {

namespace {

std::atomic<bool> g_taskbar_hidden_by_peek{false};
std::atomic<bool> g_taskbar_woken_for_overflow{false};
std::atomic<bool> g_taskbar_alpha_cloaked{false};
std::atomic<LONG_PTR> g_saved_tray_exstyle{0};
std::atomic<int> g_overflow_closed_grace_ticks{0};
std::atomic<bool> g_saved_abm_state_valid{false};
std::atomic<UINT> g_saved_abm_state{0};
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

void ApplyTaskbarAutoHideState(bool enable) noexcept {
    APPBARDATA abd{};
    abd.cbSize = sizeof(APPBARDATA);
    const UINT cur = static_cast<UINT>(SHAppBarMessage(ABM_GETSTATE, &abd));
    const std::filesystem::path bak = GetTaskbarBackupPath();

    if (enable) {
        if (!g_saved_abm_state_valid.load(std::memory_order_relaxed)) {
            UINT true_orig = cur;
            std::error_code ec;
            if (std::filesystem::exists(bak, ec)) {
                // Recover true pre-PeekDeck state across hard kills / power loss!
                std::ifstream in(bak, std::ios::in);
                UINT persisted = 0;
                if (in >> persisted) {
                    true_orig = persisted;
                }
            } else {
                std::ofstream out(bak, std::ios::out | std::ios::trunc);
                if (out) {
                    out << cur;
                }
            }
            g_saved_abm_state.store(true_orig, std::memory_order_relaxed);
            g_saved_abm_state_valid.store(true, std::memory_order_relaxed);
        }
    }

    const UINT next = enable
        ? (cur | static_cast<UINT>(ABS_AUTOHIDE))
        : (g_saved_abm_state_valid.load(std::memory_order_relaxed)
               ? g_saved_abm_state.load(std::memory_order_relaxed)
               : (cur & ~static_cast<UINT>(ABS_AUTOHIDE)));

    if (next != cur) {
        abd.lParam = static_cast<LPARAM>(next);
        (void)SHAppBarMessage(ABM_SETSTATE, &abd);
    }

    if (!enable) {
        std::error_code ec;
        std::filesystem::remove(bak, ec);
        g_saved_abm_state_valid.store(false, std::memory_order_relaxed);
    }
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

        // Step 1: Turn ON Windows 11's NATIVE AppBar auto-hide (ABS_AUTOHIDE) FIRST!
        // This causes explorer.exe ITSELF to release the 48 DIP taskbar reservation across ALL
        // monitors AND automatically stretches every existing & future maximized window (Chrome,
        // Electron, VS Code, Explorer) all the way to the bottom edge with ZERO blank strip!
        ApplyTaskbarAutoHideState(true);
        Sleep(80);

        // Step 2: Hide Shell_TrayWnd so touching the bottom edge NEVER pops up the native taskbar,
        // and expand SPI_SETWORKAREA to reclaim even the 1-2px auto-hide border.
        if (tray != nullptr) ShowWindow(tray, SW_HIDE);
        if (sec_tray != nullptr) ShowWindow(sec_tray, SW_HIDE);

        (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
        ExpandAlreadyMaximizedWindowsToFullScreen(full_rc);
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
        if (cur_rc.bottom < full_rc.bottom - 8) {
            ApplyTaskbarAutoHideState(true);
        }
        (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_rc, 0);
        ExpandAlreadyMaximizedWindowsToFullScreen(full_rc);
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

void SystemControls::RestoreNativeTaskbarFailSafe() noexcept {
    g_taskbar_woken_for_overflow.store(false, std::memory_order_relaxed);
    const bool was_hidden = g_taskbar_hidden_by_peek.exchange(false, std::memory_order_relaxed);

    // Always restore AppBar fixed state first if we saved one (or if backup exists)
    if (was_hidden || g_saved_abm_state_valid.load(std::memory_order_relaxed)) {
        ApplyTaskbarAutoHideState(false);
    }

    if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr); tray != nullptr) {
        HealAndUncloakTaskbar(tray);
        if (was_hidden) {
            ShowWindow(tray, SW_SHOW);
            SetWindowPos(
                tray,
                HWND_TOPMOST,
                0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            RedrawWindow(tray, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
        }
    }
    if (was_hidden) {
        if (HWND sec = FindWindowW(L"Shell_SecondaryTrayWnd", nullptr); sec != nullptr) {
            ShowWindow(sec, SW_SHOW);
        }
        if (g_saved_work_area_valid.load(std::memory_order_relaxed)) {
            const core::PxRect mon = DesktopHost::GetPrimaryMonitorRectPx();
            RECT cur_rc{};
            if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &cur_rc, 0) &&
                cur_rc.bottom >= mon.y + mon.height - 4) {
                RECT restore_rc = g_saved_work_area;
                (void)SystemParametersInfoW(SPI_SETWORKAREA, 0, &restore_rc, SPIF_SENDCHANGE);
            }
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
void SystemControls::OpenNativeStartMenu() noexcept {
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_LWIN;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = VK_LWIN;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}
void SystemControls::OpenNativePowerUserMenu() noexcept { SendWinChord('X'); }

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
