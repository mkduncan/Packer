// Unit tests for proactive codec memory-cap fitting (Item 6, D-0092).
#include "cli/cli.hpp"
#include "config/profile.hpp"
#include "core/oom_inject.hpp"
#include "core/system_info.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/optimizer.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace {

namespace stdfs = std::filesystem;
using packer::Bytes;
using packer::ByteSpan;
using packer::ParamValues;
using packer::Registry;
using packer::testsupport::TempDir;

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
    return {rc, ::testing::internal::GetCapturedStdout(), ::testing::internal::GetCapturedStderr()};
}

Bytes make_compressible(std::size_t n) {
    static constexpr std::string_view kLine =
        "packer_memory_fit_alpha_beta_gamma_delta_epsilon_zeta_eta_theta_0123456789abcdef\n";
    Bytes out;
    out.reserve(n + kLine.size());
    while (out.size() < n)
        out.insert(out.end(), kLine.begin(), kLine.end());
    out.resize(n);
    return out;
}

Bytes read_all(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_all(const stdfs::path& p, const Bytes& data) {
    stdfs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

TEST(MemoryFit, EveryAdjustableCodecFitsAndRoundTrips) {
    struct Case {
        const char* key;
        std::vector<std::pair<std::string_view, std::int64_t>> overrides;
        std::uint64_t raw_size;
        std::uint64_t max_bytes;
    };
    const std::vector<Case> cases = {
        {"zstd", {{"level", 22}, {"window_log", 27}, {"long", 1}}, 256u << 10, 64u << 20},
        {"brotli", {{"quality", 11}, {"lgwin", 26}}, 256u << 10, 64u << 20},
        {"lzma2", {{"preset", 9}, {"extreme", 1}, {"dict_log", 26}}, 256u << 10, 64u << 20},
        {"lzma", {{"preset", 9}, {"extreme", 1}, {"dict_log", 26}}, 256u << 10, 64u << 20},
        {"ppmd", {{"order", 8}, {"memory_mib", 64}}, 256u << 10, 16u << 20},
        {"bsc", {{"lzp_hash", 20}}, 256u << 10, 8u << 20},
        {"kanzi", {{"level", 9}, {"block_mib", 32}}, 256u << 10, 48u << 20},
        {"zpaq", {{"level", 5}}, 128u << 10, 128u << 20},
        {"bzip2", {{"block_size", 9}}, 256u << 10, 2u << 20},
    };
    const auto& reg = Registry::instance();
    for (const auto& tc : cases) {
        const auto* entry = reg.find(tc.key);
        ASSERT_NE(entry, nullptr) << tc.key;
        ASSERT_NE(entry->block, nullptr) << tc.key;
        ParamValues p = packer::default_params(entry->info);
        for (const auto& [k, v] : tc.overrides) {
            const auto idx = packer::param_index(entry->info, k);
            ASSERT_TRUE(idx.has_value()) << tc.key << "." << k;
            p[*idx] = v;
        }
        const auto fitted = entry->block->fit_memory(p, tc.raw_size, tc.max_bytes);
        ASSERT_TRUE(fitted.has_value()) << tc.key << " could not fit " << tc.max_bytes << " B";
        EXPECT_TRUE(entry->block->check_params(*fitted).has_value()) << tc.key;
        EXPECT_LE(entry->block->encode_memory(*fitted, tc.raw_size), tc.max_bytes) << tc.key;

        const Bytes in = make_compressible(static_cast<std::size_t>(tc.raw_size));
        packer::BlockContext ctx;
        const auto enc = entry->block->encode(in, *fitted, ctx);
        ASSERT_TRUE(enc.has_value()) << tc.key << ": " << enc.error().message;
        Bytes back(in.size());
        const auto dec = entry->block->decode(*enc, back, *fitted, ctx);
        ASSERT_TRUE(dec.has_value()) << tc.key << ": " << dec.error().message;
        EXPECT_EQ(back, in) << tc.key;
    }
}

TEST(MemoryFit, CappedCreateIsDeterministicAcrossThreadCounts) {
    TempDir tmp("memfit-det");
    const stdfs::path in_dir = tmp / "in";
    const Bytes text_a = make_compressible(2u << 20);
    Bytes bin_b(2u << 20);
    for (std::size_t i = 0; i < bin_b.size(); ++i)
        bin_b[i] = static_cast<std::uint8_t>((i * 131u + (i >> 8) * 17u) & 0xFFu);
    write_all(in_dir / "notes.txt", text_a);
    write_all(in_dir / "data.bin", bin_b);

    const stdfs::path cfg_dir = tmp / "cfg";
    const stdfs::path arc1 = tmp / "t1.pkra";
    const stdfs::path arc4 = tmp / "t4.pkra";

    const CliResult r1 = run_cli({"create", arc1.string(), in_dir.string(), "--profile", "Maximum",
                                  "--config-dir", cfg_dir.string(), "--set", "resources.max_memory_mib=200",
                                  "--deterministic", "--threads", "1", "--quiet"});
    ASSERT_EQ(r1.code, 0) << r1.out << r1.err;
    EXPECT_EQ(r1.err.find("warning:"), std::string::npos) << r1.err;

    const CliResult r4 = run_cli({"create", arc4.string(), in_dir.string(), "--profile", "Maximum",
                                  "--config-dir", cfg_dir.string(), "--set", "resources.max_memory_mib=200",
                                  "--deterministic", "--threads", "4", "--quiet"});
    ASSERT_EQ(r4.code, 0) << r4.out << r4.err;
    EXPECT_EQ(r4.err.find("warning:"), std::string::npos) << r4.err;

    EXPECT_EQ(read_all(arc1), read_all(arc4));

    const stdfs::path ex_dir = tmp / "ex";
    const CliResult xr = run_cli({"extract", arc4.string(), "--output", ex_dir.string(), "--quiet"});
    ASSERT_EQ(xr.code, 0) << xr.out << xr.err;
    EXPECT_EQ(read_all(ex_dir / "in/notes.txt"), text_a);
    EXPECT_EQ(read_all(ex_dir / "in/data.bin"), bin_b);
}

TEST(MemoryFit, UncappedLeavesSettingsUntouched) {
    auto p = *packer::config::find_builtin("Maximum");
    p.resources.max_memory_mib = 0;
    p.resources.max_task_memory_mib = 0;
    if (packer::sysinfo::process_memory_limit_bytes() != 0)
        GTEST_SKIP() << "process already runs under an OS memory limit";
    EXPECT_EQ(packer::engine::effective_memory_budget(p), 0u);
    const auto cfg = packer::engine::make_optimizer_config(p, true, std::chrono::steady_clock::now());
    EXPECT_EQ(cfg.codec_memory_budget, 0u);

    // Effective budget must be monotonically non-decreasing across the overhead cliffs.
    std::uint64_t prev = 0;
    for (const std::uint64_t mib : {16u, 32u, 48u, 64u, 65u, 80u, 100u, 160u, 200u, 512u}) {
        p.resources.max_memory_mib = mib;
        const std::uint64_t cur = packer::engine::effective_memory_budget(p);
        EXPECT_GE(cur, prev) << "non-monotonic budget at max_memory_mib=" << mib;
        prev = cur;
    }
    p.resources.max_memory_mib = 0;
    struct ScopedCgroup {
        explicit ScopedCgroup(std::optional<std::uint64_t> v) {
            packer::sysinfo::set_cgroup_memory_limit_override_for_test(v);
        }
        ~ScopedCgroup() { packer::sysinfo::set_cgroup_memory_limit_override_for_test(std::nullopt); }
    };
    prev = 0;
    for (const std::uint64_t mib : {40u, 64u, 79u, 81u, 96u, 97u, 100u, 159u, 161u, 200u, 256u}) {
        ScopedCgroup cg(mib << 20);
        const std::uint64_t cur = packer::engine::effective_memory_budget(p);
        EXPECT_GE(cur, prev) << "non-monotonic cgroup budget at " << mib << " MiB";
        prev = cur;
    }
}

TEST(MemoryFit, CgroupLimitSetsDefaultCapAndNamesCgroupInWarning) {
    using packer::sysinfo::parse_cgroup_memory_limit;
    constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
    constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;
    EXPECT_EQ(parse_cgroup_memory_limit("max\n", "", "", 16 * kGiB), 0u);
    EXPECT_EQ(parse_cgroup_memory_limit("0\n", "", "", 16 * kGiB), 0u);
    EXPECT_EQ(parse_cgroup_memory_limit("9223372036854771712\n", "", "", 16 * kGiB), 0u);
    EXPECT_EQ(parse_cgroup_memory_limit("17179869184\n", "", "", 16 * kGiB), 0u); // == host phys
    EXPECT_EQ(parse_cgroup_memory_limit("268435456\n", "", "", 16 * kGiB), 256 * kMiB);
    EXPECT_EQ(parse_cgroup_memory_limit("", "536870912\n", "cache 0\nhierarchical_memory_limit 268435456\n",
                                        16 * kGiB),
              256 * kMiB);

    struct ScopedCgroup {
        explicit ScopedCgroup(std::optional<std::uint64_t> v) {
            packer::sysinfo::set_cgroup_memory_limit_override_for_test(v);
        }
        ~ScopedCgroup() { packer::sysinfo::set_cgroup_memory_limit_override_for_test(std::nullopt); }
    };
    struct ScopedOom {
        explicit ScopedOom(packer::testing::OomInjectHook h) {
            packer::testing::set_oom_inject_hook(std::move(h));
        }
        ~ScopedOom() { packer::testing::set_oom_inject_hook({}); }
    };

    {
        ScopedCgroup cg(4 * kGiB);
        auto p = *packer::config::find_builtin("Maximum");
        p.resources.max_memory_mib = 0;
        p.resources.max_task_memory_mib = 0;
        EXPECT_EQ(packer::engine::effective_memory_budget(p), 0u);
    }

    {
        ScopedCgroup cg(256 * kMiB);
        const auto lim = packer::sysinfo::process_memory_limit();
        ASSERT_TRUE(lim.from_cgroup);
        EXPECT_EQ(lim.bytes, 256 * kMiB);

        auto p = *packer::config::find_builtin("Maximum");
        p.resources.max_memory_mib = 0;
        p.resources.max_task_memory_mib = 0;
        EXPECT_EQ(packer::engine::effective_memory_budget(p), 160 * kMiB);
        EXPECT_EQ(packer::sysinfo::format_memory_cap(0, 0), "256 MiB (cgroup)");
        EXPECT_EQ(packer::sysinfo::format_memory_cap(200 * kMiB, 0), "200 MiB");

        TempDir tmp("memfit-cgroup");
        const stdfs::path in_dir = tmp / "in";
        write_all(in_dir / "a.txt", make_compressible(64u << 10));
        const stdfs::path cfg_dir = tmp / "cfg";
        const stdfs::path arc = tmp / "out.pkra";
        ScopedOom oom([](packer::testing::OomPoint pt, std::string_view key, std::size_t) {
            return pt == packer::testing::OomPoint::block_encode && key == "ppmd";
        });
        const CliResult r = run_cli({"create", arc.string(), in_dir.string(), "--profile", "Maximum",
                                     "--config-dir", cfg_dir.string(), "--set", "resources.max_memory_mib=0",
                                     "--set", "codecs.ppmd.enabled=true", "--set",
                                     "codecs.snappy.enabled=true", "--threads", "1", "--quiet"});
        ASSERT_EQ(r.code, 1) << r.out << r.err;
        EXPECT_NE(r.err.find("warning:"), std::string::npos) << r.err;
        EXPECT_NE(r.err.find("256 MiB (cgroup)"), std::string::npos) << r.err;
    }
}

TEST(MemoryFit, HundredSkipsPrintOneWarningPerMethodWhileJsonListsAll) {
    struct ScopedOom {
        explicit ScopedOom(packer::testing::OomInjectHook h) {
            packer::testing::set_oom_inject_hook(std::move(h));
        }
        ~ScopedOom() { packer::testing::set_oom_inject_hook({}); }
    };

    TempDir tmp("memfit-100skips");
    const stdfs::path in_dir = tmp / "in";
    // Distinct compressible files so deduplication does not collapse them.
    for (int i = 0; i < 110; ++i) {
        Bytes data = make_compressible(4096);
        const std::string tag = std::to_string(i) + "_unique_";
        for (std::size_t j = 0; j < tag.size() && j < data.size(); ++j)
            data[j] = static_cast<std::uint8_t>(tag[j]);
        write_all(in_dir / ("f" + std::to_string(i) + ".txt"), data);
    }
    const stdfs::path cfg_dir = tmp / "cfg";
    // Write a minimal profile with solid disabled and only ppmd + snappy enabled.
    const stdfs::path prof = tmp / "prof.json";
    {
        auto p = *packer::config::find_builtin("Maximum");
        p.name = "MemFitSkipTest";
        p.solid.enabled = false;
        p.solid.block_mib = 1;
        p.deduplication.enabled = false;
        p.dictionaries.enabled = false;
        p.resources.max_memory_mib = 200;
        p.resources.max_task_memory_mib = 0;
        p.optimization.analysis_depth = 3;
        p.optimization.max_candidates = 4;
        p.format_rules.clear();
        for (int i = 0; i < 110; ++i)
            p.format_rules.push_back(
                {"f" + std::to_string(i) + ".txt", "solid:g" + std::to_string(i), 0, {}});
        p.codecs.clear();
        p.transforms.clear();
        p.codecs["snappy"].enabled = true;
        p.codecs["ppmd"].enabled = true;
        std::ofstream pf(prof);
        pf << packer::config::profile_to_json(p);
    }

    ScopedOom oom([](packer::testing::OomPoint pt, std::string_view key, std::size_t) {
        return pt == packer::testing::OomPoint::block_encode && key == "ppmd";
    });

    const stdfs::path arc_txt = tmp / "txt.pkra";
    const CliResult rt =
        run_cli({"create", arc_txt.string(), in_dir.string(), "--profile", prof.string(), "--config-dir",
                 cfg_dir.string(), "--explain", "--threads", "1", "--quiet"});
    ASSERT_EQ(rt.code, 1) << rt.out << rt.err;
    std::size_t warn_lines = 0;
    std::size_t pos = 0;
    while ((pos = rt.err.find("warning:", pos)) != std::string::npos) {
        ++warn_lines;
        pos += 8;
    }
    EXPECT_EQ(warn_lines, 1u) << rt.err;
    EXPECT_NE(rt.err.find("ppmd"), std::string::npos) << rt.err;
    EXPECT_NE(rt.err.find("200 MiB"), std::string::npos) << rt.err;
    EXPECT_NE(rt.err.find("110 times"), std::string::npos) << rt.err;
    EXPECT_NE(rt.out.find("110 times"), std::string::npos) << rt.out;

    const stdfs::path arc_js = tmp / "js.pkra";
    const CliResult rj = run_cli({"create", arc_js.string(), in_dir.string(), "--profile", prof.string(),
                                  "--config-dir", cfg_dir.string(), "--json", "--threads", "1", "--quiet"});
    ASSERT_EQ(rj.code, 1) << rj.out << rj.err;
    const auto j = nlohmann::json::parse(rj.out);
    ASSERT_TRUE(j.contains("skipped_candidates"));
    EXPECT_EQ(j["skipped_candidates"].size(), 110u);
    ASSERT_TRUE(j.contains("issues"));
    EXPECT_EQ(j["issues"].size(), 1u);
}

TEST(MemoryFit, OverBudgetFallbackReservesActualMemory) {
    using packer::engine::BlockHint;
    using packer::engine::OptimizerConfig;
    const auto& reg = Registry::instance();
    auto make_cand = [&](std::string_view key,
                         const std::vector<std::pair<std::string_view, std::int64_t>>& overrides) {
        const auto* entry = reg.find(key);
        EXPECT_NE(entry, nullptr) << key;
        EXPECT_NE(entry->block, nullptr) << key;
        ParamValues p = packer::default_params(entry->info);
        for (const auto& [k, v] : overrides) {
            const auto idx = packer::param_index(entry->info, k);
            EXPECT_TRUE(idx.has_value()) << key << "." << k;
            p[*idx] = v;
        }
        return OptimizerConfig::Candidate{entry, std::move(p)};
    };

    constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
    constexpr std::uint64_t kBlock = 1u * kMiB;
    const BlockHint hint;

    // 1. Reviewer's exact scenario: kanzi(level=9) + zpaq(level=5) on 1 MiB with 16 MiB cap.
    {
        auto kanzi = make_cand("kanzi", {{"level", 9}});
        auto zpaq = make_cand("zpaq", {{"level", 5}});
        ASSERT_FALSE(kanzi.method->block->fit_memory(kanzi.params, kBlock, 16u * kMiB).has_value());
        ASSERT_FALSE(zpaq.method->block->fit_memory(zpaq.params, kBlock, 16u * kMiB).has_value());
        const std::uint64_t kanzi_mem = kanzi.method->block->encode_memory(kanzi.params, kBlock);
        const std::uint64_t zpaq_mem = zpaq.method->block->encode_memory(zpaq.params, kBlock);
        const std::uint64_t expected = std::min(kanzi_mem, zpaq_mem);
        ASSERT_GT(expected, 16u * kMiB);

        OptimizerConfig cfg;
        cfg.codec_memory_budget = 16u * kMiB;
        cfg.candidates = {kanzi, zpaq};
        EXPECT_EQ(packer::engine::estimate_block_encode_memory(cfg, hint, kBlock), expected);
    }

    // 2. Fast two-codec scenario: bsc default + brotli(quality=9, lgwin=22) on 1 MiB with 6 MiB cap.
    {
        auto bsc = make_cand("bsc", {});
        auto brotli = make_cand("brotli", {{"quality", 9}, {"lgwin", 22}});
        ASSERT_FALSE(bsc.method->block->fit_memory(bsc.params, kBlock, 6u * kMiB).has_value());
        ASSERT_FALSE(brotli.method->block->fit_memory(brotli.params, kBlock, 6u * kMiB).has_value());
        const std::uint64_t bsc_mem = bsc.method->block->encode_memory(bsc.params, kBlock);
        const std::uint64_t brotli_mem = brotli.method->block->encode_memory(brotli.params, kBlock);
        const std::uint64_t expected = std::min(bsc_mem, brotli_mem);
        ASSERT_GT(expected, 6u * kMiB);

        OptimizerConfig cfg;
        cfg.codec_memory_budget = 6u * kMiB;
        cfg.candidates = {bsc, brotli};
        EXPECT_EQ(packer::engine::estimate_block_encode_memory(cfg, hint, kBlock), expected);
    }

    // 3. Mixed max_decode_memory edge case: ppmd(memory_mib=4) fits codec_memory_budget (8 MiB)
    //    only to be rejected by max_decode_memory (5,500,000 B); brotli(quality=4, lgwin=10) fails
    //    fit_memory at 8 MiB (needs 10 MiB) but passes max_decode_memory (5,244,416 B).
    {
        constexpr std::uint64_t kDecCap = 5'500'000u;
        auto ppmd = make_cand("ppmd", {{"order", 6}, {"memory_mib", 4}});
        auto brotli = make_cand("brotli", {{"quality", 4}, {"lgwin", 10}});
        const auto pfit = ppmd.method->block->fit_memory(ppmd.params, kBlock, 8u * kMiB);
        ASSERT_TRUE(pfit.has_value());
        ASSERT_GT(ppmd.method->block->decode_memory(*pfit, kBlock), kDecCap);
        ASSERT_FALSE(brotli.method->block->fit_memory(brotli.params, kBlock, 8u * kMiB).has_value());
        const std::uint64_t brotli_enc = brotli.method->block->encode_memory(brotli.params, kBlock);
        ASSERT_LE(brotli.method->block->decode_memory(brotli.params, kBlock), kDecCap);
        ASSERT_GT(brotli_enc, 8u * kMiB);

        OptimizerConfig cfg;
        cfg.codec_memory_budget = 8u * kMiB;
        cfg.max_decode_memory = kDecCap;
        cfg.candidates = {ppmd, brotli};
        EXPECT_EQ(packer::engine::estimate_block_encode_memory(cfg, hint, kBlock), brotli_enc);
    }

    // 4. Non-fallback negative case: when zstd fits 16 MiB and zpaq(level=5) does not,
    //    the dropped zpaq candidate must NOT inflate the reservation.
    {
        auto zstd = make_cand("zstd", {{"level", 3}});
        auto zpaq = make_cand("zpaq", {{"level", 5}});
        ASSERT_TRUE(zstd.method->block->fit_memory(zstd.params, kBlock, 16u * kMiB).has_value());
        ASSERT_FALSE(zpaq.method->block->fit_memory(zpaq.params, kBlock, 16u * kMiB).has_value());

        OptimizerConfig cfg;
        cfg.codec_memory_budget = 16u * kMiB;
        cfg.candidates = {zstd, zpaq};
        EXPECT_LE(packer::engine::estimate_block_encode_memory(cfg, hint, kBlock), 16u * kMiB);
    }

    // 5. End-to-end create_archive + extract_archive with 4 x 1 MiB files, kanzi(1) + zpaq(1) only,
    //    max_memory_mib=64, max_task_memory_mib=16, threads=4.
    {
        TempDir tmp("memfit-fallback");
        const stdfs::path in_dir = tmp / "in";
        std::vector<Bytes> originals;
        for (int i = 0; i < 4; ++i) {
            Bytes data = make_compressible(static_cast<std::size_t>(kBlock));
            const std::string tag = "fallback_file_" + std::to_string(i) + "_";
            for (std::size_t j = 0; j < tag.size() && j < data.size(); ++j)
                data[j] = static_cast<std::uint8_t>(tag[j]);
            write_all(in_dir / ("f" + std::to_string(i) + ".txt"), data);
            originals.push_back(std::move(data));
        }

        auto p = *packer::config::find_builtin("Maximum");
        p.name = "MemFitFallbackTest";
        p.solid.enabled = false;
        p.solid.block_mib = 1;
        p.deduplication.enabled = false;
        p.dictionaries.enabled = false;
        p.resources.max_memory_mib = 64;
        p.resources.max_task_memory_mib = 16;
        p.resources.max_threads = 4;
        p.optimization.analysis_depth = 1;
        p.optimization.max_candidates = 4;
        p.format_rules.clear();
        p.codecs.clear();
        p.transforms.clear();
        p.codecs["kanzi"].enabled = true;
        p.codecs["kanzi"].params["level"] = 1;
        p.codecs["kanzi"].params["block_mib"] = 1;
        p.codecs["zpaq"].enabled = true;
        p.codecs["zpaq"].params["level"] = 1;

        const std::uint64_t cap = packer::engine::effective_memory_budget(p);
        const std::uint64_t open_b = std::max<std::uint64_t>(kBlock, cap / 4);
        const std::uint64_t inflight_b = cap > open_b ? cap - open_b : 0;
        auto cfg = packer::engine::make_optimizer_config(p, true, std::chrono::steady_clock::now());
        cfg.codec_memory_budget = std::min(inflight_b, cfg.max_task_memory);
        const std::uint64_t est = packer::engine::estimate_block_encode_memory(cfg, hint, kBlock);
        EXPECT_GT(est, inflight_b / 2) << "est=" << est << " inflight_b=" << inflight_b << " cap=" << cap;

        const stdfs::path arc = tmp / "fallback.pkra";
        packer::engine::CreateOptions co;
        co.inputs = {in_dir};
        co.output = arc;
        co.profile = p;
        co.threads = 4;
        packer::engine::Progress cpr;
        const auto cr = packer::engine::create_archive(co, cpr);
        ASSERT_TRUE(cr.has_value()) << cr.error().message;
        ASSERT_EQ(cr->decisions.size(), 4u);
        for (const auto& d : cr->decisions) {
            bool saw_fallback = false;
            for (const auto& c : d.candidates)
                if (c.note.find("lightest fallback candidate") != std::string::npos)
                    saw_fallback = true;
            EXPECT_TRUE(saw_fallback) << "block missing 'lightest fallback candidate'";
        }

        const stdfs::path ex_dir = tmp / "ex";
        packer::engine::ExtractOptions eo;
        eo.archive = arc;
        eo.destination = ex_dir;
        packer::engine::Progress epr;
        const auto er = packer::engine::extract_archive(eo, epr);
        ASSERT_TRUE(er.has_value()) << er.error().message;
        for (int i = 0; i < 4; ++i)
            EXPECT_EQ(read_all(ex_dir / "in" / ("f" + std::to_string(i) + ".txt")), originals[i]);
    }
}

TEST(MemoryFit, BrotliH10EstimateBoundsSmallAndLargeBlocks) {
    constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
    const auto* entry = Registry::instance().find("brotli");
    ASSERT_NE(entry, nullptr);
    ASSERT_NE(entry->block, nullptr);
    const packer::BlockMethod& brotli = *entry->block;

    // 1. Uncapped Maximum profile: 64 MiB + 32 MiB blocks must fit together in
    //    the default 1408 MiB inflight_budget so they run concurrently (enwik8).
    auto p = *packer::config::find_builtin("Maximum");
    p.resources.max_memory_mib = 0;
    p.resources.max_task_memory_mib = 0;
    auto cfg = packer::engine::make_optimizer_config(p, true, std::chrono::steady_clock::now());
    cfg.codec_memory_budget = 0;
    const packer::engine::BlockHint hint;
    EXPECT_LE(packer::engine::estimate_block_encode_memory(cfg, hint, 64u * kMiB) +
                  packer::engine::estimate_block_encode_memory(cfg, hint, 32u * kMiB),
              1408u * kMiB);

    // 2. Small-block guard for tight caps (memcap 200 Linux: 73.1 MiB budget).
    const ParamValues q11_w22{11, 22, 0};
    EXPECT_GE(brotli.encode_memory(q11_w22, 4u * kMiB), 80u * kMiB);
    const ParamValues q11_w26{11, 26, 0};
    const auto fitted = brotli.fit_memory(q11_w26, 4u * kMiB, 73u * kMiB);
    ASSERT_TRUE(fitted.has_value());
    EXPECT_LE((*fitted)[1], 21);
    EXPECT_LE(brotli.encode_memory(*fitted, 4u * kMiB), 73u * kMiB);

    // 3. Monotonic non-decreasing across block sizes and >= decode_memory.
    std::uint64_t prev = 0;
    for (const std::uint64_t mib : {1u, 4u, 8u, 16u, 32u, 64u}) {
        const std::uint64_t raw = mib * kMiB;
        const std::uint64_t enc = brotli.encode_memory(q11_w26, raw);
        const std::uint64_t dec = brotli.decode_memory(q11_w26, raw);
        EXPECT_GE(enc, prev) << "non-monotonic at " << mib << " MiB";
        EXPECT_GE(enc, dec) << "encode_memory < decode_memory at " << mib << " MiB";
        prev = enc;
    }
}

TEST(MemoryFit, CappedLoneBlockDeterminismAcrossThreadCounts) {
    TempDir tmp("memfit-lone-block-det");
    const stdfs::path in_dir = tmp / "in";
    const stdfs::path cfg_dir = tmp / "cfg";
    write_all(in_dir / "prose.txt", make_compressible(1u << 20));
    Bytes bin_data(512u << 10);
    std::uint32_t rng = 0xBEEFu;
    for (auto& b : bin_data) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        b = static_cast<std::uint8_t>(rng & 0xFFu);
    }
    write_all(in_dir / "data.bin", bin_data);
    const auto alone_before = packer::engine::testing::blocks_run_alone();
    for (const std::string_view profile : {"Balanced", "Maximum"}) {
        const stdfs::path arc1 = tmp.path() / std::format("{}-1t.pkra", profile);
        const stdfs::path arc4 = tmp.path() / std::format("{}-4t.pkra", profile);
        const CliResult c1 =
            run_cli({"create", arc1.string(), in_dir.string(), "--profile", std::string(profile),
                     "--config-dir", cfg_dir.string(), "--set", "resources.max_memory_mib=200",
                     "--deterministic", "--threads", "1", "--quiet"});
        ASSERT_EQ(c1.code, 0) << profile << " 1t: " << c1.out << c1.err;
        const CliResult c4 =
            run_cli({"create", arc4.string(), in_dir.string(), "--profile", std::string(profile),
                     "--config-dir", cfg_dir.string(), "--set", "resources.max_memory_mib=200",
                     "--deterministic", "--threads", "4", "--quiet"});
        ASSERT_EQ(c4.code, 0) << profile << " 4t: " << c4.out << c4.err;
        EXPECT_EQ(read_all(arc1), read_all(arc4)) << profile << " differed between 1t and 4t";
        const CliResult v4 = run_cli({"verify", arc4.string(), "--quiet"});
        EXPECT_EQ(v4.code, 0) << profile << " verify: " << v4.out << v4.err;
    }
    const auto alone_capped = packer::engine::testing::blocks_run_alone();
    EXPECT_GE(alone_capped - alone_before, 4u); // At least one in each of the four runs

    const CliResult uncapped =
        run_cli({"create", (tmp / "uncapped.pkra").string(), in_dir.string(), "--profile", "Maximum",
                 "--config-dir", cfg_dir.string(), "--threads", "4", "--quiet"});
    ASSERT_EQ(uncapped.code, 0) << uncapped.out << uncapped.err;
    EXPECT_EQ(packer::engine::testing::blocks_run_alone(), alone_capped);
}

} // namespace
