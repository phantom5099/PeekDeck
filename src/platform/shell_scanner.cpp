#include "platform/shell_scanner.hpp"

#include "platform/encoding.hpp"

#include <commctrl.h>
#include <commoncontrols.h>
#include <knownfolders.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace peek::platform {

namespace {

std::wstring ToLowerCopy(std::wstring_view s) {
    std::wstring out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(towlower(ch));
    });
    return out;
}

std::wstring GetKnownFolderW(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw != nullptr) {
        UniqueCoTaskMem<wchar_t> guard(raw);
        return std::wstring(raw);
    }
    return {};
}

bool IsShortcutExtension(const std::wstring& ext_lower) {
    return ext_lower == L".lnk" || ext_lower == L".url" || ext_lower == L".exe" || ext_lower == L".appref-ms";
}

std::uint64_t HashPath64(std::wstring_view w) noexcept {
    // FNV-1a 64-bit hash so IconKey stays stable across rescans!
    std::uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : w) {
        const auto lower = static_cast<std::uint16_t>(towlower(ch));
        h ^= (lower & 0xFFU);
        h *= 1099511628211ULL;
        h ^= ((lower >> 8U) & 0xFFU);
        h *= 1099511628211ULL;
    }
    return h == 0 ? 1ULL : h;
}

} // namespace

std::string ShellScanner::GetUserDesktopDirUtf8() {
    return WideToUtf8(GetKnownFolderW(FOLDERID_Desktop));
}

std::string ShellScanner::GetPublicDesktopDirUtf8() {
    return WideToUtf8(GetKnownFolderW(FOLDERID_PublicDesktop));
}

std::string ShellScanner::GetAppDataDirUtf8() {
    const std::wstring local = GetKnownFolderW(FOLDERID_LocalAppData);
    if (local.empty()) {
        return ".";
    }
    const std::filesystem::path dir = std::filesystem::path(local) / L"PeekDeck";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return WideToUtf8(dir.wstring());
}

std::string ShellScanner::GetIsolatedSpaceDesktopDirUtf8(std::string_view storage_key_utf8) {
    if (storage_key_utf8.empty()) {
        return GetUserDesktopDirUtf8();
    }
    const std::wstring local = GetKnownFolderW(FOLDERID_LocalAppData);
    if (local.empty()) {
        return GetUserDesktopDirUtf8();
    }
    std::wstring clean_key = Utf8ToWide(storage_key_utf8);
    for (wchar_t& ch : clean_key) {
        if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
            ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            ch = L'_';
        }
    }
    const std::filesystem::path dir = std::filesystem::path(local) / L"PeekDeck" / L"IsolatedSpaces" / clean_key;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return WideToUtf8(dir.wstring());
}

std::vector<core::DeckItem> ShellScanner::ScanIsolatedDirectoryItems(
    std::string_view dir_utf8,
    std::uint64_t start_id) {
    std::vector<core::DeckItem> items;
    if (dir_utf8.empty()) {
        return items;
    }
    const std::wstring root = Utf8ToWide(dir_utf8);
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        return items;
    }

    std::uint64_t next_id = start_id;
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
        if (ec) break;
        const auto path = entry.path();
        const std::wstring fname_lower = ToLowerCopy(path.filename().wstring());
        if (fname_lower == L"desktop.ini" || fname_lower == L"thumbs.db") continue;
        const DWORD attrs = GetFileAttributesW(path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_HIDDEN) != 0) continue;

        if (auto item_res = MakeItemFromPath(WideToUtf8(path.wstring()), next_id); item_res) {
            ++next_id;
            items.push_back(std::move(*item_res));
        }
    }

    std::sort(items.begin(), items.end(), [](const core::DeckItem& a, const core::DeckItem& b) {
        return a.display_name_utf8 < b.display_name_utf8;
    });
    return items;
}

