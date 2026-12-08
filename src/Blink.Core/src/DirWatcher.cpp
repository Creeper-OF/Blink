#include "Blink/Core/DirWatcher.h"
#include "Blink/Core/FileBrowser.h"

#include <mutex>
#include <thread>
#include <vector>
#include <windows.h>

namespace blink::core {

struct DirWatcher::State {
    std::atomic<bool> stop{false};
    std::mutex handle_mu;
    HANDLE dir_handle = INVALID_HANDLE_VALUE;
    HANDLE stop_event = nullptr;
};

DirWatcher::~DirWatcher() {
    Stop();
}

void DirWatcher::Stop() {
    current_path_.clear();
    if (!state_) return;
    auto st = std::move(state_);
    st->stop.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lk(st->handle_mu);
    if (st->stop_event) {
        SetEvent(st->stop_event);
    }
    if (st->dir_handle != INVALID_HANDLE_VALUE) {
        CancelIoEx(st->dir_handle, nullptr);
    }
    // Never join() on UI thread: a hung FUSE/SMB driver can ignore CancelIoEx for 30s+.
    // The detached worker owns `st` and cleans up its handles as soon as the kernel returns.
}

void DirWatcher::Watch(const std::wstring& dir_path, std::function<void()> on_change) {
    const std::wstring norm = NormalizeDirectoryPath(dir_path);
    if (state_ && !state_->stop.load(std::memory_order_acquire) &&
        ToLowerFast(norm) == ToLowerFast(current_path_)) {
        return;
    }

    Stop();
    if (norm.empty() || !on_change || IsPotentiallySlowOrVirtualPath(norm)) return;

    auto st = std::make_shared<State>();
    st->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!st->stop_event) return;

    state_ = st;
    current_path_ = norm;

    std::thread([st, norm, cb = std::move(on_change)]() {
        HANDLE hdir = CreateFileW(
            norm.c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (hdir == INVALID_HANDLE_VALUE) {
            std::lock_guard<std::mutex> lk(st->handle_mu);
            if (st->stop_event) { CloseHandle(st->stop_event); st->stop_event = nullptr; }
            return;
        }
        {
            std::lock_guard<std::mutex> lk(st->handle_mu);
            st->dir_handle = hdir;
            if (st->stop.load(std::memory_order_acquire)) {
                CloseHandle(hdir);
                st->dir_handle = INVALID_HANDLE_VALUE;
                if (st->stop_event) { CloseHandle(st->stop_event); st->stop_event = nullptr; }
                return;
            }
        }

        HANDLE hevt_io = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (hevt_io) {
            alignas(DWORD) std::vector<uint8_t> buf(16384);
            constexpr DWORD kNotifyFilter =
                FILE_NOTIFY_CHANGE_FILE_NAME |
                FILE_NOTIFY_CHANGE_DIR_NAME |
                FILE_NOTIFY_CHANGE_SIZE |
                FILE_NOTIFY_CHANGE_LAST_WRITE |
                FILE_NOTIFY_CHANGE_ATTRIBUTES;

            HANDLE waits[2] = {st->stop_event, hevt_io};
            while (!st->stop.load(std::memory_order_acquire)) {
                ResetEvent(hevt_io);
                OVERLAPPED ov{};
                ov.hEvent = hevt_io;
                DWORD bytes = 0;

                const BOOL ok = ReadDirectoryChangesW(
                    hdir, buf.data(), static_cast<DWORD>(buf.size()),
                    FALSE, kNotifyFilter, &bytes, &ov, nullptr);
                if (!ok) break;

                const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                if (wr == WAIT_OBJECT_0 || st->stop.load(std::memory_order_acquire)) {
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
                if (!GetOverlappedResult(hdir, &ov, &transferred, FALSE)) break;

                if (WaitForSingleObject(st->stop_event, 160) == WAIT_OBJECT_0) break;
                if (!st->stop.load(std::memory_order_acquire)) cb();
            }
            CloseHandle(hevt_io);
        }

        std::lock_guard<std::mutex> lk(st->handle_mu);
        if (st->dir_handle != INVALID_HANDLE_VALUE) {
            CloseHandle(st->dir_handle);
            st->dir_handle = INVALID_HANDLE_VALUE;
        }
        if (st->stop_event) {
            CloseHandle(st->stop_event);
            st->stop_event = nullptr;
        }
    }).detach();
}

} // namespace blink::core
