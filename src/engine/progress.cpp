#include "engine/progress.hpp"

#include <algorithm>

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

std::chrono::steady_clock::time_point Progress::now() const {
    return clock ? clock() : std::chrono::steady_clock::now();
}

void Progress::reset(JobPhase p) {
    phase = p;
    total_bytes = done_bytes = output_bytes = total_items = done_items = warnings = errors = memory_in_use =
        0;
    temp_bytes = temp_limit = 0;
    started_ticks_.store(now().time_since_epoch().count(), std::memory_order_release);
    meter_.reset(1);
    std::lock_guard lock(m_);
    paused_ns_ = 0;
    paused_since_.store(0, std::memory_order_relaxed);
    item_.clear();
    stats_ = {};
}

void Progress::request_pause(bool on) {
    Progress& c = pause_from ? *pause_from : *this;
    {
        std::lock_guard lock(c.m_);
        c.pause_requested.store(on);
    }
    c.cv_.notify_all();
}

bool Progress::wait_paused(std::chrono::milliseconds timeout) const {
    const Progress& c = pause_from ? *pause_from : *this;
    std::unique_lock lock(c.m_);
    return c.cv_.wait_for(lock, timeout,
                          [&] { return c.paused_since_.load(std::memory_order_relaxed) != 0; });
}

std::chrono::nanoseconds Progress::paused_duration() const {
    using namespace std::chrono;
    const Progress& c = pause_from ? *pause_from : *this;
    std::lock_guard lock(c.m_);
    auto paused = nanoseconds(c.paused_ns_.load(std::memory_order_relaxed));
    if (const auto since = c.paused_since_.load(std::memory_order_relaxed))
        paused +=
            duration_cast<nanoseconds>(c.now() - steady_clock::time_point(steady_clock::duration(since)));
    return paused;
}

double Progress::elapsed_seconds() const {
    using namespace std::chrono;
    const auto t = now();
    return std::max(0.0, duration<double>(t - started_at() - paused_duration()).count());
}

std::optional<double> Progress::remaining_seconds() const {
    const JobPhase at = phase.load();
    if (at == JobPhase::idle || at == JobPhase::scanning || at >= JobPhase::finished)
        return std::nullopt;
    const std::optional<double> by_blocks = meter_.remaining();
    const auto done = static_cast<double>(done_bytes.load()), total = static_cast<double>(total_bytes.load());
    std::optional<double> by_bytes;
    if (const double gone = elapsed_seconds(); done > 0 && total >= done && gone > 0.5) {
        double busy = gone;
        {
            // Reading goes on while blocks are packed; waiting for these says nothing about it.
            std::lock_guard lock(m_);
            for (const char* waits : {"scan", "wait for encoders", "write blocks"})
                if (const auto it = stats_.stage_seconds.find(waits); it != stats_.stage_seconds.end())
                    busy -= it->second;
        }
        by_bytes = std::max(0.0, busy) * (total - done) / done;
    }
    if (!by_blocks || *by_blocks <= 0)
        return by_bytes;
    return at == JobPhase::compressing ? std::max(*by_blocks, by_bytes.value_or(0)) : *by_blocks;
}

void Progress::pause_point(const std::stop_token& stop) {
    using namespace std::chrono;
    Progress& c = pause_from ? *pause_from : *this;
    if (!c.pause_requested.load() || stop.stop_requested())
        return;
    const auto t0 = c.now();
    std::stop_callback wake_on_stop(stop, [&] {
        {
            std::lock_guard lock(c.m_);
        }
        c.cv_.notify_all();
    });
    std::unique_lock lock(c.m_);
    c.paused_since_.store(t0.time_since_epoch().count(), std::memory_order_relaxed);
    c.cv_.notify_all();
    while (c.pause_requested.load() && !stop.stop_requested()) {
        // Wakes immediately on request_pause(false) or stop; bounded fallback
        // covers callers that toggle pause_requested directly.
        c.cv_.wait_for(lock, milliseconds(50),
                       [&] { return !c.pause_requested.load() || stop.stop_requested(); });
    }
    c.paused_ns_ += duration_cast<nanoseconds>(c.now() - t0).count();
    c.paused_since_.store(0, std::memory_order_relaxed);
    c.cv_.notify_all();
}

} // namespace packer::engine
