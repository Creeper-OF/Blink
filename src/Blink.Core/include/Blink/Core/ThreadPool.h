#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace blink::core {

enum class TaskLane : uint8_t {
    Realtime = 0,     // Search queries, active folder listing, immediate UI preview
    BackgroundUi = 1, // Thumbnails, folder size rollups, metadata
    HeavyIo = 2       // File copy/move/delete, remote transfers
};

class ThreadPool final {
public:
    explicit ThreadPool(uint32_t worker_count = 0);
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    void Post(TaskLane lane, std::function<void()> task);

    template <typename Fn>
    auto Submit(TaskLane lane, Fn&& fn) -> std::future<std::invoke_result_t<Fn>> {
        using Result = std::invoke_result_t<Fn>;
        auto pkg = std::make_shared<std::packaged_task<Result()>>(std::forward<Fn>(fn));
        auto fut = pkg->get_future();
        Post(lane, [pkg = std::move(pkg)]() mutable { (*pkg)(); });
        return fut;
    }

    // Parallel range execution for multi-core SIMD search & aggregation.
    void ParallelFor(TaskLane lane, size_t count, size_t min_chunk,
                     const std::function<void(size_t begin, size_t end, uint32_t worker_idx)>& body);

    uint32_t WorkerCount() const noexcept { return static_cast<uint32_t>(workers_.size()); }
    uint64_t CompletedCount() const noexcept { return completed_.load(std::memory_order_relaxed); }

private:
    void WorkerLoop(uint32_t worker_index);

    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queues_[3];
    bool stopping_ = false;
    std::atomic<uint64_t> completed_{0};
};

} // namespace blink::core
