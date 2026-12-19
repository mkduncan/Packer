// Persistent worker pool reused across candidate batches within stream rebuilders,
// avoiding per-batch OS thread creation from std::async while propagating any worker
// exception back to the caller thread (D-07, Q8).
#pragma once

#include "core/async.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace packer::transforms {

class BatchPool {
public:
    explicit BatchPool(unsigned threads) : max_workers_(threads > 1 ? std::min(threads - 1, 16u) : 0u) {}

    ~BatchPool() {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_)
            if (t.joinable())
                t.join();
    }

    BatchPool(const BatchPool&) = delete;
    BatchPool& operator=(const BatchPool&) = delete;

    // Runs fn(0)..fn(count-1), executing k=0 on the calling thread and k=1..count-1
    // across the pool, returning once every task in the batch has finished. Any
    // exception thrown on a worker or caller thread is caught, workers are drained,
    // and the first exception is rethrown on the calling thread.
    void run(std::size_t count, const std::function<void(std::size_t)>& fn) {
        if (count <= 1 || max_workers_ == 0) {
            for (std::size_t k = 0; k < count; ++k)
                fn(k);
            return;
        }
        ensure_started();
        {
            std::lock_guard lock(mu_);
            fn_ = &fn;
            exc_ = nullptr;
            next_.store(1, std::memory_order_relaxed);
            total_ = count;
            active_ = workers_.size();
            ++generation_;
        }
        cv_.notify_all();

        std::exception_ptr caller_exc;
        try {
            fn(0);
            for (;;) {
                const std::size_t k = next_.fetch_add(1, std::memory_order_relaxed);
                if (k >= count)
                    break;
                fn(k);
            }
        } catch (...) {
            caller_exc = std::current_exception();
            // Stop remaining workers from picking up further items.
            next_.store(count, std::memory_order_relaxed);
        }

        std::exception_ptr to_rethrow;
        {
            std::unique_lock lock(mu_);
            done_cv_.wait(lock, [&] { return active_ == 0; });
            fn_ = nullptr;
            to_rethrow = caller_exc ? caller_exc : exc_;
            exc_ = nullptr;
        }
        if (to_rethrow)
            std::rethrow_exception(to_rethrow);
    }

private:
    void ensure_started() {
        if (!workers_.empty() || max_workers_ == 0)
            return;
        workers_.reserve(max_workers_);
        for (unsigned w = 0; w < max_workers_; ++w) {
            workers_.push_back(start_thread([this] {
                std::uint64_t seen = 0;
                for (;;) {
                    const std::function<void(std::size_t)>* fn = nullptr;
                    std::size_t total = 0;
                    {
                        std::unique_lock lock(mu_);
                        cv_.wait(lock, [&] { return stop_ || generation_ != seen; });
                        if (stop_)
                            return;
                        seen = generation_;
                        fn = fn_;
                        total = total_;
                    }
                    std::exception_ptr worker_exc;
                    try {
                        for (;;) {
                            const std::size_t k = next_.fetch_add(1, std::memory_order_relaxed);
                            if (k >= total)
                                break;
                            (*fn)(k);
                        }
                    } catch (...) {
                        worker_exc = std::current_exception();
                        next_.store(total, std::memory_order_relaxed);
                    }
                    std::lock_guard lock(mu_);
                    if (worker_exc && !exc_)
                        exc_ = worker_exc;
                    if (--active_ == 0)
                        done_cv_.notify_one();
                }
            }));
        }
    }

    unsigned max_workers_ = 0;
    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    bool stop_ = false;
    std::uint64_t generation_ = 0;
    std::size_t total_ = 0;
    std::size_t active_ = 0;
    std::atomic<std::size_t> next_{0};
    const std::function<void(std::size_t)>* fn_ = nullptr;
    std::exception_ptr exc_;
};

} // namespace packer::transforms
