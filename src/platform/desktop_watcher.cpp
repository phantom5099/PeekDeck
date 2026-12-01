#include "platform/desktop_watcher.hpp"

#include "platform/encoding.hpp"

#include <vector>

namespace peek::platform {

DesktopWatcher::~DesktopWatcher() {
    Stop();
}

void DesktopWatcher::Start(HWND notify_hwnd, UINT notify_msg, std::string user_desktop_utf8) {
    Stop();
    if (notify_hwnd == nullptr || user_desktop_utf8.empty()) {
        return;
    }

    stop_event_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stop_event_) {
        return;
    }

    HANDLE stop_h = stop_event_.get();
    const std::wstring dir_w = Utf8ToWide(user_desktop_utf8);

    worker_ = std::jthread([notify_hwnd, notify_msg, dir_w, stop_h]() {
        UniqueHandle dir_handle(CreateFileW(
            dir_w.c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr));
        if (!dir_handle || dir_handle.get() == INVALID_HANDLE_VALUE) {
            return;
        }

        UniqueHandle io_event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!io_event) {
            return;
        }

        std::vector<BYTE> buffer(16384U);
        constexpr DWORD kFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;

        for (;;) {
            ResetEvent(io_event.get());
            OVERLAPPED ov{};
            ov.hEvent = io_event.get();

            DWORD bytes_returned = 0;
            if (!ReadDirectoryChangesW(
                    dir_handle.get(),
                    buffer.data(),
                    static_cast<DWORD>(buffer.size()),
                    FALSE,
                    kFilter,
                    &bytes_returned,
                    &ov,
                    nullptr)) {
                break;
            }

            HANDLE handles[2] = {stop_h, io_event.get()};
            const DWORD wait_res = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            if (wait_res == WAIT_OBJECT_0) {
                CancelIo(dir_handle.get());
                break;
            }
            if (wait_res != WAIT_OBJECT_0 + 1) {
                break;
            }

            if (GetOverlappedResult(dir_handle.get(), &ov, &bytes_returned, FALSE)) {
                // Debounce rapid filesystem bursts (e.g. file downloads / batch copy)
                if (WaitForSingleObject(stop_h, 250) == WAIT_OBJECT_0) {
                    break;
                }
                if (IsWindow(notify_hwnd)) {
                    PostMessageW(notify_hwnd, notify_msg, 0, 0);
                }
            }
        }
    });
}

void DesktopWatcher::Stop() noexcept {
    if (stop_event_) {
        SetEvent(stop_event_.get());
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    stop_event_.reset();
}

} // namespace peek::platform
