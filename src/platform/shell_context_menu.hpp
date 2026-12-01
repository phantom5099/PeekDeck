#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace peek::platform {

inline constexpr UINT kShellMenuCmdFirst = 10000;
inline constexpr UINT kShellMenuCmdLast = 0x7FFF;

// Enables native Windows 10/11 dark-mode styling for Win32 TrackPopupMenu & Shell IContextMenu.
void EnableDarkContextMenus(bool dark_mode = true) noexcept;

// Callback that prepends PeekDeck-specific items/submenus at the top of `hmenu` before Shell items.
// Any custom command IDs MUST be strictly in range [1, kShellMenuCmdFirst - 1].
using PrependCustomMenuFn = std::function<void(HMENU hmenu)>;

struct ShellMenuResult {
    bool invoked_shell_command{false};
    UINT custom_command_id{0};
};

// Shows the FULL native Windows Shell context menu for a file/folder item (Open With, Zed, Terminal,
// Cut/Copy/Paste, Compress, Delete, Rename, Properties, all 3rd-party extensions), with optional
// PeekDeck custom items prepended cleanly at the top.
ShellMenuResult ShowItemShellContextMenu(
    HWND owner_hwnd,
    std::string_view item_path_utf8,
    POINT screen_pt,
    const PrependCustomMenuFn& prepend_custom = nullptr) noexcept;

// Shows the FULL native Windows Desktop background context menu (including full dynamic ShellNew
// "新建" submenu with DOCX/XLSX/PPTX/PDF/ZIP/Folder/Shortcut, Paste, Undo, Terminal, Zed, Display,
// Personalize, etc.), with optional PeekDeck custom items prepended at the top.
ShellMenuResult ShowDesktopBackgroundShellMenu(
    HWND owner_hwnd,
    POINT screen_pt,
    const PrependCustomMenuFn& prepend_custom = nullptr) noexcept;

// Diagnostic helper used by --bench / verification to list populated background menu entries.
std::vector<std::string> ProbeDesktopBackgroundMenuLabels(HWND owner_hwnd);

} // namespace peek::platform