core::Result<core::DeckItem> ShellScanner::MakeItemFromPath(
    std::string_view utf8_path,
    std::uint64_t id_seed) {
    const std::wstring wpath = Utf8ToWide(utf8_path);
    const DWORD attrs = GetFileAttributesW(wpath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::ShellCom,
            core::ErrorCode::NotFound,
            "Path not found on disk"));
    }

    const std::filesystem::path p(wpath);
    const bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const std::wstring ext_lower = ToLowerCopy(p.extension().wstring());
    const std::wstring fname = p.filename().wstring();
    const std::wstring display_w =
        (!is_dir && (ext_lower == L".lnk" || ext_lower == L".url")) ? p.stem().wstring() : fname;

    const std::uint64_t stable_hash = HashPath64(wpath);

    core::DeckItem item{};
    item.id = core::ItemId{id_seed > 0 ? id_seed : stable_hash};
    item.icon_key = core::IconKey{stable_hash};
    item.display_name_utf8 = WideToUtf8(display_w);
    item.launch_path_utf8 = WideToUtf8(wpath);

    if (is_dir) {
        item.payload = core::DirectoryRefItem{item.launch_path_utf8, true};
    } else if (IsShortcutExtension(ext_lower)) {
        item.payload = core::AppShortcutItem{item.launch_path_utf8};
    } else {
        item.payload = core::RealFileItem{item.launch_path_utf8};
    }
    return item;
}

core::Result<std::vector<core::DeckItem>> ShellScanner::ScanAllDesktopItems() {
    std::vector<core::DeckItem> items;
    std::unordered_set<std::wstring> seen_names;
    std::uint64_t next_id = 1;

    const std::wstring roots[2] = {
        GetKnownFolderW(FOLDERID_Desktop),
        GetKnownFolderW(FOLDERID_PublicDesktop),
    };

    for (const auto& root : roots) {
        if (root.empty()) continue;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
            if (ec) break;
            const auto path = entry.path();
            const std::wstring fname = path.filename().wstring();
            const std::wstring fname_lower = ToLowerCopy(fname);
            if (fname_lower == L"desktop.ini" || fname_lower == L"thumbs.db") continue;

            const DWORD attrs = GetFileAttributesW(path.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_HIDDEN) != 0) continue;
            if (!seen_names.insert(fname_lower).second) continue;

            if (auto item_res = MakeItemFromPath(WideToUtf8(path.wstring()), next_id); item_res) {
                ++next_id;
                items.push_back(std::move(*item_res));
            }
        }
    }

    std::sort(items.begin(), items.end(), [](const core::DeckItem& a, const core::DeckItem& b) {
        return a.display_name_utf8 < b.display_name_utf8;
    });
    return items;
}

core::DesktopWorkspace ShellScanner::BuildDefaultWorkspace(
    const std::vector<core::DeckItem>& items,
    const core::DesktopLayoutEngine& engine,
    core::GridCell max_bounds) {
    std::vector<core::DeckItem> app_items;
    std::vector<core::DeckItem> folder_items;
    std::vector<core::DeckItem> file_items;

    for (const auto& item : items) {
        if (std::holds_alternative<core::DirectoryRefItem>(item.payload)) {
            folder_items.push_back(item);
        } else if (std::holds_alternative<core::AppShortcutItem>(item.payload)) {
            app_items.push_back(item);
        } else {
            file_items.push_back(item);
        }
    }

    core::DesktopWorkspace ws{};
    std::int32_t col = 0;
    auto push_deck = [&](std::string title, std::vector<core::DeckItem>&& group) {
        if (group.empty()) return;
        const core::GridCell pos = engine.FindNearestFreeCell(ws, {col, 0}, 2, 2, max_bounds);
        core::FolderDeck deck{};
        deck.id = core::DeckId{ws.next_deck_id++};
        deck.title_utf8 = std::move(title);
        deck.kind = core::DeckKind::VirtualGroup;
        deck.grid_col = pos.col;
        deck.grid_row = pos.row;
        deck.col_span = 2;
        deck.row_span = 2;
        deck.items = std::move(group);
        ws.decks.push_back(std::move(deck));
        col += 2;
    };

    if (app_items.size() > 16) {
        std::vector<core::DeckItem> first(
            std::make_move_iterator(app_items.begin()),
            std::make_move_iterator(app_items.begin() + 16));
        std::vector<core::DeckItem> rest(
            std::make_move_iterator(app_items.begin() + 16),
            std::make_move_iterator(app_items.end()));
        push_deck("常用应用", std::move(first));
        push_deck("更多应用", std::move(rest));
    } else {
        push_deck("常用应用", std::move(app_items));
    }

    push_deck("桌面文件夹", std::move(folder_items));
    push_deck("文档与文件", std::move(file_items));

    if (ws.decks.empty() && ws.standalone_items.empty()) {
        core::DeckItem notepad{};
        notepad.id = core::ItemId{1};
        notepad.icon_key = core::IconKey{HashPath64(L"C:\\Windows\\System32\\notepad.exe")};
        notepad.display_name_utf8 = "记事本";
        notepad.launch_path_utf8 = "C:\\Windows\\System32\\notepad.exe";
        notepad.payload = core::AppShortcutItem{notepad.launch_path_utf8};
        ws.standalone_items.push_back({0, 0, std::move(notepad)});
    }
    return ws;
}

