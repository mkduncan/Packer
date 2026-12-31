"""Adds counters and block dumps to the program (for measurements only)."""
import pathlib

HEADER = r'''#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <atomic>
namespace packer::research {
struct Rec { double cpu = 0; std::uint64_t calls = 0, in = 0; };
struct State {
    std::mutex m;
    std::map<std::string, Rec> r;
    const char* dump = std::getenv("PACKER_DUMP");
    const char* counters = std::getenv("PACKER_COUNTERS");
    std::atomic<int> seq{0};
    ~State() {
        if (!counters) return;
        std::FILE* f = std::fopen(counters, "w");
        if (!f) return;
        for (auto& [k, v] : r)
            std::fprintf(f, "%.4f\t%llu\t%llu\t%s\n", v.cpu, (unsigned long long)v.calls, (unsigned long long)v.in, k.c_str());
        std::fclose(f);
    }
};
inline State& state() { static State s; return s; }
inline thread_local std::string outer;
inline thread_local std::string phase;
inline double now(clockid_t c) { timespec t{}; clock_gettime(c, &t); return double(t.tv_sec) + double(t.tv_nsec) * 1e-9; }
struct Timer {
    std::string key; std::uint64_t in; double t0; clockid_t c;
    Timer(std::string k, std::uint64_t n, clockid_t clk = CLOCK_THREAD_CPUTIME_ID) : key(std::move(k)), in(n), t0(now(clk)), c(clk) {}
    ~Timer() { const double d = now(c) - t0; auto& s = state(); std::lock_guard l(s.m); auto& r = s.r[key]; r.cpu += d; ++r.calls; r.in += in; }
};
struct Set { std::string& v; std::string old; Set(std::string& x, std::string n) : v(x), old(x) { v = std::move(n); } ~Set() { v = old; } };
template <class B> void dump(const std::string& name, const B& b) {
    auto& s = state();
    if (!s.dump) return;
    char num[32]; std::snprintf(num, sizeof num, "%04d-", s.seq++);
    std::string n = name;
    for (char& ch : n) if (ch == ' ' || ch == '/' || ch == '(' || ch == ')' || ch == '>') ch = '_';
    std::ofstream f(std::string(s.dump) + "/" + num + n, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}
} // namespace packer::research
'''
root = pathlib.Path("src")
(root / "core/research.hpp").write_text(HEADER)

def edit(name, pairs):
    p = root / name
    s = p.read_text(encoding="utf-8")
    s = '#include "core/research.hpp"\n' + s
    for a, b, *n in pairs:
        want = n[0] if n else 1
        assert s.count(a) == want, (name, a, s.count(a))
        s = s.replace(a, b)
    p.write_text(s, encoding="utf-8")

edit("engine/create.cpp", [(
    "        auto r = optimize_block(*raw, hint, cfg, stop, block_threads, task_budget);",
    "        research::dump(\"block-\" + hint.lane + (hint.dictionary ? (hint.dictionary->delta ? \"-delta\" : \"-dict\") : \"\"), *raw);\n"
    "        research::Timer rt(\"wall block \" + hint.lane, raw->size(), CLOCK_MONOTONIC);\n"
    "        auto r = optimize_block(*raw, hint, cfg, stop, block_threads, task_budget);")])
edit("engine/decompose.cpp", [
    ("    PACKER_TRY_ASSIGN(OptimizedBlock b, optimize_block(sample, hint, cfg, stop_));",
     "    research::Set rs(research::outer, \"guard \");\n"
     "    PACKER_TRY_ASSIGN(OptimizedBlock b, optimize_block(sample, hint, cfg, stop_));"),
    ("            r = tf.forward(data, tc);",
     "            research::Timer rt(\"wall transform \" + std::string(tf.info().key), data.size(), CLOCK_MONOTONIC);\n"
     "            r = tf.forward(data, tc);")])
edit("engine/optimizer.cpp", [
    ("        auto enc = encode_block(sample, stage_specs(t), ctx_for(t));",
     "        research::Set rs(research::phase, \"sample \");\n        auto enc = encode_block(sample, stage_specs(t), ctx_for(t));"),
    ("                    return encode_block(raw, specs, bc);",
     "                    research::Set rs(research::phase, \"full \");\n                    return encode_block(raw, specs, bc);"),
    ("            const Trial& t = trials[need_full[pos]];\n",
     "            research::Set rs(research::phase, \"full \");\n            const Trial& t = trials[need_full[pos]];\n"),
    ("            const Trial& first_trial = trials[need_full[pos]];\n",
     "            research::Set rs(research::phase, \"full \");\n            const Trial& first_trial = trials[need_full[pos]];\n"),
    ("        PACKER_TRY_STATUS(decode_block(eb.payload, d, check, ctx));",
     "        research::Timer rt(\"cpu \" + research::outer + \"verify\", raw.size());\n        PACKER_TRY_STATUS(decode_block(eb.payload, d, check, ctx));"),
    ("                auto run_slice = [&](std::size_t si) -> Result<OptimizedBlock> {",
     "                auto run_slice = [&](std::size_t si) -> Result<OptimizedBlock> {\n                    research::Set rs(research::outer, \"slices \");"),
])
edit("archive/pipeline.cpp", [(
    "            PACKER_TRY_ASSIGN(next, spec.method->encode(input, spec.params, ctx));",
    "            std::string rk = \"cpu \" + research::outer + research::phase + std::string(info.key);\n"
    "            for (const auto v : spec.params) rk += \",\" + std::to_string(v);\n"
    "            research::Timer rt(std::move(rk), input.size());\n"
    "            PACKER_TRY_ASSIGN(next, spec.method->encode(input, spec.params, ctx));")])
edit("transforms/deflate_rebuild.cpp", [
    ("                if (!matched && !oom.load(std::memory_order_relaxed) && !ctx_.expired())\n                    ++unmatched;",
     "                if (!matched && !oom.load(std::memory_order_relaxed) && !ctx_.expired()) {\n                    research::dump(\"deflate\", ps.body);\n                    ++unmatched;\n                }"),
    ("        } else if (!oom.load(std::memory_order_relaxed) && !ctx_.expired()) {\n            ++unmatched;",
     "        } else if (!oom.load(std::memory_order_relaxed) && !ctx_.expired()) {\n            research::dump(\"deflate\", ps.body);\n            ++unmatched;"),
])
print("patched")
