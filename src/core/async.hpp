// Dedicated-thread async task handle with inline fallback on resource
// exhaustion, avoiding MSVC std::async's Windows ThreadPool starvation
// deadlock under Job Object memory limits.
#pragma once

#include <chrono>
#include <concepts>
#include <future>
#include <memory>
#include <new>
#include <stop_token>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#if defined(_WIN32)
#include <atomic>
#include <condition_variable>
#include <mutex>
#endif

namespace packer {

namespace detail {

#if defined(_WIN32)
inline std::atomic<bool>& thread_runtime_primed() noexcept {
    static std::atomic<bool> primed{false};
    return primed;
}

inline std::mutex& thread_runtime_mutex() noexcept {
    static std::mutex mu;
    return mu;
}
#endif

inline void join_nothrow(std::thread& t) noexcept {
    try {
        if (t.joinable())
            t.join();
    } catch (...) { // NOLINT(bugprone-empty-catch): noexcept join cleanup
    }
}

} // namespace detail

// Starts an OS thread running `fn`. On Windows, UCRT's `thread_start` lazily
// caches its `AppPolicyGetThreadInitializationType` module handle via an
// unlocked exchange in `try_get_module` (winapi_thunks.cpp:250-266). When two
// threads enter `thread_start` concurrently under a tight memory cap and one
// `LoadLibraryExW` fails while another succeeds, UCRT trips `_ASSERTE` in
// Debug builds (blocking headless callers on a modal dialog or raising
// STATUS_BREAKPOINT) and calls `FreeLibrary` on the newly cached handle in
// Release builds. Waiting until the first spawned thread enters its body
// serializes that one-time initialization without creating extra threads.
template <class F>
std::thread start_thread(F&& fn) {
#if defined(_WIN32)
    auto& primed = detail::thread_runtime_primed();
    if (!primed.load(std::memory_order_acquire)) {
        const std::lock_guard lock(detail::thread_runtime_mutex());
        if (!primed.load(std::memory_order_acquire)) {
            struct Gate {
                std::mutex m;
                std::condition_variable cv;
                bool entered = false;
            } gate;
            std::thread thr([&gate, func = std::forward<F>(fn)]() mutable {
                {
                    const std::lock_guard g(gate.m);
                    gate.entered = true;
                    gate.cv.notify_one();
                }
                func();
            });
            std::unique_lock g(gate.m);
            gate.cv.wait(g, [&] { return gate.entered; });
            primed.store(true, std::memory_order_release);
            return thr;
        }
    }
#endif
    return std::thread(std::forward<F>(fn));
}

// Stoppable joining thread whose OS thread is launched through start_thread()
// (replacing direct std::jthread construction so Windows first-thread priming
// covers every thread in src/).
class StopThread {
public:
    StopThread() noexcept = default;
    StopThread(StopThread&& o) noexcept : source_(std::move(o.source_)), thread_(std::move(o.thread_)) {}
    StopThread& operator=(StopThread&& o) noexcept {
        if (this != &o) {
            stop_and_join();
            source_ = std::move(o.source_);
            thread_ = std::move(o.thread_);
        }
        return *this;
    }
    StopThread(const StopThread&) = delete;
    StopThread& operator=(const StopThread&) = delete;
    ~StopThread() noexcept { stop_and_join(); }

    [[nodiscard]] bool joinable() const noexcept { return thread_.joinable(); }
    bool request_stop() noexcept { return source_.request_stop(); }
    void join() { thread_.join(); }

private:
    template <class F>
    friend StopThread start_stop_thread(F&& fn);

    StopThread(std::stop_source src, std::thread thr) noexcept
        : source_(std::move(src)), thread_(std::move(thr)) {}

    void stop_and_join() noexcept {
        if (thread_.joinable()) {
            (void)source_.request_stop();
            detail::join_nothrow(thread_);
        }
    }

    std::stop_source source_{std::nostopstate};
    std::thread thread_;
};

template <class F>
StopThread start_stop_thread(F&& fn) {
    std::stop_source src;
    if constexpr (std::invocable<std::decay_t<F>&, std::stop_token>) {
        std::stop_token tok = src.get_token();
        std::thread thr = start_thread([tok, func = std::forward<F>(fn)]() mutable { func(tok); });
        return StopThread(std::move(src), std::move(thr));
    } else {
        std::thread thr = start_thread(std::forward<F>(fn));
        return StopThread(std::move(src), std::move(thr));
    }
}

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

    void join_nothrow() noexcept { detail::join_nothrow(thread_); }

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
        std::thread thr = start_thread([task] { (*task)(); });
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