core::Result<UniqueHbitmap> ShellScanner::ExtractShellIconBitmap(
    std::string_view utf8_path,
    int icon_size_px) {
    const std::wstring wpath = Utf8ToWide(utf8_path);
    if (wpath.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::ShellCom,
            core::ErrorCode::InvalidArgument,
            "Empty path for icon extraction"));
    }

    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(wpath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_SYSICONINDEX) != 0) {
        const int list_type = icon_size_px > 48 ? SHIL_JUMBO : SHIL_EXTRALARGE;
        ComPtr<IImageList> img_list;
        HRESULT hr = SHGetImageList(list_type, IID_PPV_ARGS(&img_list));
        if (FAILED(hr)) {
            hr = SHGetImageList(SHIL_EXTRALARGE, IID_PPV_ARGS(&img_list));
        }
        if (SUCCEEDED(hr) && img_list) {
            HICON raw_icon = nullptr;
            if (SUCCEEDED(img_list->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &raw_icon)) && raw_icon != nullptr) {
                UniqueHicon icon_guard(raw_icon);

                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = icon_size_px;
                bmi.bmiHeader.biHeight = -icon_size_px;
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;

                void* bits = nullptr;
                HDC screen_dc = GetDC(nullptr);
                HBITMAP dib = CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
                if (dib != nullptr && bits != nullptr) {
                    std::memset(bits, 0, static_cast<std::size_t>(icon_size_px) * static_cast<std::size_t>(icon_size_px) * 4U);
                    HDC mem_dc = CreateCompatibleDC(screen_dc);
                    HGDIOBJ old_obj = SelectObject(mem_dc, dib);
                    DrawIconEx(mem_dc, 0, 0, icon_guard.get(), icon_size_px, icon_size_px, 0, nullptr, DI_NORMAL);
                    SelectObject(mem_dc, old_obj);
                    DeleteDC(mem_dc);
                    ReleaseDC(nullptr, screen_dc);
                    return UniqueHbitmap(dib);
                }
                if (dib != nullptr) DeleteObject(dib);
                ReleaseDC(nullptr, screen_dc);
            }
        }
    }

    ComPtr<IShellItemImageFactory> factory;
    HRESULT hr = SHCreateItemFromParsingName(wpath.c_str(), nullptr, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "SHCreateItemFromParsingName failed"));
    }

    HBITMAP raw_bmp = nullptr;
    const SIZE sz{icon_size_px, icon_size_px};
    hr = factory->GetImage(sz, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &raw_bmp);
    if (FAILED(hr) || raw_bmp == nullptr) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "IShellItemImageFactory::GetImage failed"));
    }
    return UniqueHbitmap(raw_bmp);
}

