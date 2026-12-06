#include "engine/progress.hpp"

#include <algorithm>
#include <thread>

namespace packer::engine {

const char* job_phase_name(JobPhase p) noexcept {
    switch (p) {
    case JobPhase::idle:
        return "idle";
    case JobPhase::scanning:
        return "scanning";
    case JobPhase::analyzing:
        return "analyzing";
    case JobPhase::compressing:
        return "compressing";
    case JobPhase::writing:
        return "writing";
    case JobPhase::verifying:
        return "verifying";
    case JobPhase::extracting:
        return "extracting";
    case JobPhase::finished:
        return "finished";
    case JobPhase::failed:
        return "failed";
    case JobPhase::cancelled:
        return "cancelled";
    }
    return "unknown";
}

void Progress::add_stage_time(std::string_view stage, double seconds) {
    std::lock_guard lock(m_);
    auto it = stats_.stage_seconds.find(stage);
    if (it == stats_.stage_seconds.end())
        it = stats_.stage_seconds.emplace(std::string(stage), 0.0).first;
    it->second += seconds;
}

void Progress::reset(JobPhase p) {
    phase = p;
    total_bytes = done_bytes = output_bytes = total_items = done_items = warnings = errors = memory_in_use =
        0;
    temp_bytes = temp_limit = 0;
    started = std::chrono::steady_clock::now();
    std::lock_guard lock(m_);
    paused_ns_ = 0;
    paused_since_.store(0, std::memory_order_relaxed);
    item_.clear();
    stats_ = {};
}

std::chrono::nanoseconds Progress::paused_duration() const {
    using namespace std::chrono;
    const Progress& c = pause_from ? *pause_from : *this;
    std::lock_guard lock(c.m_);
    auto paused = nanoseconds(c.paused_ns_.load(std::memory_order_relaxed));
    if (const auto since = c.paused_since_.load(std::memory_order_relaxed))
        paused += duration_cast<nanoseconds>(steady_clock::now() -
                                             steady_clock::time_point(steady_clock::duration(since)));
    return paused;
}

double Progress::elapsed_seconds() const {
    using namespace std::chrono;
    const auto now = steady_clock::now();
    return std::max(0.0, duration<double>(now - started - paused_duration()).count());
}

void Progress::pause_point(const std::stop_token& stop) {
    using namespace std::chrono;
    Progress& c = pause_from ? *pause_from : *this;
    if (!c.pause_requested.load() || stop.stop_requested())
        return;
    const auto t0 = steady_clock::now();
    {
        std::lock_guard lock(c.m_);
        c.paused_since_.store(t0.time_since_epoch().count(), std::memory_order_relaxed);
    }
    while (c.pause_requested.load() && !stop.stop_requested())
        std::this_thread::sleep_for(milliseconds(50));
    {
        std::lock_guard lock(c.m_);
        c.paused_ns_ += duration_cast<nanoseconds>(steady_clock::now() - t0).count();
        c.paused_since_.store(0, std::memory_order_relaxed);
    }
}

} // namespace packer::engine
