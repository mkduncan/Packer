// Experiment only: writes one line for every timed step to the file named by PACKER_PROF.
#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>

namespace packer::prof {
inline std::FILE* file() {
    static std::FILE* f = [] {
        const char* p = std::getenv("PACKER_PROF");
        return p ? std::fopen(p, "w") : nullptr;
    }();
    return f;
}
inline double cpu() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) + 1e-9 * static_cast<double>(t.tv_nsec);
}
struct Span {
    using C = std::chrono::steady_clock;
    static C::time_point zero() {
        static const C::time_point z = C::now();
        return z;
    }
    const char* kind;
    std::string name;
    std::uint64_t in = 0, out = 0;
    C::time_point t0;
    double c0 = 0;
    Span(const char* k, std::string n, std::uint64_t i) : kind(k), name(std::move(n)), in(i) {
        zero();
        t0 = C::now();
        c0 = cpu();
    }
    ~Span() {
        std::FILE* f = file();
        if (!f)
            return;
        const auto t1 = C::now();
        const auto s = [](C::duration d) { return std::chrono::duration<double>(d).count(); };
        static std::mutex m;
        const std::lock_guard l(m);
        std::fprintf(f, "%s\t%s\t%llu\t%llu\t%.4f\t%.4f\t%.4f\t%zu\n", kind, name.c_str(),
                     static_cast<unsigned long long>(in), static_cast<unsigned long long>(out), s(t0 - zero()),
                     s(t1 - t0), cpu() - c0, std::hash<std::thread::id>{}(std::this_thread::get_id()) % 10000);
        std::fflush(f);
    }
    Span(const Span&) = delete;
    Span& operator=(const Span&) = delete;
};
} // namespace packer::prof