core::Status ShellScanner::LaunchItem(std::string_view utf8_path) {
    const std::wstring wpath = Utf8ToWide(utf8_path);
    if (wpath.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::ShellCom,
            core::ErrorCode::InvalidArgument,
            "Empty launch path"));
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"open";
    sei.lpFile = wpath.c_str();
    sei.nShow = SW_SHOWNORMAL;

    if (!ShellExecuteExW(&sei)) {
        return std::unexpected(LastWin32Error("ShellExecuteExW failed"));
    }
    return {};
}

core::Status ShellScanner::ShowProperties(HWND owner_hwnd, std::string_view utf8_path) {
    const std::wstring wpath = Utf8ToWide(utf8_path);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_INVOKEIDLIST;
    sei.hwnd = owner_hwnd;
    sei.lpVerb = L"properties";
    sei.lpFile = wpath.c_str();
    sei.nShow = SW_SHOW;
    if (!ShellExecuteExW(&sei)) {
        return std::unexpected(LastWin32Error("ShellExecuteExW(properties) failed"));
    }
    return {};
}

core::Status ShellScanner::OpenInExplorer(std::string_view utf8_dir) {
    return LaunchItem(utf8_dir);
}

core::Status ShellScanner::OpenTerminalAtDesktop() {
    return OpenTerminalAtDesktop({});
}

core::Status ShellScanner::OpenTerminalAtDesktop(std::string_view target_dir_utf8) {
    const std::wstring desk = target_dir_utf8.empty()
        ? GetKnownFolderW(FOLDERID_Desktop)
        : Utf8ToWide(target_dir_utf8);
    if (!target_dir_utf8.empty() && !desk.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(desk, ec);
    }
    const std::wstring params = L"-d \"" + desk + L"\"";

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"open";
    sei.lpFile = L"wt.exe";
    sei.lpParameters = params.c_str();
    sei.lpDirectory = desk.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&sei)) {
        return {};
    }

    // Fallback to PowerShell if Windows Terminal is not installed
    sei.lpFile = L"powershell.exe";
    sei.lpParameters = nullptr;
    if (!ShellExecuteExW(&sei)) {
        return std::unexpected(LastWin32Error("Failed to open terminal"));
    }
    return {};
}

core::Status ShellScanner::OpenWindowsSettings(std::string_view uri_utf8) {
    return LaunchItem(uri_utf8);
}

core::Result<std::string> ShellScanner::CreateNewDesktopFolder(
    std::string_view base_name_utf8,
    std::string_view target_dir_utf8) {
    const std::wstring desk = target_dir_utf8.empty()
        ? GetKnownFolderW(FOLDERID_Desktop)
        : Utf8ToWide(target_dir_utf8);
    if (desk.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::ShellCom,
            core::ErrorCode::NotFound,
            "Desktop folder not found"));
    }
    std::error_code mk_ec;
    std::filesystem::create_directories(desk, mk_ec);

    const std::wstring base = Utf8ToWide(base_name_utf8);
    std::filesystem::path candidate = std::filesystem::path(desk) / base;
    for (int idx = 2; std::filesystem::exists(candidate); ++idx) {
        candidate = std::filesystem::path(desk) / (base + L" (" + std::to_wstring(idx) + L")");
    }

    std::error_code ec;
    if (!std::filesystem::create_directory(candidate, ec) || ec) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::SystemCallFailed,
            "Failed to create directory on desktop"));
    }
    return WideToUtf8(candidate.wstring());
}

