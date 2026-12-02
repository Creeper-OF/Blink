#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace blink::core {

// Lightweight overlapped ReadDirectoryChangesW watcher with automatic burst debouncing.
// Zero CPU when idle; Stop() cancels pending I/O and joins cleanly in <1 ms.
class DirWatcher final {
public:
    DirWatcher() = default;
    ~DirWatcher();

    DirWatcher(const DirWatcher&) = delete;
    DirWatcher& operator=(const DirWatcher&) = delete;

    // Starts watching a single local directory (non-recursive).
    // Passing an empty path stops any active watch.
    void Watch(const std::wstring& dir_path, std::function<void()> on_change);
    void Stop();

    const std::wstring& CurrentPath() const noexcept { return current_path_; }

private:
    std::wstring current_path_;
    void* dir_handle_ = nullptr;
    void* stop_event_ = nullptr;
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace blink::core
