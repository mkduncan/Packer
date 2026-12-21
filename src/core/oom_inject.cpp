#include "core/oom_inject.hpp"

#include <atomic>
#include <mutex>

namespace packer::testing {
namespace {

std::atomic<bool> g_oom_inject_enabled{false};
std::mutex g_oom_inject_mutex;

OomInjectHook& oom_inject_hook() {
    static OomInjectHook hook;
    return hook;
}

} // namespace

void set_oom_inject_hook(OomInjectHook hook) {
    const bool enable = static_cast<bool>(hook);
    {
        std::lock_guard lock(g_oom_inject_mutex);
        oom_inject_hook() = std::move(hook);
    }
    g_oom_inject_enabled.store(enable, std::memory_order_release);
}

bool should_inject_oom(OomPoint point, std::string_view key, std::size_t input_size) {
    if (!g_oom_inject_enabled.load(std::memory_order_acquire))
        return false;
    OomInjectHook copy;
    {
        std::lock_guard lock(g_oom_inject_mutex);
        copy = oom_inject_hook();
    }
    return copy && copy(point, key, input_size);
}

} // namespace packer::testing