core::Result<std::string> ShellScanner::CreateNewDesktopFile(
    std::string_view base_name_utf8,
    std::string_view ext_utf8,
    std::string_view target_dir_utf8) {
    const std::wstring desk = target_dir_utf8.empty()
        ? GetKnownFolderW(FOLDERID_Desktop)
        : Utf8ToWide(target_dir_utf8);
    if (desk.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::ShellCom,
            core::ErrorCode::NotFound,
            "Desktop folder not found"));
    }
    std::error_code mk_ec;
    std::filesystem::create_directories(desk, mk_ec);

    const std::wstring base = Utf8ToWide(base_name_utf8);
    const std::wstring ext = Utf8ToWide(ext_utf8);
    std::filesystem::path candidate = std::filesystem::path(desk) / (base + ext);
    for (int idx = 2; std::filesystem::exists(candidate); ++idx) {
        candidate = std::filesystem::path(desk) / (base + L" (" + std::to_wstring(idx) + L")" + ext);
    }

    UniqueHandle file(CreateFileW(
        candidate.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!file || file.get() == INVALID_HANDLE_VALUE) {
        return std::unexpected(LastWin32Error("CreateFileW failed for new desktop file"));
    }
    return WideToUtf8(candidate.wstring());
}

core::Status ShellScanner::DeleteToRecycleBin(std::string_view utf8_path) {
    const std::wstring wpath = Utf8ToWide(utf8_path);
    ComPtr<IFileOperation> file_op;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&file_op));
    if (FAILED(hr)) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "CoCreateInstance(IFileOperation) failed"));
    }

    file_op->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT);

    ComPtr<IShellItem> item;
    hr = SHCreateItemFromParsingName(wpath.c_str(), nullptr, IID_PPV_ARGS(&item));
    if (FAILED(hr)) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "SHCreateItemFromParsingName failed"));
    }

    hr = file_op->DeleteItem(item.Get(), nullptr);
    if (FAILED(hr)) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "IFileOperation::DeleteItem failed"));
    }

    hr = file_op->PerformOperations();
    if (FAILED(hr)) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "IFileOperation::PerformOperations failed"));
    }
    return {};
}

core::Status ShellScanner::RecycleDirectoryContentsAndRemove(std::string_view dir_utf8) {
    if (dir_utf8.empty()) {
        return {};
    }
    const std::filesystem::path root(Utf8ToWide(dir_utf8));
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) {
        return {};
    }

    std::vector<std::wstring> children;
    for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
        if (ec) break;
        children.push_back(entry.path().wstring());
    }

    if (!children.empty()) {
        ComPtr<IFileOperation> file_op;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&file_op))) && file_op) {
            file_op->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT);
            bool any_queued = false;
            for (const auto& cw : children) {
                ComPtr<IShellItem> item;
                if (SUCCEEDED(SHCreateItemFromParsingName(cw.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
                    if (SUCCEEDED(file_op->DeleteItem(item.Get(), nullptr))) {
                        any_queued = true;
                    }
                }
            }
            if (any_queued) {
                (void)file_op->PerformOperations();
            }
        }
    }

    std::filesystem::remove_all(root, ec);
    return {};
}

