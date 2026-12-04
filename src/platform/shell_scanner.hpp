#pragma once

#include "core/deck_model.hpp"
#include "core/error.hpp"
#include "platform/win32_raii.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace peek::platform {

class ShellScanner {
public:
    [[nodiscard]] static std::string GetUserDesktopDirUtf8();
    [[nodiscard]] static std::string GetPublicDesktopDirUtf8();
    [[nodiscard]] static std::string GetAppDataDirUtf8();
    [[nodiscard]] static std::string GetIsolatedSpaceDesktopDirUtf8(std::string_view storage_key_utf8);

    [[nodiscard]] static core::Result<std::vector<core::DeckItem>> ScanAllDesktopItems();
    [[nodiscard]] static std::vector<core::DeckItem> ScanIsolatedDirectoryItems(
        std::string_view dir_utf8,
        std::uint64_t start_id = 100000);

    [[nodiscard]] static core::DesktopWorkspace BuildDefaultWorkspace(
        const std::vector<core::DeckItem>& items,
        const core::DesktopLayoutEngine& engine,
        core::GridCell max_bounds);

    [[nodiscard]] static core::Result<core::DeckItem> MakeItemFromPath(
        std::string_view utf8_path,
        std::uint64_t id_seed);

    [[nodiscard]] static core::Result<UniqueHbitmap> ExtractShellIconBitmap(
        std::string_view utf8_path,
        int icon_size_px);

    [[nodiscard]] static core::Status LaunchItem(std::string_view utf8_path);
    [[nodiscard]] static core::Status ShowProperties(HWND owner_hwnd, std::string_view utf8_path);
    [[nodiscard]] static core::Status OpenInExplorer(std::string_view utf8_dir);
    [[nodiscard]] static core::Status OpenTerminalAtDesktop();
    [[nodiscard]] static core::Status OpenTerminalAtDesktop(std::string_view target_dir_utf8);
    [[nodiscard]] static core::Status OpenWindowsSettings(std::string_view uri_utf8);

    // Real file creation on User Desktop or a specific Isolated Desktop directory (auto-disambiguates names).
    [[nodiscard]] static core::Result<std::string> CreateNewDesktopFolder(
        std::string_view base_name_utf8,
        std::string_view target_dir_utf8 = {});
    [[nodiscard]] static core::Result<std::string> CreateNewDesktopFile(
        std::string_view base_name_utf8,
        std::string_view ext_utf8,
        std::string_view target_dir_utf8 = {});

    // Safe Shell file operations via IFileOperation (Recycle Bin + Undo support).
    [[nodiscard]] static core::Status DeleteToRecycleBin(std::string_view utf8_path);
    [[nodiscard]] static core::Status RecycleDirectoryContentsAndRemove(std::string_view dir_utf8);
    [[nodiscard]] static core::Result<std::vector<std::string>> ImportFilesToDesktop(
        const std::vector<std::string>& source_paths_utf8,
        bool copy_mode,
        std::string_view target_dir_utf8 = {});

    // Real Windows Clipboard integration (CF_HDROP + Preferred DropEffect + Unicode text).
    [[nodiscard]] static core::Status CopyFileToClipboard(std::string_view utf8_path, bool cut_mode);
    [[nodiscard]] static core::Status CopyTextToClipboard(std::string_view utf8_text);
    [[nodiscard]] static bool HasClipboardFiles() noexcept;
    [[nodiscard]] static core::Result<std::vector<std::string>> PasteClipboardFilesToDesktop(
        std::string_view target_dir_utf8 = {});

    // Atomic UTF-8 text persistence (.tmp + Flush + MoveFileExW replace).
    [[nodiscard]] static core::Result<std::string> ReadTextFileUtf8(std::string_view utf8_path);
    [[nodiscard]] static core::Status AtomicWriteTextFileUtf8(
        std::string_view utf8_path,
        std::string_view utf8_content);
};

} // namespace peek::platform
