#include "platform/shell_context_menu.hpp"

#include "core/log.hpp"
#include "platform/encoding.hpp"
#include "platform/win32_raii.hpp"

#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cstring>

namespace peek::platform {

namespace {

enum class PreferredAppMode : int {
    Default = 0,
    AllowDark = 1,
    ForceDark = 2,
    ForceLight = 3,
    Max = 4,
};

using PfnSetPreferredAppMode = PreferredAppMode(WINAPI*)(PreferredAppMode);
using PfnFlushMenuThemes = void(WINAPI*)();
using PfnRefreshImmersiveColorPolicyState = void(WINAPI*)();

constexpr wchar_t kMenuHostClassName[] = L"PeekDeckShellMenuHostWindowClass";

struct ActiveMenuDispatch {
    IContextMenu2* cm2{nullptr};
    IContextMenu3* cm3{nullptr};
};

LRESULT CALLBACK MenuHostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }

    auto* active = reinterpret_cast<ActiveMenuDispatch*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (active != nullptr) {
        if (active->cm3 != nullptr) {
            LRESULT lres = 0;
            if (SUCCEEDED(active->cm3->HandleMenuMsg2(msg, wp, lp, &lres))) {
                return lres;
            }
        } else if (active->cm2 != nullptr) {
            if (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM || msg == WM_MEASUREITEM) {
                if (SUCCEEDED(active->cm2->HandleMenuMsg(msg, wp, lp))) {
                    return 0;
                }
            }
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND CreateTempMenuHost(HWND owner_hwnd, ActiveMenuDispatch* dispatch) noexcept {
    static bool registered = false;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &MenuHostWndProc;
        wc.hInstance = inst;
        wc.lpszClassName = kMenuHostClassName;
        RegisterClassExW(&wc);
        registered = true;
    }
    return CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kMenuHostClassName,
        L"",
        WS_POPUP,
        0,
        0,
        1,
        1,
        owner_hwnd,
        nullptr,
        inst,
        dispatch);
}

struct ScopedPidl {
    PIDLIST_ABSOLUTE pidl{nullptr};
    explicit ScopedPidl(PIDLIST_ABSOLUTE p) noexcept : pidl(p) {}
    ~ScopedPidl() {
        if (pidl != nullptr) {
            ILFree(pidl);
        }
    }
    ScopedPidl(const ScopedPidl&) = delete;
    ScopedPidl& operator=(const ScopedPidl&) = delete;
};

ComPtr<IContextMenu> QueryItemContextMenu(std::string_view item_path_utf8) noexcept {
    const std::wstring wpath = Utf8ToWide(item_path_utf8);
    if (wpath.empty()) return nullptr;

    ComPtr<IShellItem> shell_item;
    if (SUCCEEDED(SHCreateItemFromParsingName(wpath.c_str(), nullptr, IID_PPV_ARGS(&shell_item))) && shell_item) {
        ComPtr<IContextMenu> cm;
        if (SUCCEEDED(shell_item->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&cm))) && cm) {
            return cm;
        }
    }

    // Fallback via SHParseDisplayName + SHBindToParent
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (FAILED(SHParseDisplayName(wpath.c_str(), nullptr, &pidl, 0, nullptr)) || pidl == nullptr) {
        return nullptr;
    }
    ScopedPidl pidl_guard(pidl);

    ComPtr<IShellFolder> parent_folder;
    PCUITEMID_CHILD child_pidl = nullptr;
    if (FAILED(SHBindToParent(pidl, IID_PPV_ARGS(&parent_folder), &child_pidl)) || !parent_folder || child_pidl == nullptr) {
        return nullptr;
    }

    ComPtr<IContextMenu> cm;
    parent_folder->GetUIObjectOf(nullptr, 1, &child_pidl, IID_IContextMenu, nullptr, reinterpret_cast<void**>(cm.GetAddressOf()));
    return cm;
}

ComPtr<IContextMenu> QueryDesktopBackgroundContextMenu(HWND host_hwnd) noexcept {
    // Prefer real Desktop folder (FOLDERID_Desktop) so "新建" (ShellNew) creates files right on User Desktop
    // and includes Terminal, Zed, Paste, Undo, Display, Personalize, etc.
    PIDLIST_ABSOLUTE desktop_pidl = nullptr;
    if (SUCCEEDED(SHGetKnownFolderIDList(FOLDERID_Desktop, 0, nullptr, &desktop_pidl)) && desktop_pidl != nullptr) {
        ScopedPidl guard(desktop_pidl);
        ComPtr<IShellFolder> folder;
        if (SUCCEEDED(SHBindToObject(nullptr, desktop_pidl, nullptr, IID_PPV_ARGS(&folder))) && folder) {
            ComPtr<IContextMenu> cm;
            if (SUCCEEDED(folder->CreateViewObject(host_hwnd, IID_PPV_ARGS(&cm))) && cm) {
                return cm;
            }
            ComPtr<IShellView> view;
            if (SUCCEEDED(folder->CreateViewObject(host_hwnd, IID_PPV_ARGS(&view))) && view) {
                if (SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&cm))) && cm) {
                    return cm;
                }
            }
        }
    }

    // Fallback: virtual Desktop root IShellFolder
    ComPtr<IShellFolder> root_desktop;
    if (SUCCEEDED(SHGetDesktopFolder(&root_desktop)) && root_desktop) {
        ComPtr<IContextMenu> cm;
        if (SUCCEEDED(root_desktop->CreateViewObject(host_hwnd, IID_PPV_ARGS(&cm))) && cm) {
            return cm;
        }
        ComPtr<IShellView> view;
        if (SUCCEEDED(root_desktop->CreateViewObject(host_hwnd, IID_PPV_ARGS(&view))) && view) {
            if (SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&cm))) && cm) {
                return cm;
            }
        }
    }
    return nullptr;
}

