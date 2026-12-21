// Deterministic unit tests for all three D-0047 out-of-memory paths:
//   1. Optional candidate, estimate, or stream transform -> skip, warn (one
//      line naming what was skipped and the cap), exit 1, list in --json and
//      --explain, write valid archive that restores bit-exactly.
//   2. User-chosen codec (--codec or codec: rule, incl. Zopfli) -> store block
//      uncompressed, warn (one line naming codec and cap), exit 1, write valid
//      archive that restores bit-exactly.
//   3. Required allocation (dictionary training on by default, create buffer,
//      extraction, verification) -> exit 5, no archive / no committed output.
#include "archive_builders.hpp"
#include "cli/cli.hpp"
#include "codecs/zopfli_oom.h"
#include "config/profile.hpp"
#include "core/oom_inject.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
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

void write_ppmd_zstd_profile(const stdfs::path& path, std::uint64_t max_mem_mib = 200) {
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

TEST(OomPolicy, OptionalCandidateStage7SkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-stage7");
    const stdfs::path prof = tmp / "multi.json";
    write_ppmd_zstd_profile(prof, 200);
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

TEST(OomPolicy, OptionalCandidateStage4SampleSkipsWarnsAndExits1) {
    TempDir tmp("oom-opt-stage4");
    const stdfs::path prof = tmp / "multi.json";
    write_ppmd_zstd_profile(prof, 200);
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

TEST(OomPolicy, OptionalEstimateAndTransformOomSkipWarnAndExit1) {
    // Subcase A: dictionary gain/cost estimate OOM.
    {
        TempDir tmp("oom-opt-estimate");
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

    // Subcase B: optional stream transform (deflate-rebuild) OOM.
    {
        TempDir tmp("oom-opt-transform");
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
}

TEST(OomPolicy, UserChosenCodecOomStoresUncompressedWarnsAndExits1) {
    const Bytes payload = make_text_bytes(64u << 10);

    // Subcase A: --codec zstd, Stage 7 OOM (analysis_depth=0).
    {
        TempDir tmp("oom-codec-s7");
        const stdfs::path in_dir = tmp / "in";
        write_bytes(in_dir / "a.txt", payload);
        const stdfs::path arc = tmp / "a.pkra";
        const stdfs::path cfg_dir = tmp / "cfg";

        ScopedOomInjectHook hook([](OomPoint pt, std::string_view key, std::size_t) {
            return pt == OomPoint::block_encode && key == "zstd";
        });

        const CliResult jr = run_cli({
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
            "--json",
            "--quiet",
        });
        ASSERT_EQ(jr.code, 1) << jr.out << jr.err;
        const json doc = json::parse(jr.out);
        EXPECT_EQ(doc["stored_blocks"], 1);
        ASSERT_EQ(doc["skipped_candidates"].size(), 1u) << jr.out;
        EXPECT_EQ(doc["skipped_candidates"][0]["kind"], "codec");
        EXPECT_NE(doc["skipped_candidates"][0]["candidate"].get<std::string>().find("zstd"),
                  std::string::npos);
        EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
        expect_extracts_bit_exact(arc, tmp / "ex", "in/a.txt", payload);
    }

    // Subcase B: --codec zstd --profile Maximum, Stage 4 sample OOM (0.2.4 fault #1).
    {
        TempDir tmp("oom-codec-s4");
        const stdfs::path in_dir = tmp / "in";
        write_bytes(in_dir / "a.txt", payload);
        const stdfs::path arc = tmp / "a.pkra";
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
    }

    // Subcase C: codec:zstd format rule.
    {
        TempDir tmp("oom-codec-rule");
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
    }

    // Subcase D: --codec zopfli real allocator OOM via zopfli_oom hook (0.2.4 fault #2).
    {
        TempDir tmp("oom-codec-zopfli");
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
        EXPECT_NE(doc["skipped_candidates"][0]["candidate"].get<std::string>().find("zopfli"),
                  std::string::npos);
        EXPECT_EQ(doc["skipped_candidates"][0]["cap"], "200 MiB");
    }
}

TEST(OomPolicy, RequiredAllocationsExit5WithNoArchive) {
    // Subcase A: dictionary training (ON BY DEFAULT in Balanced; do not pass dictionaries.enabled=true).
    {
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

    // Subcase B: required read buffer allocation during archive creation.
    {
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

    // Subcases C & D: extraction and verification decode OOM.
    {
        TempDir tmp("oom-req-dec");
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

        const CliResult vr = run_cli({"verify", arc.string(), "--quiet"});
        ASSERT_EQ(vr.code, 5) << vr.out << vr.err;
        EXPECT_NE(vr.err.find("out_of_memory"), std::string::npos) << vr.err;
    }
}

} // namespace
