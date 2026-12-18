// Dedicated-thread async task handle with inline fallback on resource
// exhaustion, avoiding MSVC std::async's Windows ThreadPool starvation
// deadlock under Job Object memory limits.
#pragma once

#include <chrono>
#include <future>
#include <memory>
#include <new>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

namespace packer {

template <class T>
class TaskHandle {
public:
    TaskHandle() = default;
    TaskHandle(TaskHandle&& o) noexcept : future_(std::move(o.future_)), thread_(std::move(o.thread_)) {}
    TaskHandle& operator=(TaskHandle&& o) noexcept {
        if (this != &o) {
            join_nothrow();
            future_ = std::move(o.future_);
            thread_ = std::move(o.thread_);
        }
        return *this;
    }
    TaskHandle(const TaskHandle&) = delete;
    TaskHandle& operator=(const TaskHandle&) = delete;
    ~TaskHandle() noexcept { join_nothrow(); }

    [[nodiscard]] bool valid() const noexcept { return future_.valid(); }

    [[nodiscard]] bool ready() const {
        return future_.valid() && future_.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }

    void wait() noexcept {
        if (future_.valid()) {
            try {
                future_.wait();
            } catch (...) { // NOLINT(bugprone-empty-catch): noexcept wait after valid()
            }
        }
        join_nothrow();
    }

    T get() {
        struct JoinGuard {
            TaskHandle* self = nullptr;
            ~JoinGuard() noexcept {
                if (self)
                    self->join_nothrow();
            }
        } guard{this};
        if constexpr (std::is_void_v<T>)
            future_.get();
        else
            return future_.get();
    }

private:
    template <class F>
    friend auto spawn_task(F&& fn) -> TaskHandle<std::invoke_result_t<std::decay_t<F>>>;

    TaskHandle(std::future<T> f, std::thread t) noexcept : future_(std::move(f)), thread_(std::move(t)) {}

    void join_nothrow() noexcept {
        try {
            if (thread_.joinable())
                thread_.join();
        } catch (...) { // NOLINT(bugprone-empty-catch): noexcept join cleanup
        }
    }

    std::future<T> future_;
    std::thread thread_;
};

// Launches `fn` on a dedicated OS thread, falling back to inline execution
// on the calling thread if thread creation fails under memory/resource caps.
template <class F>
auto spawn_task(F&& fn) -> TaskHandle<std::invoke_result_t<std::decay_t<F>>> {
    using R = std::invoke_result_t<std::decay_t<F>>;
    auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(fn));
    std::future<R> fut = task->get_future();
    try {
        std::thread thr([task] { (*task)(); });
        return TaskHandle<R>(std::move(fut), std::move(thr));
    } catch (const std::system_error&) {
        (*task)();
        return TaskHandle<R>(std::move(fut), std::thread{});
    } catch (const std::bad_alloc&) {
        (*task)();
        return TaskHandle<R>(std::move(fut), std::thread{});
    }
}

} // namespace packer