void PruneDesktopBackgroundClutter(HMENU hmenu, UINT start_pos) noexcept {
    // Filter out noisy legacy Directory\Background\shell IDE/Git entries on the Desktop canvas.
    auto is_clutter = [](const std::wstring& text) -> bool {
        return text.find(L"Visual Studio") != std::wstring::npos ||
               text.find(L"Git &GUI") != std::wstring::npos ||
               text.find(L"Git GUI") != std::wstring::npos ||
               text.find(L"Git Ba&sh") != std::wstring::npos ||
               text.find(L"Git Bash") != std::wstring::npos;
    };

    for (int i = GetMenuItemCount(hmenu) - 1; i >= static_cast<int>(start_pos); --i) {
        wchar_t buf[256]{};
        MENUITEMINFOW mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_STRING | MIIM_FTYPE;
        mii.dwTypeData = buf;
        mii.cch = static_cast<UINT>(std::size(buf));
        if (GetMenuItemInfoW(hmenu, static_cast<UINT>(i), TRUE, &mii)) {
            if ((mii.fType & MFT_SEPARATOR) == 0 && buf[0] != L'\0' && is_clutter(buf)) {
                DeleteMenu(hmenu, static_cast<UINT>(i), MF_BYPOSITION);
            }
        }
    }

    // Collapse any adjacent or leading/trailing separators created after pruning.
    bool prev_was_sep = false;
    for (int i = GetMenuItemCount(hmenu) - 1; i >= 0; --i) {
        MENUITEMINFOW mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_FTYPE;
        if (GetMenuItemInfoW(hmenu, static_cast<UINT>(i), TRUE, &mii)) {
            const bool is_sep = (mii.fType & MFT_SEPARATOR) != 0;
            if (is_sep && (prev_was_sep || i == GetMenuItemCount(hmenu) - 1 || i == 0)) {
                DeleteMenu(hmenu, static_cast<UINT>(i), MF_BYPOSITION);
                continue;
            }
            prev_was_sep = is_sep;
        }
    }
}

ShellMenuResult RunCombinedContextMenu(
    HWND owner_hwnd,
    IContextMenu* cm,
    POINT screen_pt,
    const PrependCustomMenuFn& prepend_custom,
    bool prune_desktop_clutter = false) noexcept {
    ShellMenuResult res{};

    ActiveMenuDispatch dispatch{};
    ComPtr<IContextMenu2> cm2;
    ComPtr<IContextMenu3> cm3;
    if (cm != nullptr) {
        if (SUCCEEDED(cm->QueryInterface(IID_PPV_ARGS(&cm3)))) {
            dispatch.cm3 = cm3.Get();
        }
        if (SUCCEEDED(cm->QueryInterface(IID_PPV_ARGS(&cm2)))) {
            dispatch.cm2 = cm2.Get();
        }
    }

    HWND menu_host = CreateTempMenuHost(owner_hwnd, &dispatch);
    if (menu_host == nullptr) {
        menu_host = owner_hwnd;
    }

    UniqueHmenu hmenu(CreatePopupMenu());
    if (!hmenu) {
        if (menu_host != owner_hwnd) DestroyWindow(menu_host);
        return res;
    }

    // 1. Prepend PeekDeck custom menu items at the top
    if (prepend_custom) {
        prepend_custom(hmenu.get());
    }
    const int custom_count = GetMenuItemCount(hmenu.get());

    // 2. Append full native Windows Shell IContextMenu items underneath
    if (cm != nullptr) {
        if (custom_count > 0) {
            InsertMenuW(hmenu.get(), static_cast<UINT>(custom_count), MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
        }
        const UINT insert_pos = static_cast<UINT>(GetMenuItemCount(hmenu.get()));
        UINT flags = CMF_NORMAL | CMF_EXPLORE;
        if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
            flags |= CMF_EXTENDEDVERBS;
        }
        (void)cm->QueryContextMenu(hmenu.get(), insert_pos, kShellMenuCmdFirst, kShellMenuCmdLast, flags);
        if (prune_desktop_clutter) {
            PruneDesktopBackgroundClutter(hmenu.get(), insert_pos);
        }
    }

    SetForegroundWindow(menu_host);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
        hmenu.get(),
        TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN,
        screen_pt.x,
        screen_pt.y,
        menu_host,
        nullptr));
    PostMessageW(menu_host, WM_NULL, 0, 0);

    if (cmd >= kShellMenuCmdFirst && cmd <= kShellMenuCmdLast && cm != nullptr) {
        CMINVOKECOMMANDINFOEX ici{};
        ici.cbSize = sizeof(ici);
        ici.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) ici.fMask |= CMIC_MASK_CONTROL_DOWN;
        if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) ici.fMask |= CMIC_MASK_SHIFT_DOWN;
        ici.hwnd = owner_hwnd;
        ici.lpVerb = MAKEINTRESOURCEA(cmd - kShellMenuCmdFirst);
        ici.lpVerbW = MAKEINTRESOURCEW(cmd - kShellMenuCmdFirst);
        ici.nShow = SW_SHOWNORMAL;
        ici.ptInvoke = screen_pt;

        const HRESULT hr = cm->InvokeCommand(reinterpret_cast<LPCMINVOKECOMMANDINFO>(&ici));
        if (SUCCEEDED(hr)) {
            res.invoked_shell_command = true;
        } else {
            core::LogWarn("Shell IContextMenu::InvokeCommand returned failure.");
        }
    } else if (cmd > 0 && cmd < kShellMenuCmdFirst) {
        res.custom_command_id = cmd;
    }

    if (menu_host != owner_hwnd) {
        DestroyWindow(menu_host);
    }
    return res;
}

} // namespace

