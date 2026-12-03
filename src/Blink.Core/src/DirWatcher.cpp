#include "Blink/Core/DirWatcher.h"
#include "Blink/Core/FileBrowser.h"

#include <vector>
#include <windows.h>

namespace blink::core {

DirWatcher::~DirWatcher() {
    Stop();
}

void DirWatcher::Stop() {
    running_.store(false, std::memory_order_release);
    if (stop_event_) {
        SetEvent(static_cast<HANDLE>(stop_event_));
    }
    if (dir_handle_ && dir_handle_ != INVALID_HANDLE_VALUE) {
        CancelIoEx(static_cast<HANDLE>(dir_handle_), nullptr);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    if (dir_handle_ && dir_handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(dir_handle_));
    }
    if (stop_event_) {
        CloseHandle(static_cast<HANDLE>(stop_event_));
    }
    dir_handle_ = nullptr;
    stop_event_ = nullptr;
    current_path_.clear();
}

void DirWatcher::Watch(const std::wstring& dir_path, std::function<void()> on_change) {
    const std::wstring norm = NormalizeDirectoryPath(dir_path);
    if (running_.load(std::memory_order_acquire) &&
        ToLowerFast(norm) == ToLowerFast(current_path_)) {
        return; // Already watching this exact directory
    }

    Stop();
    if (norm.empty() || !on_change) return;

    HANDLE hdir = CreateFileW(
        norm.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr);
    if (hdir == INVALID_HANDLE_VALUE) return;

    HANDLE hevt_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!hevt_stop) {
        CloseHandle(hdir);
        return;
    }

    current_path_ = norm;
    dir_handle_ = hdir;
    stop_event_ = hevt_stop;
    running_.store(true, std::memory_order_release);

    worker_ = std::thread([this, hdir, hevt_stop, cb = std::move(on_change)]() {
        HANDLE hevt_io = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hevt_io) return;

        alignas(DWORD) std::vector<uint8_t> buf(16384);
        constexpr DWORD kNotifyFilter =
            FILE_NOTIFY_CHANGE_FILE_NAME |
            FILE_NOTIFY_CHANGE_DIR_NAME |
            FILE_NOTIFY_CHANGE_SIZE |
            FILE_NOTIFY_CHANGE_LAST_WRITE |
            FILE_NOTIFY_CHANGE_ATTRIBUTES;

        HANDLE waits[2] = {hevt_stop, hevt_io};

        while (running_.load(std::memory_order_acquire)) {
            ResetEvent(hevt_io);
            OVERLAPPED ov{};
            ov.hEvent = hevt_io;
            DWORD bytes = 0;

            const BOOL ok = ReadDirectoryChangesW(
                hdir,
                buf.data(),
                static_cast<DWORD>(buf.size()),
                FALSE,
                kNotifyFilter,
                &bytes,
                &ov,
                nullptr);
            if (!ok) break;

            const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (wr == WAIT_OBJECT_0 || !running_.load(std::memory_order_acquire)) {
                CancelIoEx(hdir, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(hdir, &ov, &dummy, TRUE);
                break;
            }
            if (wr != WAIT_OBJECT_0 + 1) {
                CancelIoEx(hdir, &ov);
                DWORD dummy = 0;
                GetOverlappedResult(hdir, &ov, &dummy, TRUE);
                break;
            }

            DWORD transferred = 0;
            if (!GetOverlappedResult(hdir, &ov, &transferred, FALSE)) {
                break;
            }

            // 160 ms debounce so multi-file bursts (e.g. git checkout / extract) coalesce cleanly
            if (WaitForSingleObject(hevt_stop, 160) == WAIT_OBJECT_0) {
                break;
            }
            if (running_.load(std::memory_order_acquire)) {
                cb();
            }
        }
        CloseHandle(hevt_io);
    });
}

} // namespace blink::core
