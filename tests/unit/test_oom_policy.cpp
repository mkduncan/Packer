// Deterministic standalone unit tests for all 17 D-0047 out-of-memory cases:
//   - Optional candidates, estimates, probes, and stream transforms -> skip,
//     warn (one line naming what was skipped and the cap), exit 1, list in
//     --json and --explain, write a valid archive that restores bit-exactly.
//   - User-chosen codec (--codec or codec: rule, incl. Zopfli) -> store block
//     uncompressed, warn (one line naming codec and cap), exit 1, write a valid
//     archive that restores bit-exactly.
//   - Required allocations (dictionary training on by default, create buffer,
//     extraction, verification) -> exit 5, no archive / no committed output.
//
// Each case is its own TEST(OomPolicy, ...) so no failure is masked by an
// earlier subcase when reverting individual production branches.
#include "archive_builders.hpp"
#include "cli/cli.hpp"
#include "codecs/zopfli_oom.h"
#include "config/profile.hpp"
#include "core/oom_inject.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace stdfs = std::filesystem;
using nlohmann::json;
using packer::Bytes;
using packer::testing::OomPoint;
using packer::testsupport::TempDir;

class ScopedOomInjectHook {
public:
    explicit ScopedOomInjectHook(packer::testing::OomInjectHook hook) {
        packer::testing::set_oom_inject_hook(std::move(hook));
    }
    ~ScopedOomInjectHook() { packer::testing::set_oom_inject_hook({}); }
    ScopedOomInjectHook(const ScopedOomInjectHook&) = delete;
    ScopedOomInjectHook& operator=(const ScopedOomInjectHook&) = delete;
};

class ScopedZopfliOom {
public:
    explicit ScopedZopfliOom(std::size_t after) { packer_zopfli_set_oom_after(after); }
    ~ScopedZopfliOom() { packer_zopfli_set_oom_after(0); }
    ScopedZopfliOom(const ScopedZopfliOom&) = delete;
    ScopedZopfliOom& operator=(const ScopedZopfliOom&) = delete;
};

struct CliResult {
    int code = -1;
    std::string out;
    std::string err;
};

CliResult run_cli(const std::vector<std::string>& args) {
    std::vector<std::string> full;
    full.reserve(args.size() + 1);
    full.emplace_back("packer");
    full.insert(full.end(), args.begin(), args.end());
    (void)std::fflush(stdout);
    (void)std::fflush(stderr);
    ::testing::internal::CaptureStdout();
    ::testing::internal::CaptureStderr();
    const int rc = packer::cli::run(full);
    (void)std::fflush(stdout);
    (void)std::fflush(stderr);
    std::string out = ::testing::internal::GetCapturedStdout();
    std::string err = ::testing::internal::GetCapturedStderr();
    return {rc, std::move(out), std::move(err)};
}

