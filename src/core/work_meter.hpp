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

class WorkMeter {
public:
    using Clock = std::chrono::steady_clock;

    // Forgets the tasks, but not what was measured. Up to `threads` tasks run at once.
    void reset(unsigned threads);
    // Bytes that have no task yet. They should take as long per byte as the tasks known so far.
    void set_waiting(std::uint64_t bytes);

    // A task on `bytes` bytes. It should take as long per byte as the others, or `expected` seconds of a
    // `kind` of work.
    std::size_t add(std::uint64_t bytes, std::string kind = {}, double expected = 0);
    // The task has reached a step that should take `step` seconds, and the rest of the task `after` seconds.
    void run(std::size_t task, double step, double after);
    // What the task makes takes `seconds` more once all tasks are done (its check), and the longest part of
    // that `longest`.
    void set_later(std::size_t task, double seconds, double longest);
    // It is done; what it took, unless it was done before.
    std::optional<double> finish(std::size_t task);

    // What a kind of work took that should have taken `expected` seconds, and how long such work should take
    // going by that. The first word of a kind is its group ("decode zstd:9"): a kind that nobody has measured
    // goes by the others of its group, and without them takes what is expected.
    void measured(const std::string& kind, double expected, double took);
    [[nodiscard]] double expect(const std::string& kind, double expected) const;

    // Seconds until everything is done; nothing while that cannot be said.
    [[nodiscard]] std::optional<double> remaining() const;

    std::function<Clock::time_point()> clock; // for tests; without it, the steady clock

private:
    struct Task {
        std::uint64_t bytes = 0;
        std::string kind; // with `expected`, while it waits
        double expected = 0;
        double step = 0, after = 0; // while it runs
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
    std::vector<Task> tasks_;
    std::map<std::string, Measured> measured_;
};

} // namespace packer
