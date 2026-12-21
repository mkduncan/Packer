#include "core/system_info.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <fstream>
#include <thread>

#if defined(_WIN32)
// clang-format off
#include <windows.h>
#include <psapi.h>
// clang-format on
#else
#include <cerrno>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#endif

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define PACKER_HAS_CPUID 1
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#include <cpuid.h>
#define PACKER_HAS_CPUID 1
#endif

namespace packer::sysinfo {
namespace {

std::string processor_brand() {
#if defined(PACKER_HAS_CPUID)
    std::array<unsigned, 12> words{};
    auto cpuid = [](unsigned leaf, unsigned* out) {
#if defined(_MSC_VER)
        int r[4];
        __cpuid(r, static_cast<int>(leaf));
        for (int i = 0; i < 4; ++i)
            out[i] = static_cast<unsigned>(r[i]);
#else
        __cpuid(leaf, out[0], out[1], out[2], out[3]);
#endif
    };
    unsigned top[4];
    cpuid(0x80000000u, top);
    if (top[0] < 0x80000004u)
        return "unknown";
    for (std::size_t i = 0; i < 3; ++i)
        cpuid(0x80000002u + static_cast<unsigned>(i), words.data() + 4 * i);
    char text[49] = {};
    std::memcpy(text, words.data(), 48);
    std::string s(text);
    s.erase(0, s.find_first_not_of(' '));
    while (!s.empty() && s.back() == ' ')
        s.pop_back();
    return s.empty() ? "unknown" : s;
#else
    return "unknown";
#endif
}

std::vector<std::string> cpu_features() {
    std::vector<std::string> f;
#if defined(PACKER_HAS_CPUID)
    auto cpuid = [](unsigned leaf, unsigned sub, unsigned* out) {
#if defined(_MSC_VER)
        int r[4];
        __cpuidex(r, static_cast<int>(leaf), static_cast<int>(sub));
        for (int i = 0; i < 4; ++i)
            out[i] = static_cast<unsigned>(r[i]);
#else
        __cpuid_count(leaf, sub, out[0], out[1], out[2], out[3]);
#endif
    };
    unsigned r0[4], r1[4], r7[4] = {};
    cpuid(0, 0, r0);
    if (r0[0] < 1)
        return f;
    cpuid(1, 0, r1);
    if (r0[0] >= 7)
        cpuid(7, 0, r7);
    const auto bit = [](unsigned reg, int b) { return ((reg >> b) & 1u) != 0; };
    // AVX and AVX-512 also need the operating system to save their registers
    // (XCR0 through XGETBV).
    std::uint64_t xcr0 = 0;
    if (bit(r1[2], 27)) { // OSXSAVE
#if defined(_MSC_VER)
        xcr0 = _xgetbv(0);
#else
        unsigned lo = 0, hi = 0;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        xcr0 = (static_cast<std::uint64_t>(hi) << 32) | lo;
#endif
    }
    const bool avx_os = (xcr0 & 0x6) == 0x6, avx512_os = (xcr0 & 0xE6) == 0xE6;
    if (bit(r1[3], 26))
        f.emplace_back("SSE2");
    if (bit(r1[2], 9))
        f.emplace_back("SSSE3");
    if (bit(r1[2], 19))
        f.emplace_back("SSE4.1");
    if (bit(r1[2], 20))
        f.emplace_back("SSE4.2");
    if (bit(r1[2], 1))
        f.emplace_back("PCLMULQDQ");
    if (bit(r1[2], 28) && avx_os)
        f.emplace_back("AVX");
    if (bit(r7[1], 5) && avx_os)
        f.emplace_back("AVX2");
    if (bit(r7[1], 3))
        f.emplace_back("BMI1");
    if (bit(r7[1], 8))
        f.emplace_back("BMI2");
    if (bit(r7[1], 16) && avx512_os)
        f.emplace_back("AVX-512F");
    if (bit(r7[1], 31) && avx512_os)
        f.emplace_back("AVX-512VL");
    if (bit(r7[1], 30) && avx512_os)
        f.emplace_back("AVX-512BW");
#elif defined(__aarch64__) || defined(_M_ARM64)
    f.emplace_back("NEON"); // part of every AArch64 processor
#endif
    return f;
}

} // namespace

SystemInfo system_info() {
    SystemInfo s;
    s.processor = processor_brand();
    s.cpu_features = cpu_features();
    s.logical_processors = std::max(1u, std::thread::hardware_concurrency());
#if defined(_WIN32)
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof ms;
    if (GlobalMemoryStatusEx(&ms))
        s.memory_bytes = ms.ullTotalPhys;
    // GetVersionEx reports the version the manifest declares; RtlGetVersion
    // reports the running system.
    struct OsVersion {
        ULONG size, major, minor, build, platform;
        WCHAR service_pack[128];
    } v{};
    v.size = sizeof v;
    using RtlGetVersionFn = LONG(WINAPI*)(OsVersion*);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        if (const auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"));
            fn && fn(&v) == 0)
            s.os = std::format("Windows {}.{}.{}", v.major, v.minor, v.build);
    }
    if (s.os.empty())
        s.os = "Windows";
#else
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page > 0)
        s.memory_bytes = static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page);
    utsname u{};
    s.os = uname(&u) == 0 ? std::format("{} {}", u.sysname, u.release) : "unknown";
