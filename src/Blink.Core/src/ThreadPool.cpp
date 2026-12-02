#include "Blink/Core/ThreadPool.h"

#include <algorithm>
#include <windows.h>

namespace blink::core {

ThreadPool::ThreadPool(uint32_t worker_count) {
    if (worker_count == 0) {
        const uint32_t hw = std::thread::hardware_concurrency();
        worker_count = std::clamp(hw == 0 ? 4u : hw, 2u, 32u);
    }
    workers_.reserve(worker_count);
    for (uint32_t i = 0; i < worker_count; ++i) {
        workers_.emplace_back([this, i]() { WorkerLoop(i); });
    }
}

ThreadPool::~ThreadPool() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    cv_.notify_all();
    for (auto& t : workers_) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void ThreadPool::Post(TaskLane lane, std::function<void()> task) {
    if (!task) return;
    {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        queues_[static_cast<size_t>(lane)].push_back(std::move(task));
    }
    cv_.notify_one();
}

void ThreadPool::ParallelFor(
    TaskLane lane,
    size_t count,
    size_t min_chunk,
    const std::function<void(size_t begin, size_t end, uint32_t worker_idx)>& body) {
    if (count == 0) return;
    const size_t chunk_min = std::max<size_t>(1, min_chunk);
    const size_t max_tasks = std::min<size_t>(
        workers_.size() + 1,
        (count + chunk_min - 1) / chunk_min);

    if (max_tasks <= 1) {
        body(0, count, 0);
        return;
    }

    const size_t chunk = (count + max_tasks - 1) / max_tasks;
    std::vector<std::future<void>> futures;
    futures.reserve(max_tasks - 1);

    for (size_t i = 1; i < max_tasks; ++i) {
        const size_t begin = i * chunk;
        if (begin >= count) break;
        const size_t end = std::min(count, begin + chunk);
        const uint32_t slot = static_cast<uint32_t>(i);
        futures.push_back(Submit(lane, [&body, begin, end, slot]() {
            body(begin, end, slot);
        }));
    }

    // Calling thread participates in chunk 0 for zero-waste latency.
    body(0, std::min(count, chunk), 0);

    for (auto& f : futures) {
        f.get();
    }
}

void ThreadPool::WorkerLoop(uint32_t worker_index) {
    wchar_t name[32];
    swprintf_s(name, L"BlinkWorker-%u", worker_index);
    SetThreadDescription(GetCurrentThread(), name);

    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this]() {
                return stopping_ ||
                       !queues_[0].empty() ||
                       !queues_[1].empty() ||
                       !queues_[2].empty();
            });
            if (stopping_ && queues_[0].empty() && queues_[1].empty() && queues_[2].empty()) {
                return;
            }
            for (auto& q : queues_) {
                if (!q.empty()) {
                    task = std::move(q.front());
                    q.pop_front();
                    break;
                }
            }
        }
        if (task) {
            task();
            completed_.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

} // namespace blink::core
