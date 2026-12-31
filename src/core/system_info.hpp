// Host description and process resource use, recorded with benchmark
// results, and the process's scheduling priority.
#pragma once

#include "core/error.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace packer::sysinfo {

struct SystemInfo {
    std::string processor; // brand string; "unknown" when the processor does not report one
    unsigned logical_processors = 0;
    std::uint64_t memory_bytes = 0; // installed physical memory
    std::string os;                 // e.g. "Windows 10.0.19045"
    // Instruction-set extensions the processor and the operating system both
    // support, e.g. "SSE4.1", "AVX2", "AVX-512F", "NEON"; the libraries that
    // dispatch at run time (BLAKE3, libdeflate) choose among them.
    std::vector<std::string> cpu_features;
};

SystemInfo system_info();

// Current resident set (Windows working set) of this process; 0 when unknown.
std::uint64_t process_resident_bytes();
// User plus kernel processor time this process has used.
double process_cpu_seconds();
// The same of the calling thread.
double thread_cpu_seconds();
struct MemoryLimit {
    std::uint64_t bytes = 0; // 0 when unlimited or unknown
    bool from_cgroup = false;
};
// Active OS-enforced process memory cap (Job Object on Windows,
// RLIMIT_AS/RLIMIT_DATA on POSIX, cgroup v2 memory.max / v1 memory.limit_in_bytes
// on Linux).
MemoryLimit process_memory_limit() noexcept;
// Active OS-enforced process memory cap in bytes; 0 when unlimited or unknown.
std::uint64_t process_memory_limit_bytes() noexcept;
// Parses cgroup v2 `memory.max` and v1 `memory.limit_in_bytes` / `memory.stat`
// text, ignoring "max", 0, values >= 2^60, and values >= `host_phys_bytes` (when
// nonzero). Returns the tightest valid limit in bytes, or 0 when none applies.
std::uint64_t parse_cgroup_memory_limit(std::string_view v2_content, std::string_view v1_limit_content,
                                        std::string_view v1_stat_content,
                                        std::uint64_t host_phys_bytes) noexcept;
// Test hook overriding the detected cgroup memory limit (std::nullopt clears).
void set_cgroup_memory_limit_override_for_test(std::optional<std::uint64_t> bytes) noexcept;
// Formats the tightest active memory cap among OS limit, profile budget, and
// task budget (e.g. "200 MiB", "256 MiB (cgroup)", or "system limit" when none).
std::string format_memory_cap(std::uint64_t configured_bytes, std::uint64_t task_bytes = 0);

// From now on, buffers of 128 KiB and more go back to the operating system when
// they are freed. glibc keeps them for the thread that used them otherwise, so
// several threads with large buffers hold many times what they use. Stays set
// for the process and makes every such buffer slower to get. Does nothing with
// other C libraries.
void return_large_buffers() noexcept;

enum class Priority {
    normal,
    // The whole process: processor, I/O, and memory priority lowered
    // (Windows background processing mode; elsewhere nice 10). The CLI's
    // --background.
    background,
    // Worker threads below normal while the calling thread (the GUI's) keeps
    // normal priority (Windows: below-normal class, calling thread two levels
    // up; elsewhere nice 10 for the process).
    background_jobs,
};
// Sets this process's priority. `normal` undoes either background mode; on
// systems other than Windows an unprivileged process cannot raise its
// priority again, and that fails.
Status set_process_priority(Priority p);

} // namespace packer::sysinfo