core::Result<std::vector<std::string>> ShellScanner::ImportFilesToDesktop(
    const std::vector<std::string>& source_paths_utf8,
    bool copy_mode,
    std::string_view target_dir_utf8) {
    const std::wstring desk_w = target_dir_utf8.empty()
        ? GetKnownFolderW(FOLDERID_Desktop)
        : Utf8ToWide(target_dir_utf8);
    if (desk_w.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::ShellCom,
            core::ErrorCode::NotFound,
            "Desktop path unavailable"));
    }
    std::error_code mk_ec;
    std::filesystem::create_directories(desk_w, mk_ec);

    ComPtr<IFileOperation> file_op;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&file_op));
    if (FAILED(hr)) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "CoCreateInstance(IFileOperation) failed"));
    }

    file_op->SetOperationFlags(FOF_ALLOWUNDO | FOF_RENAMEONCOLLISION | FOF_NOCONFIRMMKDIR);

    ComPtr<IShellItem> dest_folder;
    hr = SHCreateItemFromParsingName(desk_w.c_str(), nullptr, IID_PPV_ARGS(&dest_folder));
    if (FAILED(hr)) {
        return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "Create desktop IShellItem failed"));
    }

    std::vector<std::string> imported_paths;
    bool has_ops = false;
    const std::wstring desk_lower = ToLowerCopy(desk_w);

    for (const auto& src_utf8 : source_paths_utf8) {
        const std::wstring src_w = Utf8ToWide(src_utf8);
        const std::filesystem::path src_p(src_w);
        const std::wstring parent_lower = ToLowerCopy(src_p.parent_path().wstring());
        if (parent_lower == desk_lower) {
            // Already on user desktop: just return its path so UI can place it at drop target.
            imported_paths.push_back(src_utf8);
            continue;
        }

        ComPtr<IShellItem> src_item;
        if (FAILED(SHCreateItemFromParsingName(src_w.c_str(), nullptr, IID_PPV_ARGS(&src_item)))) {
            continue;
        }

        const HRESULT op_hr = copy_mode
            ? file_op->CopyItem(src_item.Get(), dest_folder.Get(), nullptr, nullptr)
            : file_op->MoveItem(src_item.Get(), dest_folder.Get(), nullptr, nullptr);
        if (SUCCEEDED(op_hr)) {
            has_ops = true;
            const std::filesystem::path expected = std::filesystem::path(desk_w) / src_p.filename();
            imported_paths.push_back(WideToUtf8(expected.wstring()));
        }
    }

    if (has_ops) {
        hr = file_op->PerformOperations();
        if (FAILED(hr)) {
            return std::unexpected(HrToError(hr, core::ErrorDomain::ShellCom, "IFileOperation import failed"));
        }
    }
    return imported_paths;
}

core::Status ShellScanner::CopyFileToClipboard(std::string_view utf8_path, bool cut_mode) {
    const std::wstring wpath = Utf8ToWide(utf8_path);
    if (wpath.empty()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::PlatformWin32,
            core::ErrorCode::InvalidArgument,
            "Empty path for clipboard copy"));
    }

    const std::size_t bytes = sizeof(DROPFILES) + (wpath.size() + 2U) * sizeof(wchar_t);
    HGLOBAL hdrop_mem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (hdrop_mem == nullptr) {
        return std::unexpected(LastWin32Error("GlobalAlloc(DROPFILES) failed"));
    }

    auto* df = static_cast<DROPFILES*>(GlobalLock(hdrop_mem));
    if (df == nullptr) {
        GlobalFree(hdrop_mem);
        return std::unexpected(LastWin32Error("GlobalLock(DROPFILES) failed"));
    }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    auto* dest_w = reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(df) + sizeof(DROPFILES));
    std::memcpy(dest_w, wpath.c_str(), (wpath.size() + 1U) * sizeof(wchar_t));
    dest_w[wpath.size() + 1U] = L'\0';
    GlobalUnlock(hdrop_mem);

    HGLOBAL effect_mem = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (effect_mem != nullptr) {
        if (auto* eff = static_cast<DWORD*>(GlobalLock(effect_mem)); eff != nullptr) {
            *eff = cut_mode ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
            GlobalUnlock(effect_mem);
        }
    }

    if (!OpenClipboard(nullptr)) {
        GlobalFree(hdrop_mem);
        if (effect_mem != nullptr) GlobalFree(effect_mem);
        return std::unexpected(LastWin32Error("OpenClipboard failed"));
    }

    EmptyClipboard();
    if (SetClipboardData(CF_HDROP, hdrop_mem) == nullptr) {
        GlobalFree(hdrop_mem);
    }
    if (effect_mem != nullptr) {
        const UINT cf_effect = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
        if (cf_effect == 0 || SetClipboardData(cf_effect, effect_mem) == nullptr) {
            GlobalFree(effect_mem);
        }
    }
    CloseClipboard();
    return {};
}