Bytes read_bytes(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_bytes(const stdfs::path& p, const Bytes& data) {
    stdfs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

void write_text(const stdfs::path& p, std::string_view text) {
    stdfs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
}

Bytes make_text_bytes(std::size_t target_bytes) {
    static constexpr std::string_view kLine =
        "packer_oom_policy_guard_alpha_beta_gamma_delta_epsilon_zeta_eta_theta_0123456789\n";
    Bytes out;
    out.reserve(target_bytes + kLine.size());
    while (out.size() < target_bytes)
        out.insert(out.end(), kLine.begin(), kLine.end());
    out.resize(target_bytes);
    return out;
}

Bytes make_monotonic_u32_bytes(std::size_t target_bytes) {
    Bytes out(target_bytes, 0);
    std::uint32_t v = 0x1000u;
    for (std::size_t i = 0; i + 4 <= target_bytes; i += 4) {
        out[i + 0] = static_cast<std::uint8_t>(v & 0xFFu);
        out[i + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
        out[i + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
        out[i + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
        v += 17u;
    }
    return out;
}

Bytes make_random_bytes(std::size_t target_bytes, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    Bytes out(target_bytes, 0);
    for (std::size_t i = 0; i < target_bytes; i += 8) {
        const std::uint64_t w = rng();
        for (std::size_t b = 0; b < 8 && i + b < target_bytes; ++b)
            out[i + b] = static_cast<std::uint8_t>((w >> (8 * b)) & 0xFFu);
    }
    return out;
}

std::string make_record_text(std::size_t bytes, std::uint64_t seed) {
    static constexpr char kAlnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::mt19937_64 g(seed);
    std::string s;
    for (std::uint64_t n = 0; s.size() < bytes; ++n) {
        s += "record " + std::to_string(n) + " id=";
        for (int i = 0; i < 16; ++i)
            s += kAlnum[g() % 36];
        s += " value=" + std::to_string(g() % 100000) + "\n";
    }
    s.resize(bytes);
    return s;
}

std::string edit_every(std::string s, std::size_t every, std::uint64_t seed) {
    std::mt19937_64 g(seed);
    for (std::size_t at = 0; at + every <= s.size(); at += every)
        s[at + static_cast<std::size_t>(g() % every)] = static_cast<char>('#' + g() % 8);
    return s;
}

bool has_temp_files(const stdfs::path& dir) {
    std::error_code ec;
    if (!stdfs::exists(dir, ec))
        return false;
    for (const auto& entry : stdfs::recursive_directory_iterator(dir, ec)) {
        if (entry.path().string().find(".packer-tmp") != std::string::npos)
            return true;
    }
    return false;
}

std::vector<std::string> warning_lines(const std::string& stderr_text) {
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos < stderr_text.size()) {
        const std::size_t nl = stderr_text.find('\n', pos);
        const std::string line =
            stderr_text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (line.rfind("warning:", 0) == 0)
            lines.push_back(line);
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
    return lines;
}

void write_ppmd_snappy_profile(const stdfs::path& path, std::uint64_t max_mem_mib = 200) {
    auto p = *packer::config::find_builtin("Maximum");
    p.name = "OomTestMulti";
    p.builtin = false;
    for (auto& [key, cs] : p.codecs)
        cs.enabled = (key == "ppmd" || key == "snappy");
    p.codecs["ppmd"].params["order"] = 64;
    p.codecs["ppmd"].params["memory_mib"] = 16;
    for (auto& [key, on] : p.transforms)
        on = false;
    p.dictionaries.enabled = false;
    p.deduplication.enabled = false;
    p.optimization.analysis_depth = 2;
    p.optimization.max_candidates = 4;
    p.optimization.max_concurrent_candidates = 1;
    p.solid.block_mib = 4;
    p.resources.max_memory_mib = max_mem_mib;
    p.resources.max_threads = 1;
    write_text(path, packer::config::profile_to_json(p));
}

void expect_extracts_bit_exact(const stdfs::path& archive, const stdfs::path& out_dir,
                               const std::string& rel_file, const Bytes& expected) {
    const CliResult xr = run_cli({"extract", archive.string(), "--output", out_dir.string(), "--quiet"});
    ASSERT_EQ(xr.code, 0) << xr.out << xr.err;
    EXPECT_EQ(read_bytes(out_dir / rel_file), expected);
}

// 1. Optional candidate (Stage 7 full encode).
TEST(OomPolicy, OptionalCandidateStage7SkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-stage7");
    const stdfs::path prof = tmp / "multi.json";
    write_ppmd_snappy_profile(prof, 200);
    const Bytes payload = make_text_bytes(1536u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "sample.txt", payload);
    const stdfs::path arc = tmp / "out.pkra";
    const stdfs::path arc_json = tmp / "out_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t n) {
        return pt == OomPoint::block_encode && key == "ppmd" && n > (1u << 20);
    });

    const CliResult cr = run_cli({"create", arc.string(), in_dir.string(), "--profile", prof.string(),
                                  "--config-dir", cfg_dir.string(), "--explain", "--quiet"});
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("ppmd"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;
    EXPECT_NE(cr.out.find("ppmd"), std::string::npos) << cr.out;

    expect_extracts_bit_exact(arc, tmp / "ex", "in/sample.txt", payload);

    const CliResult jr = run_cli({"create", arc_json.string(), in_dir.string(), "--profile", prof.string(),
                                  "--config-dir", cfg_dir.string(), "--json", "--quiet"});
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_TRUE(doc.contains("skipped_candidates"));
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "candidate");
    EXPECT_NE(doc["skipped_candidates"][0]["candidate"].get<std::string>().find("ppmd"), std::string::npos);
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
    EXPECT_EQ(doc["stored_blocks"], 0);
}

// 2. Optional candidate (Stage 4 sample encode).
TEST(OomPolicy, OptionalCandidateStage4SampleSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-stage4");
    const stdfs::path prof = tmp / "multi.json";
    write_ppmd_snappy_profile(prof, 200);
    const Bytes payload = make_text_bytes(1536u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "sample.txt", payload);
    const stdfs::path arc = tmp / "out.pkra";
    const stdfs::path arc_json = tmp / "out_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::block_encode && key == "ppmd";
    });

    const CliResult cr = run_cli({"create", arc.string(), in_dir.string(), "--profile", prof.string(),
                                  "--config-dir", cfg_dir.string(), "--explain", "--quiet"});
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("ppmd"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;

    expect_extracts_bit_exact(arc, tmp / "ex", "in/sample.txt", payload);

    const CliResult jr = run_cli({"create", arc_json.string(), in_dir.string(), "--profile", prof.string(),
                                  "--config-dir", cfg_dir.string(), "--json", "--quiet"});
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "candidate");
    EXPECT_NE(doc["skipped_candidates"][0]["candidate"].get<std::string>().find("ppmd"), std::string::npos);
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
    EXPECT_EQ(doc["stored_blocks"], 0);
}

// 3. Optional dictionary gain/cost estimate OOM.
TEST(OomPolicy, OptionalDictionaryEstimateOomSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-dict-est");
    const Bytes payload = make_text_bytes(2560u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "text.txt", payload);
    const stdfs::path arc = tmp / "est.pkra";
    const stdfs::path arc_json = tmp / "est_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::estimate_encode && key == "zstd";
    });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "solid.block_mib=1",
        "--set",
        "deduplication.enabled=false",
        "--set",
        "dictionaries.enabled=true",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_FALSE(warns.empty()) << cr.err;
    bool saw_dict = false;
    for (const auto& w : warns) {
        if (w.find("dictionary") != std::string::npos && w.find("200 MiB") != std::string::npos)
            saw_dict = true;
    }
    EXPECT_TRUE(saw_dict) << cr.err;
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;
    expect_extracts_bit_exact(arc, tmp / "ex", "in/text.txt", payload);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "solid.block_mib=1",
        "--set",
        "deduplication.enabled=false",
        "--set",
        "dictionaries.enabled=true",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_FALSE(doc["skipped_candidates"].empty()) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "estimate");
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 4. Optional filter probe (Stage 6 pick_filters) OOM.
TEST(OomPolicy, OptionalFilterProbeOomSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-filter-probe");
    const Bytes payload = make_monotonic_u32_bytes(64u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "data.bin", payload);
    const stdfs::path arc = tmp / "fp.pkra";
    const stdfs::path arc_json = tmp / "fp_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::filter_probe && key == "delta";
    });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_FALSE(warns.empty()) << cr.err;
    bool saw = false;
    for (const auto& w : warns) {
        if (w.find("filter probe (delta)") != std::string::npos && w.find("200 MiB") != std::string::npos)
            saw = true;
    }
    EXPECT_TRUE(saw) << cr.err;
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;
    expect_extracts_bit_exact(arc, tmp / "ex", "in/data.bin", payload);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_FALSE(doc["skipped_candidates"].empty()) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "estimate");
    EXPECT_EQ(doc["skipped_candidates"][0]["candidate"], "filter probe (delta)");
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 5. Optional Stage 2 LZ4 compressibility probe OOM.
TEST(OomPolicy, OptionalLz4ProbeOomSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-lz4-probe");
    const Bytes payload = make_random_bytes(64u << 10, 0x5eed1234ull);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "rand.bin", payload);
    const stdfs::path arc = tmp / "lz4p.pkra";
    const stdfs::path arc_json = tmp / "lz4p_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook(
        [](OomPoint pt, std::string_view, std::size_t) { return pt == OomPoint::lz4_probe; });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("lz4 compressibility probe"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;
    expect_extracts_bit_exact(arc, tmp / "ex", "in/rand.bin", payload);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "estimate");
    EXPECT_EQ(doc["skipped_candidates"][0]["candidate"], "lz4 compressibility probe");
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 6. Optional delta-coding estimate OOM.
TEST(OomPolicy, OptionalDeltaEstimateOomSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-delta-est");
    const std::string s1 = make_record_text(600u << 10, 0x11223344ull);
    const std::string s2 = edit_every(s1, 2000, 0x55667788ull);
    const Bytes b1(reinterpret_cast<const std::uint8_t*>(s1.data()),
                   reinterpret_cast<const std::uint8_t*>(s1.data() + s1.size()));
    const Bytes b2(reinterpret_cast<const std::uint8_t*>(s2.data()),
                   reinterpret_cast<const std::uint8_t*>(s2.data() + s2.size()));
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "v1.txt", b1);
    write_bytes(in_dir / "v2.txt", b2);
    const stdfs::path arc = tmp / "delta.pkra";
    const stdfs::path arc_json = tmp / "delta_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook(
        [](OomPoint pt, std::string_view, std::size_t) { return pt == OomPoint::delta_estimate; });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "solid.enabled=true",
        "--set",
        "solid.block_mib=1",
        "--set",
        "deduplication.enabled=true",
        "--set",
        "deduplication.similarity_detection=true",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_FALSE(warns.empty()) << cr.err;
    bool saw = false;
    for (const auto& w : warns) {
        if (w.find("delta estimate") != std::string::npos && w.find("200 MiB") != std::string::npos)
            saw = true;
    }
    EXPECT_TRUE(saw) << cr.err;
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;

    const stdfs::path ex_dir = tmp / "ex";
    const CliResult xr = run_cli({"extract", arc.string(), "--output", ex_dir.string(), "--quiet"});
    ASSERT_EQ(xr.code, 0) << xr.out << xr.err;
    EXPECT_EQ(read_bytes(ex_dir / "in/v1.txt"), b1);
    EXPECT_EQ(read_bytes(ex_dir / "in/v2.txt"), b2);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "solid.enabled=true",
        "--set",
        "solid.block_mib=1",
        "--set",
        "deduplication.enabled=true",
        "--set",
        "deduplication.similarity_detection=true",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_FALSE(doc["skipped_candidates"].empty()) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "estimate");
    EXPECT_NE(doc["skipped_candidates"][0]["candidate"].get<std::string>().find("delta estimate"),
              std::string::npos);
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 7. Optional stream transform forward OOM.
TEST(OomPolicy, OptionalTransformForwardOomSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-tf-fwd");
    const Bytes inner = make_text_bytes(64u << 10);
    const Bytes gz = packer::testdata::gzip_member(inner, 6, "payload.txt");
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "payload.gz", gz);
    const stdfs::path arc = tmp / "tf.pkra";
    const stdfs::path arc_json = tmp / "tf_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::transform_forward && key == "deflate-rebuild";
    });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Maximum",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("deflate-rebuild"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;
    EXPECT_NE(cr.out.find("deflate-rebuild"), std::string::npos) << cr.out;
    expect_extracts_bit_exact(arc, tmp / "ex", "in/payload.gz", gz);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--profile",
        "Maximum",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "transform");
    EXPECT_EQ(doc["skipped_candidates"][0]["candidate"], "deflate-rebuild");
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 8. Optional stream transform inverse-verification OOM.
TEST(OomPolicy, OptionalTransformInverseOomSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-tf-inv");
    const std::string inner_str = make_record_text(128u << 10, 0x99887766ull);
    const Bytes inner(reinterpret_cast<const std::uint8_t*>(inner_str.data()),
                      reinterpret_cast<const std::uint8_t*>(inner_str.data() + inner_str.size()));
    const Bytes gz = packer::testdata::gzip_member(inner, 6, "payload.txt");
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "payload.gz", gz);
    const stdfs::path arc = tmp / "tfi.pkra";
    const stdfs::path arc_json = tmp / "tfi_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::transform_inverse && key == "deflate-rebuild";
    });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Maximum",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("deflate-rebuild"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;
    expect_extracts_bit_exact(arc, tmp / "ex", "in/payload.gz", gz);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--profile",
        "Maximum",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "transform");
    EXPECT_EQ(doc["skipped_candidates"][0]["candidate"], "deflate-rebuild");
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 9. Optional transform-guard estimate OOM.
TEST(OomPolicy, OptionalTransformGuardOomSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-tf-guard");
    const std::string inner_str = make_record_text(128u << 10, 0x99887766ull);
    const Bytes inner(reinterpret_cast<const std::uint8_t*>(inner_str.data()),
                      reinterpret_cast<const std::uint8_t*>(inner_str.data() + inner_str.size()));
    const Bytes gz = packer::testdata::gzip_member(inner, 6, "payload.txt");
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "payload.gz", gz);
    const stdfs::path arc = tmp / "tfg.pkra";
    const stdfs::path arc_json = tmp / "tfg_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook(
        [](OomPoint pt, std::string_view, std::size_t) { return pt == OomPoint::transform_guard; });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Maximum",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));

    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("transform guard"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;
    expect_extracts_bit_exact(arc, tmp / "ex", "in/payload.gz", gz);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--profile",
        "Maximum",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "estimate");
    EXPECT_EQ(doc["skipped_candidates"][0]["candidate"], "transform guard");
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 10. User-chosen --codec zstd, Stage 7 OOM (analysis_depth=0).
TEST(OomPolicy, UserChosenCodecStage7OomStoresUncompressedWarnsAndExits1) {
    TempDir tmp("oom-codec-s7");
    const Bytes payload = make_text_bytes(64u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "a.txt", payload);
    const stdfs::path arc = tmp / "a.pkra";
    const stdfs::path arc_json = tmp / "a_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::block_encode && key == "zstd";
    });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--codec",
        "zstd",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "optimization.analysis_depth=0",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("zstd"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    expect_extracts_bit_exact(arc, tmp / "ex", "in/a.txt", payload);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--codec",
        "zstd",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "optimization.analysis_depth=0",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    EXPECT_EQ(doc["stored_blocks"], 1);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "codec");
    EXPECT_NE(doc["skipped_candidates"][0]["candidate"].get<std::string>().find("zstd"), std::string::npos);
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 11. User-chosen --codec zstd --profile Maximum, Stage 4 sample OOM (0.2.4 fault #1).
TEST(OomPolicy, UserChosenCodecStage4SampleOomStoresUncompressedWarnsAndExits1) {
    TempDir tmp("oom-codec-s4");
    const Bytes payload = make_text_bytes(64u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "a.txt", payload);
    const stdfs::path arc = tmp / "a.pkra";
    const stdfs::path arc_json = tmp / "a_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::block_encode && key == "zstd";
    });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Maximum",
        "--codec",
        "zstd",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("zstd"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    EXPECT_NE(cr.out.find("stored raw"), std::string::npos) << cr.out;
    EXPECT_NE(cr.out.find("skipped candidates:"), std::string::npos) << cr.out;
    expect_extracts_bit_exact(arc, tmp / "ex", "in/a.txt", payload);

    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--profile",
        "Maximum",
        "--codec",
        "zstd",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    EXPECT_EQ(doc["stored_blocks"], 1);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "codec");
}

