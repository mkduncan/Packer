#include "core/work_meter.hpp"

#include <algorithm>
#include <utility>

namespace packer {
namespace {

double seconds_between(WorkMeter::Clock::time_point from, WorkMeter::Clock::time_point to) {
    return std::max(0.0, std::chrono::duration<double>(to - from).count());
}

} // namespace

void WorkMeter::reset(unsigned threads) {
    std::lock_guard lock(m_);
    threads_ = std::max(1u, threads);
    waiting_ = 0;
    tasks_.clear();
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

void WorkMeter::run(std::size_t task, double step, double after) {
    const auto at = now();
    std::lock_guard lock(m_);
    if (task >= tasks_.size())
        return;
    Task& t = tasks_[task];
    if (!t.began)
        t.began = at;
    t.step_began = at;
    t.step = step;
    t.after = after;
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

void WorkMeter::measured(const std::string& kind, double expected, double took) {
    if (expected <= 0)
        return;
    std::lock_guard lock(m_);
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
    double left = 0, longest = 0, later = 0, later_longest = 0;
    double known_bytes = 0, known_seconds = 0, known_later = 0;
    double other_bytes = static_cast<double>(waiting_);
    for (const Task& t : tasks_) {
        double rest = 0;
        if (t.took) {
            known_seconds += *t.took;
        } else if (t.step_began) {
            // A step that takes longer than it should goes on for a tenth of the time that it has taken.
            const double gone = seconds_between(*t.step_began, at);
            rest = std::max(t.step - gone, gone / 10) + t.after;
            known_seconds += seconds_between(*t.began, at) + rest;
        } else if (!t.kind.empty()) {
            rest = expect_locked(t.kind, t.expected);
            known_seconds += rest;
        } else {
            other_bytes += static_cast<double>(t.bytes);
            continue;
        }
        known_bytes += static_cast<double>(t.bytes);
        known_later += t.later;
        left += rest;
        longest = std::max(longest, rest);
        later += t.later;
        later_longest = std::max(later_longest, t.later_longest);
    }
    if (other_bytes > 0) {
        if (known_bytes <= 0)
            return std::nullopt;
        left += other_bytes * known_seconds / known_bytes;
        later += other_bytes * known_later / known_bytes;
    } else if (tasks_.empty()) {
        return std::nullopt;
    }
    return std::max(longest, left / threads_) + std::max(later_longest, later / threads_);
}

} // namespace packer
