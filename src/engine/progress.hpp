// Thread-safe job progress shared between engine threads and the UI/CLI
// (the interface never blocks on engine work; it polls this).
#pragma once

#include "core/work_meter.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace packer::engine {

enum class JobPhase : int {
    idle,
    scanning,
    analyzing,
    compressing,
    writing,
    verifying,
    extracting,
    finished,
    failed,
    cancelled
};
const char* job_phase_name(JobPhase p) noexcept;

// Statistics for the live monitor. The engine adds to them as
// work completes; readers take a copy.
// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct LiveStats {
    struct Savings {
        std::uint64_t in = 0, out = 0;
    };
    // Seconds per stage. Stages on the job's coordinating thread are wall
    // time; "optimize and encode" and "dictionary training" sum the time of
    // the threads that ran them, so they can exceed the elapsed time.
    std::map<std::string, double, std::less<>> stage_seconds;
    std::map<std::string, std::uint64_t, std::less<>> methods; // chosen method -> blocks
    // Per format: input bytes and their share of the archive bytes of the
    // blocks holding them (a block's size divided in proportion to the bytes
    // of each format in it).
    std::map<std::string, Savings, std::less<>> formats;
    std::uint64_t blocks_queued = 0, blocks_done = 0; // blocks given to the optimizer, and finished
    std::uint64_t candidates = 0; // candidate configurations considered in finished blocks
    std::uint64_t duplicate_chunks = 0, duplicate_streams = 0;
    std::uint64_t duplicate_bytes = 0; // input bytes deduplication kept from being stored again
};

struct Progress {
    std::atomic<JobPhase> phase{JobPhase::idle};
    std::atomic<std::uint64_t> total_bytes{0};  // input bytes to process
    std::atomic<std::uint64_t> done_bytes{0};   // input bytes processed
    std::atomic<std::uint64_t> output_bytes{0}; // bytes written so far
    std::atomic<std::uint64_t> total_items{0};
    std::atomic<std::uint64_t> done_items{0};
    std::atomic<std::uint64_t> warnings{0};
    std::atomic<std::uint64_t> errors{0};
    std::atomic<std::uint64_t> memory_in_use{0}; // engine buffers currently allocated
    std::atomic<std::uint64_t> temp_bytes{0};    // in temporary files the job writes
    std::atomic<std::uint64_t> temp_limit{0};    // their limit (0: none)

    // Thread-safe job start timestamp (atomic ticks; safe to read concurrently with reset()).
    std::chrono::steady_clock::time_point started_at() const noexcept {
        return std::chrono::steady_clock::time_point(
            std::chrono::steady_clock::duration(started_ticks_.load(std::memory_order_acquire)));
    }

    // Pause control: set by the interface; the engine waits at
    // its next safe point (between files, blocks, or buffers on the job's
    // coordinating thread). Work already handed to other threads finishes.
    std::atomic<bool> pause_requested{false};
    // An inner step of a job (post-write verification) follows the job's
    // pause control.
    Progress* pause_from = nullptr;

    void set_item(std::string s) {
        std::lock_guard lock(m_);
        item_ = std::move(s);
    }
    std::string item() const {
        std::lock_guard lock(m_);
        return item_;
    }
    template <class F>
    void update_stats(F&& f) {
        std::lock_guard lock(m_);
        f(stats_);
    }
    void add_stage_time(std::string_view stage, double seconds);
    LiveStats stats() const {
        std::lock_guard lock(m_);
        return stats_;
    }
    // Optional clock injection for deterministic tests (empty = steady_clock::now).
    std::function<std::chrono::steady_clock::time_point()> clock;
    std::chrono::steady_clock::time_point now() const;

    // Keeps pause_requested: a pause asked for before the engine started
    // applies at its first safe point.
    void reset(JobPhase p);
    // Requests or clears pause and wakes a waiting coordinating thread at once.
    void request_pause(bool on);
    // Blocks until the coordinating thread is parked inside pause_point()
    // (or `timeout` elapses).
    bool wait_paused(std::chrono::milliseconds timeout = std::chrono::seconds(20)) const;
    // Total duration spent paused so far (including an active pause).
    std::chrono::nanoseconds paused_duration() const;
    // Seconds since the job started, without the time it spent paused.
    double elapsed_seconds() const;
    // Where blocks say how long they will take; those of an inner step (post-write verification) say it to
    // the job.
    WorkMeter& meter() { return pause_from ? pause_from->meter_ : meter_; }
    // Seconds until the job is done: by its blocks, or by the bytes done so far. Nothing while neither says
    // it.
    std::optional<double> remaining_seconds() const;
    // Whether the engine is waiting at a safe point.
    bool paused() const { return paused_since_.load() != 0; }
    // Waits while a pause is requested and the job is not cancelled. Called
    // by the coordinating thread only, before its own cancellation checks.
    void pause_point(const std::stop_token& stop);

private:
    mutable std::mutex m_;
    mutable std::condition_variable cv_;
    std::string item_;
    LiveStats stats_;
    WorkMeter meter_;
    std::atomic<std::int64_t> started_ticks_{std::chrono::steady_clock::now().time_since_epoch().count()};
    std::atomic<std::int64_t> paused_ns_{0}; // finished pauses
    std::atomic<std::int64_t> paused_since_{
        0}; // steady-clock ticks when the current pause began, 0 when running
};

// Seconds since `t0` on the steady clock.
inline double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace packer::engine
