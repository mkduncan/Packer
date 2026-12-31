#include "core/work_meter.hpp"

#include <algorithm>
#include <utility>

namespace packer {
namespace {

double seconds_between(WorkMeter::Clock::time_point from, WorkMeter::Clock::time_point to) {
    return std::max(0.0, std::chrono::duration<double>(to - from).count());
}

// How many threads a piece of work keeps busy.
double width(const WorkTime& t) {
    return t.clock > 0 ? t.threads / t.clock : 1;
}

} // namespace

void WorkMeter::reset(unsigned threads) {
    std::lock_guard lock(m_);
    threads_ = std::max(1u, threads);
    waiting_ = 0;
    tasks_.clear();
    began_.reset();
}

void WorkMeter::set_waiting(std::uint64_t bytes) {
    std::lock_guard lock(m_);
    waiting_ = bytes;
}

std::size_t WorkMeter::add(std::uint64_t bytes, std::string kind, double expected) {
    std::lock_guard lock(m_);
    Task t;
    t.bytes = bytes;
    t.kind = std::move(kind);
    t.expected = expected;
    tasks_.push_back(std::move(t));
    return tasks_.size() - 1;
}

void WorkMeter::run(std::size_t task, WorkTime step, WorkTime after) {
    const auto at = now();
    std::lock_guard lock(m_);
    if (task >= tasks_.size())
        return;
    Task& t = tasks_[task];
    if (!began_)
        began_ = at;
    if (!t.began)
        t.began = at;
    t.step_began = at;
    t.step = step;
    t.after = after;
    t.before_step = t.worked;
}

void WorkMeter::set_later(std::size_t task, double seconds, double longest) {
    std::lock_guard lock(m_);
    if (task >= tasks_.size())
        return;
    tasks_[task].later = seconds;
    tasks_[task].later_longest = longest;
}

std::optional<double> WorkMeter::finish(std::size_t task) {
    const auto at = now();
    std::lock_guard lock(m_);
    if (task >= tasks_.size() || tasks_[task].took)
        return std::nullopt;
    tasks_[task].took = seconds_between(tasks_[task].began.value_or(at), at);
    return tasks_[task].took;
}

void WorkMeter::measured(std::size_t task, const std::string& kind, double expected, double took) {
    std::lock_guard lock(m_);
    if (task < tasks_.size())
        tasks_[task].worked += took;
    if (expected <= 0)
        return;
    for (const std::string& k : {kind, kind.substr(0, kind.find(' '))}) {
        Measured& s = measured_[k];
        s.expected += expected;
        s.took += took;
    }
}

double WorkMeter::expect_locked(const std::string& kind, double expected) const {
    auto it = measured_.find(kind);
    if (it == measured_.end())
        it = measured_.find(kind.substr(0, kind.find(' ')));
    return it != measured_.end() ? expected * it->second.took / it->second.expected : expected;
}

double WorkMeter::expect(const std::string& kind, double expected) const {
    std::lock_guard lock(m_);
    return expect_locked(kind, expected);
}

std::optional<double> WorkMeter::remaining() const {
    const auto at = now();
    std::lock_guard lock(m_);
    WorkTime left; // `clock`: of the longest task
    double later = 0, later_longest = 0;
    double done = 0; // seconds of work, in all threads
    double known_bytes = 0, known_work = 0, known_later = 0;
    double other_bytes = static_cast<double>(waiting_);
    for (const Task& t : tasks_) {
        WorkTime rest;
        double so_far = t.worked;
        if (t.took) {
            // Nothing is left.
        } else if (t.step_began) {
            // A step that takes longer than it should goes on for a tenth of the time that it has taken.
            const double gone = seconds_between(*t.step_began, at);
            const double of_step = std::max(t.step.clock - gone, gone / 10);
            rest = t.after + WorkTime(of_step, of_step * width(t.step));
            // What the threads of this step do is measured when they are through.
            so_far = std::max(so_far, t.before_step + std::min(gone, t.step.clock) * width(t.step));
        } else if (!t.kind.empty()) {
            rest = expect_locked(t.kind, t.expected);
        } else {
            other_bytes += static_cast<double>(t.bytes);
            continue;
        }
        known_bytes += static_cast<double>(t.bytes);
        known_work += so_far + rest.threads;
        done += so_far;
        known_later += t.later;
        left.threads += rest.threads;
        left.clock = std::max(left.clock, rest.clock);
        later += t.later;
        later_longest = std::max(later_longest, t.later_longest);
    }
    if (other_bytes > 0) {
        if (known_bytes <= 0)
            return std::nullopt;
        left.threads += other_bytes * known_work / known_bytes;
        later += other_bytes * known_later / known_bytes;
    } else if (tasks_.empty()) {
        return std::nullopt;
    }
    // Memory and long steps keep threads idle. So the work goes on at the rate that it has had, where all
    // threads count for the first seconds.
    const double gone = began_ ? seconds_between(*began_, at) : 0;
    const double at_once = std::clamp((done + kFirstSeconds * threads_) / (gone + kFirstSeconds), 1.0,
                                      static_cast<double>(threads_));
    return std::max(left.clock, left.threads / at_once) + std::max(later_longest, later / threads_);
}

} // namespace packer
