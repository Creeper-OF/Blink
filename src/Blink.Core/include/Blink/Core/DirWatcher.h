#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace blink::core {

// Non-blocking background directory watcher using ReadDirectoryChangesW.
// Both Watch() and Stop() are strictly O(1) and NEVER block the UI thread
// even if a third-party mounted/network drive stalls CreateFileW or CancelIoEx.
class DirWatcher {
public:
    DirWatcher() = default;
    ~DirWatcher();

    DirWatcher(const DirWatcher&) = delete;
    DirWatcher& operator=(const DirWatcher&) = delete;

    void Watch(const std::wstring& dir_path, std::function<void()> on_change);
    void Stop();

private:
    struct State;
    std::shared_ptr<State> state_;
    std::wstring current_path_;
};

} // namespace blink::core