#endif
    return s;
}

std::uint64_t process_resident_bytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc))
        return pmc.WorkingSetSize;
    return 0;
#elif defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) ==
        KERN_SUCCESS)
        return static_cast<std::uint64_t>(info.resident_size);
    return 0;
#else
    std::ifstream statm("/proc/self/statm");
    std::uint64_t size = 0, resident = 0;
    if (statm >> size >> resident)
        return resident * static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE));
    return 0;
#endif
}

double process_cpu_seconds() {
#if defined(_WIN32)
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u))
        return 0;
    auto ticks = [](const FILETIME& f) {
        return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
    };
    return static_cast<double>(ticks(k) + ticks(u)) / 1e7;
#else
    rusage r{};
    if (getrusage(RUSAGE_SELF, &r) != 0)
        return 0;
    auto sec = [](const timeval& t) {
        return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) / 1e6;
    };
    return sec(r.ru_utime) + sec(r.ru_stime);
#endif
}

std::uint64_t process_memory_limit_bytes() noexcept {
    std::uint64_t lim = 0;
    auto take_min = [&](std::uint64_t v) noexcept {
        if (v != 0 && (lim == 0 || v < lim))
            lim = v;
    };
#if defined(_WIN32)
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    if (QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &info, sizeof info, nullptr)) {
        const DWORD flags = info.BasicLimitInformation.LimitFlags;
        if ((flags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) != 0)
            take_min(static_cast<std::uint64_t>(info.ProcessMemoryLimit));
        if ((flags & JOB_OBJECT_LIMIT_JOB_MEMORY) != 0)
            take_min(static_cast<std::uint64_t>(info.JobMemoryLimit));
    }
#else
    rlimit rl{};
    if (getrlimit(RLIMIT_AS, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
        take_min(static_cast<std::uint64_t>(rl.rlim_cur));
#if defined(RLIMIT_DATA)
    if (getrlimit(RLIMIT_DATA, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
        take_min(static_cast<std::uint64_t>(rl.rlim_cur));
#endif
#endif
    return lim;
}

std::string format_memory_cap(std::uint64_t configured_bytes, std::uint64_t task_bytes) {
    std::uint64_t cap = process_memory_limit_bytes();
    auto take_min = [&](std::uint64_t v) noexcept {
        if (v != 0 && (cap == 0 || v < cap))
            cap = v;
    };
    take_min(configured_bytes);
    take_min(task_bytes);
    if (cap == 0)
        return "system limit";
    constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
    if (cap >= kMiB) {
        if ((cap & (kMiB - 1)) == 0)
            return std::format("{} MiB", cap >> 20);
        return std::format("{:.1f} MiB", static_cast<double>(cap) / static_cast<double>(kMiB));
    }
    if (cap >= 1024)
        return std::format("{:.1f} KiB", static_cast<double>(cap) / 1024.0);
    return std::format("{} B", cap);
}

Status set_process_priority(Priority p) {
#if defined(_WIN32)
    const HANDLE process = GetCurrentProcess();
    if (p == Priority::background) {
        if (!SetPriorityClass(process, PROCESS_MODE_BACKGROUND_BEGIN) &&
            GetLastError() != ERROR_PROCESS_MODE_ALREADY_BACKGROUND)
            return make_error(ErrorCode::io, "cannot enter background processing mode");
        return {};
    }
    if (!SetPriorityClass(process, PROCESS_MODE_BACKGROUND_END) &&
        GetLastError() != ERROR_PROCESS_MODE_NOT_BACKGROUND)
        return make_error(ErrorCode::io, "cannot leave background processing mode");
    const bool jobs = p == Priority::background_jobs;
    if (!SetPriorityClass(process, jobs ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS) ||
        !SetThreadPriority(GetCurrentThread(), jobs ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_NORMAL))
        return make_error(ErrorCode::io, "cannot change the process priority");
    return {};
#else
    errno = 0;
    if (setpriority(PRIO_PROCESS, 0, p == Priority::normal ? 0 : 10) != 0)
        return make_error(p == Priority::normal ? ErrorCode::access_denied : ErrorCode::io,
                          p == Priority::normal ? "cannot raise the process priority again"
                                                : "cannot lower the process priority");
    return {};
#endif
}

} // namespace packer::sysinfo