// 12. User-chosen codec:zstd format rule OOM.
TEST(OomPolicy, UserChosenCodecFormatRuleOomStoresUncompressedWarnsAndExits1) {
    TempDir tmp("oom-codec-rule");
    const Bytes payload = make_text_bytes(64u << 10);
    auto p = *packer::config::find_builtin("Balanced");
    p.name = "RuleCodecOom";
    p.builtin = false;
    p.dictionaries.enabled = false;
    p.resources.max_memory_mib = 200;
    p.resources.max_threads = 1;
    p.format_rules.push_back({"*.txt", "codec:zstd", 10});
    const stdfs::path prof = tmp / "rule.json";
    write_text(prof, packer::config::profile_to_json(p));

    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "a.txt", payload);
    const stdfs::path arc = tmp / "a.pkra";
    const stdfs::path arc_json = tmp / "a_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::block_encode && key == "zstd";
    });

    const CliResult cr = run_cli({"create", arc.string(), in_dir.string(), "--profile", prof.string(),
                                  "--config-dir", cfg_dir.string(), "--explain", "--quiet"});
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("zstd"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    expect_extracts_bit_exact(arc, tmp / "ex", "in/a.txt", payload);

    const CliResult jr = run_cli({"create", arc_json.string(), in_dir.string(), "--profile", prof.string(),
                                  "--config-dir", cfg_dir.string(), "--json", "--quiet"});
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    EXPECT_EQ(doc["stored_blocks"], 1);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "codec");
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 13. User-chosen --codec zopfli real allocator OOM via zopfli_oom hook (0.2.4 fault #2).
TEST(OomPolicy, UserChosenZopfliOomStoresUncompressedWarnsAndExits1) {
    TempDir tmp("oom-codec-zopfli");
    const Bytes payload = make_text_bytes(64u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "a.txt", payload);
    const stdfs::path arc = tmp / "zop.pkra";
    const stdfs::path arc_json = tmp / "zop_json.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedZopfliOom zop_oom(5);

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--codec",
        "zopfli",
        "--level",
        "1",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "optimization.analysis_depth=0",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--explain",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 1) << cr.out << cr.err;
    ASSERT_TRUE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));
    const auto warns = warning_lines(cr.err);
    ASSERT_EQ(warns.size(), 1u) << cr.err;
    EXPECT_NE(warns[0].find("zopfli"), std::string::npos) << warns[0];
    EXPECT_NE(warns[0].find("200 MiB"), std::string::npos) << warns[0];
    expect_extracts_bit_exact(arc, tmp / "ex", "in/a.txt", payload);

    packer_zopfli_set_oom_after(5);
    const CliResult jr = run_cli({
        "create",
        arc_json.string(),
        in_dir.string(),
        "--codec",
        "zopfli",
        "--level",
        "1",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "optimization.analysis_depth=0",
        "--set",
        "dictionaries.enabled=false",
        "--set",
        "resources.max_memory_mib=200",
        "--json",
        "--quiet",
    });
    ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
    const json doc = json::parse(jr.out);
    EXPECT_EQ(doc["stored_blocks"], 1);
    ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
    EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "codec");
    EXPECT_NE(doc["skipped_candidates"][0]["candidate"].get<std::string>().find("zopfli"), std::string::npos);
    EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
}