core::Status ShellScanner::CopyTextToClipboard(std::string_view utf8_text) {
    const std::wstring w = Utf8ToWide(utf8_text);
    const std::size_t bytes = (w.size() + 1U) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem == nullptr) {
        return std::unexpected(LastWin32Error("GlobalAlloc(CF_UNICODETEXT) failed"));
    }
    if (auto* dst = static_cast<wchar_t*>(GlobalLock(mem)); dst != nullptr) {
        std::memcpy(dst, w.c_str(), bytes);
        GlobalUnlock(mem);
    }
    if (!OpenClipboard(nullptr)) {
        GlobalFree(mem);
        return std::unexpected(LastWin32Error("OpenClipboard failed"));
    }
    EmptyClipboard();
    if (SetClipboardData(CF_UNICODETEXT, mem) == nullptr) {
        GlobalFree(mem);
    }
    CloseClipboard();
    return {};
}

bool ShellScanner::HasClipboardFiles() noexcept {
    return IsClipboardFormatAvailable(CF_HDROP) != FALSE;
}

core::Result<std::vector<std::string>> ShellScanner::PasteClipboardFilesToDesktop(
    std::string_view target_dir_utf8) {
    if (!IsClipboardFormatAvailable(CF_HDROP) || !OpenClipboard(nullptr)) {
        return std::vector<std::string>{};
    }

    std::vector<std::string> files;
    bool copy_mode = true;

    const UINT cf_effect = RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT);
    if (cf_effect != 0 && IsClipboardFormatAvailable(cf_effect)) {
        if (HANDLE heff = GetClipboardData(cf_effect); heff != nullptr) {
            if (const auto* eff = static_cast<const DWORD*>(GlobalLock(heff)); eff != nullptr) {
                copy_mode = ((*eff & DROPEFFECT_MOVE) == 0);
                GlobalUnlock(heff);
            }
        }
    }

    if (HANDLE hdata = GetClipboardData(CF_HDROP); hdata != nullptr) {
        if (auto hdrop = static_cast<HDROP>(GlobalLock(hdata)); hdrop != nullptr) {
            const UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFU, nullptr, 0);
            files.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
                if (len > 0) {
                    std::wstring buf(len + 1U, L'\0');
                    if (DragQueryFileW(hdrop, i, buf.data(), len + 1U) > 0) {
                        buf.resize(len);
                        files.push_back(WideToUtf8(buf));
                    }
                }
            }
            GlobalUnlock(hdata);
        }
    }
    CloseClipboard();

    if (files.empty()) {
        return files;
    }
    return ImportFilesToDesktop(files, copy_mode, target_dir_utf8);
}

core::Result<std::string> ShellScanner::ReadTextFileUtf8(std::string_view utf8_path) {
    const std::wstring wpath = Utf8ToWide(utf8_path);
    std::ifstream ifs(wpath, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        return std::unexpected(core::Error::Make(
            core::ErrorDomain::Config,
            core::ErrorCode::NotFound,
            "Config file not found"));
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

core::Status ShellScanner::AtomicWriteTextFileUtf8(
    std::string_view utf8_path,
    std::string_view utf8_content) {
    const std::wstring wpath = Utf8ToWide(utf8_path);
    const std::wstring tmp_path = wpath + L".tmp";

    {
        UniqueHandle file(CreateFileW(
            tmp_path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr));
        if (!file || file.get() == INVALID_HANDLE_VALUE) {
            return std::unexpected(LastWin32Error("CreateFileW(.tmp) failed"));
        }

        DWORD written = 0;
        if (!utf8_content.empty() &&
            !WriteFile(
                file.get(),
                utf8_content.data(),
                static_cast<DWORD>(utf8_content.size()),
                &written,
                nullptr)) {
            return std::unexpected(LastWin32Error("WriteFile(.tmp) failed"));
        }
        FlushFileBuffers(file.get());
    }

    if (!MoveFileExW(
            tmp_path.c_str(),
            wpath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path.c_str());
        return std::unexpected(LastWin32Error("MoveFileExW atomic replace failed"));
    }
    return {};
}

} // namespace peek::platform