void EnableDarkContextMenus(bool dark_mode) noexcept {
    HMODULE uxtheme = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (uxtheme == nullptr) return;

    auto set_mode = reinterpret_cast<PfnSetPreferredAppMode>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(135)));
    auto refresh_policy =
        reinterpret_cast<PfnRefreshImmersiveColorPolicyState>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(104)));
    auto flush_menus = reinterpret_cast<PfnFlushMenuThemes>(GetProcAddress(uxtheme, MAKEINTRESOURCEA(136)));

    if (set_mode != nullptr) {
        set_mode(dark_mode ? PreferredAppMode::ForceDark : PreferredAppMode::AllowDark);
    }
    if (refresh_policy != nullptr) {
        refresh_policy();
    }
    if (flush_menus != nullptr) {
        flush_menus();
    }
    FreeLibrary(uxtheme);
}

ShellMenuResult ShowItemShellContextMenu(
    HWND owner_hwnd,
    std::string_view item_path_utf8,
    POINT screen_pt,
    const PrependCustomMenuFn& prepend_custom) noexcept {
    try {
        ComPtr<IContextMenu> cm = QueryItemContextMenu(item_path_utf8);
        return RunCombinedContextMenu(owner_hwnd, cm.Get(), screen_pt, prepend_custom);
    } catch (...) {
        return {};
    }
}

ShellMenuResult ShowDesktopBackgroundShellMenu(
    HWND owner_hwnd,
    POINT screen_pt,
    const PrependCustomMenuFn& prepend_custom) noexcept {
    try {
        ComPtr<IContextMenu> cm = QueryDesktopBackgroundContextMenu(owner_hwnd);
        return RunCombinedContextMenu(owner_hwnd, cm.Get(), screen_pt, prepend_custom, true);
    } catch (...) {
        return {};
    }
}

std::vector<std::string> ProbeDesktopBackgroundMenuLabels(HWND owner_hwnd) {
    std::vector<std::string> labels;
    ComPtr<IContextMenu> cm = QueryDesktopBackgroundContextMenu(owner_hwnd);
    if (!cm) return labels;

    UniqueHmenu hmenu(CreatePopupMenu());
    if (!hmenu) return labels;

    if (FAILED(cm->QueryContextMenu(hmenu.get(), 0, kShellMenuCmdFirst, kShellMenuCmdLast, CMF_NORMAL | CMF_EXPLORE))) {
        return labels;
    }
    PruneDesktopBackgroundClutter(hmenu.get(), 0);

    const int count = GetMenuItemCount(hmenu.get());
    for (int i = 0; i < count; ++i) {
        wchar_t buf[256]{};
        MENUITEMINFOW mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_STRING | MIIM_FTYPE | MIIM_SUBMENU;
        mii.dwTypeData = buf;
        mii.cch = static_cast<UINT>(std::size(buf));
        if (GetMenuItemInfoW(hmenu.get(), static_cast<UINT>(i), TRUE, &mii)) {
            if ((mii.fType & MFT_SEPARATOR) != 0) {
                labels.emplace_back("---");
            } else if (buf[0] != L'\0') {
                std::string s = WideToUtf8(buf);
                if (mii.hSubMenu != nullptr) s += " >";
                labels.push_back(std::move(s));
            }
        }
    }
    return labels;
}

} // namespace peek::platform