// 14. Required dictionary training OOM (ON BY DEFAULT in Balanced).
TEST(OomPolicy, RequiredDictionaryTrainingOomExits5WithNoArchive) {
    TempDir tmp("oom-req-dict");
    const Bytes payload = make_text_bytes(1536u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "a.txt", payload);
    const stdfs::path arc = tmp / "dict.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook(
        [](OomPoint pt, std::string_view, std::size_t) { return pt == OomPoint::dictionary_train; });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "solid.block_mib=1",
        "--set",
        "deduplication.enabled=false",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 5) << cr.out << cr.err;
    EXPECT_NE(cr.err.find("out_of_memory"), std::string::npos) << cr.err;
    EXPECT_NE(cr.err.find("dictionary training"), std::string::npos) << cr.err;
    EXPECT_FALSE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));
}

// 15. Required read buffer allocation OOM during archive creation.
TEST(OomPolicy, RequiredCreateBufferOomExits5WithNoArchive) {
    TempDir tmp("oom-req-buf");
    const Bytes payload = make_text_bytes(64u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "a.txt", payload);
    const stdfs::path arc = tmp / "buf.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    ScopedOomInjectHook hook(
        [](OomPoint pt, std::string_view, std::size_t) { return pt == OomPoint::create_buffer; });

    const CliResult cr = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--profile",
        "Balanced",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--quiet",
    });
    ASSERT_EQ(cr.code, 5) << cr.out << cr.err;
    EXPECT_NE(cr.err.find("out of memory"), std::string::npos) << cr.err;
    EXPECT_FALSE(stdfs::exists(arc));
    EXPECT_FALSE(has_temp_files(tmp.path()));
}

