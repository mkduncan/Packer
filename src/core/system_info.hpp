// Host description and process resource use, recorded with benchmark
// results, and the process's scheduling priority.
#pragma once

#include "core/error.hpp"

#include <cstdint>
#include <string>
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
// Active OS-enforced process memory cap in bytes (Job Object on Windows,
// RLIMIT_AS/RLIMIT_DATA on POSIX); 0 when unlimited or unknown.
std::uint64_t process_memory_limit_bytes() noexcept;
// Formats the tightest active memory cap among OS limit, profile budget, and
// task budget (e.g. "200 MiB", "64.5 MiB", or "system limit" when none).
std::string format_memory_cap(std::uint64_t configured_bytes, std::uint64_t task_bytes = 0);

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
