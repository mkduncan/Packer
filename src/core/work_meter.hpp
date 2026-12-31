// How long a job will still take. Its tasks say what they expect and what they measured. The answer is for
// the display only: nothing that the engine decides or writes depends on it.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace packer {

// How long work takes: on the clock when nothing else runs, and in all of its threads together.
struct WorkTime {
    WorkTime() = default;
    WorkTime(double one_thread) : clock(one_thread), threads(one_thread) {}
    WorkTime(double on_the_clock, double in_all_threads) : clock(on_the_clock), threads(in_all_threads) {}
    WorkTime& operator+=(const WorkTime& o) {
        clock += o.clock;
        threads += o.threads;
        return *this;
    }
    friend WorkTime operator+(WorkTime a, const WorkTime& b) { return a += b; }

    double clock = 0, threads = 0;
};

class WorkMeter {
public:
    using Clock = std::chrono::steady_clock;

    // Forgets the tasks, but not what was measured. Up to `threads` threads run at once.
    void reset(unsigned threads);
    // Bytes that have no task yet. They should take as long per byte as the tasks known so far.
    void set_waiting(std::uint64_t bytes);

    // A task on `bytes` bytes. It should take as long per byte as the others, or `expected` seconds of a
    // `kind` of work.
    std::size_t add(std::uint64_t bytes, std::string kind = {}, double expected = 0);
    // The task has reached a step that should take `step`, and the rest of the task `after`.
    void run(std::size_t task, WorkTime step, WorkTime after);
    // What the task makes takes `seconds` more once all tasks are done (its check), and the longest part of
    // that `longest`.
    void set_later(std::size_t task, double seconds, double longest);
    // It is done; what it took, unless it was done before.
    std::optional<double> finish(std::size_t task);

    // What a kind of work for a task took of one thread, where it should have taken `expected` seconds, and
    // how long such work should take going by that. The first word of a kind is its group ("decode zstd:9"):
    // a kind that nobody has measured goes by the others of its group, and without them takes what is
    // expected.
    void measured(std::size_t task, const std::string& kind, double expected, double took);
    [[nodiscard]] double expect(const std::string& kind, double expected) const;

    // Seconds until everything is done; nothing while that cannot be said.
    [[nodiscard]] std::optional<double> remaining() const;

    std::function<Clock::time_point()> clock; // for tests; without it, the steady clock

private:
    static constexpr double kFirstSeconds = 5;
    struct Task {
        std::uint64_t bytes = 0;
        std::string kind; // with `expected`, while it waits
        double expected = 0;
        WorkTime step, after;   // while it runs
        double worked = 0;      // in its threads, as measured
        double before_step = 0; // of that
        double later = 0, later_longest = 0;
        std::optional<Clock::time_point> began, step_began;
        std::optional<double> took;
    };
    struct Measured {
        double expected = 0, took = 0;
    };
    [[nodiscard]] Clock::time_point now() const { return clock ? clock() : Clock::now(); }
    [[nodiscard]] double expect_locked(const std::string& kind, double expected) const;

    mutable std::mutex m_;
    unsigned threads_ = 1;
    std::uint64_t waiting_ = 0;
    std::optional<Clock::time_point> began_; // the first step of all tasks
    std::vector<Task> tasks_;
    std::map<std::string, Measured> measured_;
};

} // namespace packer