// 16. Required extraction decode OOM.
TEST(OomPolicy, RequiredExtractDecodeOomExits5WithNoOutput) {
    TempDir tmp("oom-req-extract");
    const Bytes payload = make_text_bytes(64u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "a.txt", payload);
    const stdfs::path arc = tmp / "good.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    const CliResult mk = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--codec",
        "zstd",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--quiet",
    });
    ASSERT_EQ(mk.code, 0) << mk.out << mk.err;

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::block_decode && key == "zstd";
    });

    const stdfs::path ex_dir = tmp / "ex";
    const CliResult xr = run_cli({"extract", arc.string(), "--output", ex_dir.string(), "--quiet"});
    ASSERT_EQ(xr.code, 5) << xr.out << xr.err;
    EXPECT_NE(xr.err.find("out of memory"), std::string::npos) << xr.err;
    EXPECT_FALSE(stdfs::exists(ex_dir / "in/a.txt"));
    EXPECT_FALSE(has_temp_files(ex_dir));
}

// 17. Required verification decode OOM.
TEST(OomPolicy, RequiredVerifyDecodeOomExits5) {
    TempDir tmp("oom-req-verify");
    const Bytes payload = make_text_bytes(64u << 10);
    const stdfs::path in_dir = tmp / "in";
    write_bytes(in_dir / "a.txt", payload);
    const stdfs::path arc = tmp / "good.pkra";
    const stdfs::path cfg_dir = tmp / "cfg";

    const CliResult mk = run_cli({
        "create",
        arc.string(),
        in_dir.string(),
        "--codec",
        "zstd",
        "--config-dir",
        cfg_dir.string(),
        "--threads",
        "1",
        "--set",
        "dictionaries.enabled=false",
        "--quiet",
    });
    ASSERT_EQ(mk.code, 0) << mk.out << mk.err;

    ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
        return pt == OomPoint::block_decode && key == "zstd";
    });

    const CliResult vr = run_cli({"verify", arc.string(), "--quiet"});
    ASSERT_EQ(vr.code, 5) << vr.out << vr.err;
    EXPECT_NE(vr.err.find("out_of_memory"), std::string::npos) << vr.err;
}

} // namespace
