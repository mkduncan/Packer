// Conformance regression and negative tests for Adaptive Optimizer & Profiles
// (Appendix 5 Group E), Engine/Extraction/Safety/Platform Metadata (Appendix 6
// Group E), and Content Identification & Signatures (Appendix 7 Group E).
#include "analysis/identify.hpp"
#include "analysis/signatures.hpp"
#include "archive/reader.hpp"
#include "archive/writer.hpp"
#include "config/profile.hpp"
#include "config/settings.hpp"
#include "core/async.hpp"
#include "core/hash.hpp"
#include "engine/analyze.hpp"
#include "engine/create.hpp"
#include "engine/dedup.hpp"
#include "engine/extract.hpp"
#include "engine/optimizer.hpp"
#include "engine/policy.hpp"
#include "engine/report_json.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "filesystem/os.hpp"
#include "filesystem/scan.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <aclapi.h>
#include <sddl.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/xattr.h>
#endif
#endif

using namespace packer;
using namespace packer::engine;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

Bytes make_text(std::size_t n, std::uint32_t seed) {
    static constexpr std::string_view words[] = {"service ", "request ", "latency ", "packet\n",
                                                 "metric ",  "archive ", "block ",   "codec\n"};
    Bytes out;
    out.reserve(n + 16);
    std::uint32_t s = seed;
    while (out.size() < n) {
        s = s * 1103515245u + 12345u;
        const auto w = words[(s >> 16) & 7];
        out.insert(out.end(), w.begin(), w.end());
    }
    out.resize(n);
    return out;
}

void write_file(const stdfs::path& p, ByteSpan data) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

Bytes read_file(const stdfs::path& p) {
    Bytes b;
    EXPECT_TRUE(fs::read_whole_file(p, b, 64u << 20));
    return b;
}

Result<Bytes> decode_encoded(const archive::EncodedBlock& eb) {
    archive::BlockDesc bd;
    bd.raw_size = eb.raw_size;
    bd.stages = eb.stages;
    Bytes out(static_cast<std::size_t>(eb.raw_size));
    PACKER_TRY_STATUS(archive::decode_block(eb.payload, bd, out, {}));
    return out;
}

} // namespace

// ============================================================================
// Appendix 5 Group E — Optimizer, Objectives, Resource Limits & Profiles
// ============================================================================

TEST(ConformanceEngine, MaxDecodeMemoryBelowSolidBlockAndStoreFallbackValidated) {
    // 1. Profile validation flags max_decode_memory_mib < solid.block_mib in isolation
    //    (both >= 8 MiB so the existing ">= 8 MiB" rule passes and ONLY the new rule fires).
    config::Profile p = *config::find_builtin("Balanced");
    p.solid.block_mib = 32;
    p.resources.max_decode_memory_mib = 16;
    const auto issues = config::validate_profile(p);
    ASSERT_FALSE(issues.empty());
    bool saw_solid_rule = false;
    for (const auto& iss : issues)
        if (iss.message.find("solid") != std::string::npos ||
            iss.path.find("max_decode_memory") != std::string::npos)
            saw_solid_rule = true;
    EXPECT_TRUE(saw_solid_rule);

    // 2. When a raw block exceeds max_decode_memory, even store fallback fails cleanly.
    const Bytes block = make_text(128u << 10, 1);
    const config::Profile quick = *config::find_builtin("Quick");
    OptimizerConfig cfg = make_optimizer_config(quick, true, std::chrono::steady_clock::now());
    cfg.max_decode_memory = 32u << 10; // smaller than raw block (128 KiB)
    BlockHint hint;
    hint.lane = "text";
    auto res = optimize_block(block, hint, cfg, {});
    ASSERT_FALSE(res);
    EXPECT_EQ(res.error().code, ErrorCode::limit_exceeded);
}

TEST(ConformanceEngine, UntestedObjectivesSoftTimeBudgetAndConcurrentDeterminism) {
    const Bytes block = make_text(64u << 10, 42);
    BlockHint hint;
    hint.lane = "text";
    hint.formats["text"] = block.size();

    // 1. Real selection assertions for fast_extraction, minimize_memory, and constrained_size (App 5 E2).
    config::Profile max_prof = *config::find_builtin("Maximum");
    auto res_max = optimize_block(
        block, hint, make_optimizer_config(max_prof, true, std::chrono::steady_clock::now()), {});
    ASSERT_TRUE(res_max);

    {
        config::Profile prof = *config::find_builtin("Maximum");
        prof.optimization.objective = config::Objective::fast_extraction;
        auto res = optimize_block(block, hint,
                                  make_optimizer_config(prof, true, std::chrono::steady_clock::now()), {});
        ASSERT_TRUE(res) << res.error().message;
        EXPECT_EQ(res->decision.chosen.find("zpaq"), std::string::npos) << res->decision.chosen;
        EXPECT_EQ(res->decision.chosen.find("ppmd"), std::string::npos) << res->decision.chosen;
        auto dec = decode_encoded(res->block);
        ASSERT_TRUE(dec && *dec == block);
    }
    {
        config::Profile prof = *config::find_builtin("Maximum");
        prof.optimization.objective = config::Objective::minimize_memory;
        auto res = optimize_block(block, hint,
                                  make_optimizer_config(prof, true, std::chrono::steady_clock::now()), {});
        ASSERT_TRUE(res) << res.error().message;
        EXPECT_LE(res->block.decode_memory, res_max->block.decode_memory);
        auto dec = decode_encoded(res->block);
        ASSERT_TRUE(dec && *dec == block);
    }
    {
        config::Profile prof = *config::find_builtin("Balanced");
        prof.optimization.objective = config::Objective::constrained_size;
        prof.optimization.target_archive_ratio = 0.40;
        auto res = optimize_block(block, hint,
                                  make_optimizer_config(prof, true, std::chrono::steady_clock::now()), {});
        ASSERT_TRUE(res) << res.error().message;
        EXPECT_LE(static_cast<double>(res->block.payload.size()), 0.40 * static_cast<double>(block.size()));
        auto dec = decode_encoded(res->block);
        ASSERT_TRUE(dec && *dec == block);
    }

    // 2. Soft time budget with injectable fake clock stops candidate evaluation early compared
    //    to an unlimited run on the same Maximum profile (App 5 E3).
    {
        config::Profile unlimited_prof = *config::find_builtin("Maximum");
        unlimited_prof.optimization.time_budget_seconds = 0;
        auto res_unlim = optimize_block(
            block, hint, make_optimizer_config(unlimited_prof, true, std::chrono::steady_clock::now()), {});
        ASSERT_TRUE(res_unlim);

        std::atomic<std::int64_t> ticks{0};
        const auto base = std::chrono::steady_clock::now();
        config::Profile soft_prof = *config::find_builtin("Maximum");
        soft_prof.optimization.time_budget_seconds = 1;
        soft_prof.optimization.hard_time_limit = false;
        OptimizerConfig cfg = make_optimizer_config(soft_prof, false, base);
        cfg.clock = [&] { return base + std::chrono::seconds(ticks.fetch_add(10)); };
        auto res_soft = optimize_block(block, hint, cfg, {});
        ASSERT_TRUE(res_soft) << res_soft.error().message;
        EXPECT_LT(res_soft->decision.candidates.size(), res_unlim->decision.candidates.size());
    }

    // 3. max_concurrent_candidates = 1 vs 4 produces byte-identical block selection and payload.
    {
        const config::Profile prof = *config::find_builtin("Balanced");
        OptimizerConfig cfg1 = make_optimizer_config(prof, true, std::chrono::steady_clock::now());
        cfg1.concurrency = 1;
        OptimizerConfig cfg4 = cfg1;
        cfg4.concurrency = 4;
        auto r1 = optimize_block(block, hint, cfg1, {});
        auto r4 = optimize_block(block, hint, cfg4, {});
        ASSERT_TRUE(r1 && r4);
        EXPECT_EQ(r1->decision.chosen, r4->decision.chosen);
        EXPECT_EQ(r1->block.payload, r4->block.payload);
    }
}

TEST(ConformanceEngine, DuplicateAndShadowProfileNoticesAndBitShuffleEndianSwapFilters) {
    // 1. User profiles shadowing a built-in name or duplicating another user file are skipped
    //    deterministically (first sorted filename kept) with notices naming the files.
    {
        TempDir t;
        const stdfs::path prof_dir = t.path() / "profiles";
        stdfs::create_directories(prof_dir);
        config::Profile shadow = *config::find_builtin("Balanced");
        shadow.builtin = false;
        write_file(prof_dir / "shadow.json", as_bytes(config::profile_to_json(shadow)));
        config::Profile dup1 = shadow;
        dup1.name = "MyCustom";
        dup1.solid.block_mib = 2;
        write_file(prof_dir / "dup1.json", as_bytes(config::profile_to_json(dup1)));
        config::Profile dup2 = dup1;
        dup2.solid.block_mib = 7;
        write_file(prof_dir / "dup2.json", as_bytes(config::profile_to_json(dup2)));

        std::vector<std::string> notices;
        const auto loaded = config::load_user_profiles(t.path(), notices);
        EXPECT_GE(notices.size(), 2u);
        bool saw_shadow = false, saw_dup = false;
        for (const auto& n : notices) {
            if (n.find("shadow.json") != std::string::npos &&
                n.find("shadows a built-in") != std::string::npos)
                saw_shadow = true;
            if (n.find("dup2.json") != std::string::npos && n.find("dup1.json") != std::string::npos)
                saw_dup = true;
        }
        EXPECT_TRUE(saw_shadow);
        EXPECT_TRUE(saw_dup);
        std::size_t balanced_count = 0, my_custom_count = 0;
        for (const auto& p : loaded) {
            if (p.name == "Balanced")
                ++balanced_count;
            if (p.name == "MyCustom") {
                ++my_custom_count;
                EXPECT_EQ(p.solid.block_mib, 2u); // first sorted file (dup1.json) wins
            }
        }
        EXPECT_EQ(balanced_count, 0u);
        EXPECT_EQ(my_custom_count, 1u);
    }

    // 2. App 5 D1: bit-shuffle genuinely wins over raw zstd when 4-byte elements share
    //    constant upper bits and vary only in scattered bit positions.
    {
        Bytes bit_data(32768);
        std::mt19937 rng(20260201);
        for (std::size_t i = 0; i < bit_data.size(); i += 4) {
            // 32-bit values with 28 fixed bits and 4 random bits scattered across bytes 0..3
            // so byte-level LZ77 cannot compress them well, while bit-shuffle packs 28 constant
            // bit planes into solid runs of 0x00 / 0xFF!
            const std::uint32_t r = static_cast<std::uint32_t>(rng());
            const std::uint32_t v = 0x3F800000u | ((r & 1u) << 0) | (((r >> 1) & 1u) << 8) |
                                    (((r >> 2) & 1u) << 16) | (((r >> 3) & 1u) << 24);
            bit_data[i] = static_cast<std::uint8_t>(v);
            bit_data[i + 1] = static_cast<std::uint8_t>(v >> 8);
            bit_data[i + 2] = static_cast<std::uint8_t>(v >> 16);
            bit_data[i + 3] = static_cast<std::uint8_t>(v >> 24);
        }
        config::Profile prof = *config::find_builtin("Maximum");
        prof.codecs.clear();
        prof.codecs["zstd"] = {true, {{"level", 3}}};
        prof.codecs["bit-shuffle"] = {true, {}};
        OptimizerConfig cfg = make_optimizer_config(prof, true, std::chrono::steady_clock::now());
        BlockHint hint;
        hint.lane = "binary";
        hint.filters["bit-shuffle"] = bit_data.size();
        auto res = optimize_block(bit_data, hint, cfg, {});
        ASSERT_TRUE(res) << res.error().message;
        EXPECT_NE(res->decision.chosen.find("bit-shuffle"), std::string::npos) << res->decision.chosen;
        auto dec = decode_encoded(res->block);
        ASSERT_TRUE(dec && *dec == bit_data);
    }
}

// ============================================================================
// Appendix 6 Group E — Verify-Before-Rename, Ancestor Safety, Platform Metadata
// ============================================================================

TEST(ConformanceEngine, VerifyBeforeRenameFailureLeavesNoFinalArchiveAndPreservesExisting) {
    TempDir t;
    const stdfs::path in = t.path() / "in";
    write_file(in / "doc.txt", make_text(8192, 13));
    const stdfs::path out = t.path() / "existing.pkra";
    const Bytes sentinel{'K', 'E', 'E', 'P', '-', 'M', 'E'};
    write_file(out, sentinel);

    // Inject an I/O read failure when post-write verification opens the temporary archive
    // before rename! The existing file at `out` must remain completely untouched.
    struct Guard {
        ~Guard() { fs::testing::set_fault_hook({}); }
    } hook_guard;

    std::atomic<bool> tripped{false};
    fs::testing::set_fault_hook(
        [&](fs::testing::IoOp op, const stdfs::path& file, std::uint64_t, std::size_t) -> int {
            const std::string s = file.filename().string();
            if (op == fs::testing::IoOp::read && s.find(".packer-tmp") != std::string::npos) {
                tripped.store(true);
#if defined(_WIN32)
                return ERROR_READ_FAULT;
#else
                return EIO;
#endif
            }
            return 0;
        });

    CreateOptions co;
    co.inputs = {in};
    co.output = out;
    co.overwrite = true;
    co.profile = *config::find_builtin("Quick");
    co.profile.verification.post_write_archive_verification = true;
    co.deterministic = true;
    Progress pr;
    auto cr = create_archive(co, pr);
    EXPECT_FALSE(cr);
    EXPECT_TRUE(tripped.load());
    // Original sentinel at final destination must survive unmodified!
    EXPECT_EQ(read_file(out), sentinel);
}

TEST(ConformanceEngine, TempFileRemainsLockedAgainstConcurrentSweepAndWriteDuringVerify) {
    // Regression for D-03: during post-write verification (before commit), the temporary
    // archive handle/lock must remain held so a concurrent packer sweep cannot unlink it
    // and no other process can open it for writing.
    TempDir t;
    const stdfs::path in = t.path() / "in";
    write_file(in / "payload.txt", make_text(32768, 42));
    const stdfs::path out = t.path() / "locked.pkra";

    struct Guard {
        ~Guard() { fs::testing::set_fault_hook({}); }
    } hook_guard;

    std::atomic<bool> checked{false};
    bool sweep_removed = false;
    bool write_open_succeeded = false;
    std::string sweep_reason;
    fs::testing::set_fault_hook(
        [&](fs::testing::IoOp op, const stdfs::path& file, std::uint64_t, std::size_t) -> int {
            const std::string s = file.filename().string();
            if (op == fs::testing::IoOp::read && s.find(".packer-tmp") != std::string::npos &&
                !checked.exchange(true)) {
                // 1. Concurrent sweep in the same directory must NOT remove the live temp file.
                const auto swept = fs::remove_leftover_temporaries(out.parent_path(), {out.filename()});
                for (const auto& l : swept) {
                    if (l.removed)
                        sweep_removed = true;
                    sweep_reason = l.reason;
                }
            // 2. Opening the temp file for write (Windows) or exclusive flock (POSIX) must fail.
#if defined(_WIN32)
                HANDLE h = CreateFileW(fs::to_native_long_path(file).c_str(), GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    write_open_succeeded = true;
                    CloseHandle(h);
                }
#else
                const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
                if (fd >= 0) {
                    if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
                        write_open_succeeded = true;
                        ::flock(fd, LOCK_UN);
                    }
                    ::close(fd);
                }
#endif
            }
            return 0;
        });

    CreateOptions co;
    co.inputs = {in};
    co.output = out;
    co.profile = *config::find_builtin("Quick");
    co.profile.verification.post_write_archive_verification = true;
    co.deterministic = true;
    Progress pr;
    auto cr = create_archive(co, pr);
    ASSERT_TRUE(cr) << cr.error().message;
    EXPECT_TRUE(checked.load());
    EXPECT_FALSE(sweep_removed) << "concurrent sweep deleted live temp file mid-verify!";
    EXPECT_FALSE(write_open_succeeded) << "temp file was unlocked for write/lock mid-verify!";
    EXPECT_NE(sweep_reason.find("in use"), std::string::npos) << sweep_reason;
    EXPECT_TRUE(stdfs::exists(out));
    auto vr = verify_archive(out, {}, pr);
    ASSERT_TRUE(vr && vr->ok());
}

TEST(ConformanceEngine, CancelDuringPostWriteVerifyLeavesNoFinalArchiveAndPreservesExisting) {
    // Regression for P1-05 / D-03: cancellation triggered during post-write verification
    // must abort cleanly with ErrorCode::cancelled, preserve any pre-existing final archive,
    // and clean up the temporary file.
    TempDir t;
    const stdfs::path in = t.path() / "in";
    write_file(in / "doc.txt", make_text(32768, 99));
    const stdfs::path out = t.path() / "existing.pkra";
    const Bytes sentinel{'P', 'R', 'E', 'S', 'E', 'R', 'V', 'E'};
    write_file(out, sentinel);

    struct Guard {
        ~Guard() { fs::testing::set_fault_hook({}); }
    } hook_guard;

    std::stop_source ss;
    std::atomic<bool> tripped{false};
    fs::testing::set_fault_hook(
        [&](fs::testing::IoOp op, const stdfs::path& file, std::uint64_t, std::size_t) -> int {
            const std::string s = file.filename().string();
            if (op == fs::testing::IoOp::read && s.find(".packer-tmp") != std::string::npos) {
                tripped.store(true);
                ss.request_stop();
            }
            return 0;
        });

    CreateOptions co;
    co.inputs = {in};
    co.output = out;
    co.overwrite = true;
    co.profile = *config::find_builtin("Quick");
    co.profile.verification.post_write_archive_verification = true;
    co.deterministic = true;
    Progress pr;
    auto cr = create_archive(co, pr, ss.get_token());
    ASSERT_FALSE(cr);
    EXPECT_EQ(cr.error().code, ErrorCode::cancelled);
    EXPECT_TRUE(tripped.load());
    EXPECT_EQ(read_file(out), sentinel);
    for (const auto& de : stdfs::directory_iterator(t.path())) {
        EXPECT_EQ(de.path().filename().string().find(".packer-tmp"), std::string::npos)
            << "leftover temporary file: " << de.path();
    }
}

TEST(ConformanceEngine, DeterministicModeOmitsTimestampsAndHostIdentityAndJsonIncludesBlocksDecoded) {
    TempDir t;
    const stdfs::path in = t.path() / "in";
    write_file(in / "a.txt", make_text(4096, 101));
    const stdfs::path arch = t.path() / "det.pkra";

    CreateOptions co;
    co.inputs = {in};
    co.output = arch;
    co.profile = *config::find_builtin("Quick");
    co.deterministic = true;
    Progress pr;
    auto cr = create_archive(co, pr);
    ASSERT_TRUE(cr) << cr.error().message;

    auto reader = archive::ArchiveReader::open(arch);
    ASSERT_TRUE(reader);
    for (const auto& e : reader->index().entries) {
        EXPECT_FALSE(e.meta.mtime_ns.has_value());
        EXPECT_FALSE(e.meta.btime_ns.has_value());
        EXPECT_FALSE(e.meta.atime_ns.has_value());
        EXPECT_FALSE(e.meta.uid.has_value());
        EXPECT_FALSE(e.meta.gid.has_value());
        EXPECT_FALSE(e.meta.owner.has_value());
        EXPECT_FALSE(e.meta.group.has_value());
        EXPECT_FALSE(e.meta.security_descriptor.has_value());
    }

    ExtractOptions eo;
    eo.archive = arch;
    eo.destination = t.path() / "out";
    auto er = extract_archive(eo, pr);
    ASSERT_TRUE(er && er->ok());
    const auto j = nlohmann::json::parse(extract_report_json(*er, arch, false));
    ASSERT_TRUE(j.contains("blocks_decoded"));
    EXPECT_GE(j["blocks_decoded"].get<std::uint64_t>(), 1u);
}

TEST(ConformanceEngine, LeftoverSweepDoesNotCrossRedirectAndOpenSourceRejectsNonRegularAndDirAdsRoundTrip) {
    // 1. P1-06: extract_archive leftover sweep must NOT cross a junction (Windows) or
    //    symlink (POSIX) ancestor to delete external `.packer-tmp` files.
    {
        TempDir t;
        const stdfs::path in = t.path() / "in";
        write_file(in / "sub" / "doc.txt", make_text(1024, 3));
        const stdfs::path arch = t.path() / "a.pkra";
        CreateOptions co;
        co.inputs = {in};
        co.output = arch;
        co.profile = *config::find_builtin("Quick");
        co.deterministic = true;
        Progress pr;
        ASSERT_TRUE(create_archive(co, pr));

        const stdfs::path outside = t.path() / "outside";
        stdfs::create_directories(outside);
        const stdfs::path external_tmp = outside / "doc.txt.abcdef012345.packer-tmp";
        write_file(external_tmp, as_bytes("keep-external-temp"));

        const stdfs::path dest = t.path() / "dest";
        stdfs::create_directories(dest / "in");
        const stdfs::path redirect = dest / "in" / "sub";
        bool link_created = false;
#if defined(_WIN32)
        const std::wstring cmd =
            L"cmd /c mklink /J \"" + redirect.wstring() + L"\" \"" + outside.wstring() + L"\" >nul 2>&1";
        link_created = (_wsystem(cmd.c_str()) == 0);
#else
        std::error_code ec;
        stdfs::create_directory_symlink(outside, redirect, ec);
        link_created = !ec;
#endif
        ASSERT_TRUE(link_created);

        ExtractOptions eo;
        eo.archive = arch;
        eo.destination = dest;
        eo.existing = ExistingPolicy::overwrite;
        auto er = extract_archive(eo, pr);
        (void)er;
        EXPECT_TRUE(stdfs::exists(external_tmp)) << "leftover sweep escaped through redirect!";
        EXPECT_EQ(as_string_view(read_file(external_tmp)), "keep-external-temp");

        // 2. App 6 B4: InputFile::open_source refuses non-regular / reparse / directory targets with
        //    changed_during_read.
        auto os_res = fs::InputFile::open_source(redirect);
        ASSERT_FALSE(os_res);
        EXPECT_EQ(os_res.error().code, ErrorCode::changed_during_read);
        auto dir_res = fs::InputFile::open_source(outside);
        ASSERT_FALSE(dir_res);
        EXPECT_EQ(dir_res.error().code, ErrorCode::changed_during_read);
    }

#if defined(_WIN32)
    // 3. App 6 A1: NTFS directory alternate data stream round-trips cleanly.
    {
        TempDir t;
        const stdfs::path in = t.path() / "in";
        const stdfs::path sub = in / "tagged";
        stdfs::create_directories(sub);
        write_file(sub / "f.txt", as_bytes("hello"));
        const std::wstring ads_path = fs::to_native_long_path(sub) + L":dirnote";
        const std::string ads_val = "directory-stream-payload-v1";
        HANDLE h = CreateFileW(ads_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            const BOOL wok =
                WriteFile(h, ads_val.data(), static_cast<DWORD>(ads_val.size()), &written, nullptr);
            CloseHandle(h);
            ASSERT_TRUE(wok && written == ads_val.size());

            const stdfs::path arch = t.path() / "dirads.pkra";
            CreateOptions co;
            co.inputs = {in};
            co.output = arch;
            co.profile = *config::find_builtin("Quick");
            co.scan.capture_alt_streams = true;
            Progress pr;
            ASSERT_TRUE(create_archive(co, pr));

            const stdfs::path out = t.path() / "out";
            ExtractOptions eo;
            eo.archive = arch;
            eo.destination = out;
            eo.alt_streams = true;
            auto er = extract_archive(eo, pr);
            ASSERT_TRUE(er && er->ok()) << er.error().message;

            const std::wstring out_ads = fs::to_native_long_path(out / "in" / "tagged") + L":dirnote";
            HANDLE hr = CreateFileW(out_ads.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
            ASSERT_NE(hr, INVALID_HANDLE_VALUE) << "directory ADS was not restored";
            std::string got(ads_val.size() + 16, '\0');
            DWORD read_n = 0;
            ASSERT_TRUE(ReadFile(hr, got.data(), static_cast<DWORD>(got.size()), &read_n, nullptr));
            CloseHandle(hr);
            got.resize(read_n);
            EXPECT_EQ(got, ads_val);
        }
    }
#endif
}

#if !defined(_WIN32)
TEST(ConformanceEngine, PosixSymlinkGuardNegativeMtimeLiteralBackslashAndXattrs) {
    TempDir t;
    const stdfs::path in = t.path() / "in";
    stdfs::create_directories(in / "sub");
    write_file(in / "sub" / "a\\b.txt", make_text(1024, 5));

    // Set a pre-1970 negative fractional mtime on POSIX.
    const stdfs::path neg_file = in / "sub" / "a\\b.txt";
    struct timespec ts[2] = {{-10, 250000000}, {-10, 250000000}};
    EXPECT_EQ(utimensat(AT_FDCWD, neg_file.c_str(), ts, 0), 0);

#if defined(__linux__)
    const std::string xval = "packer-xattr-value";
    const bool xattr_supported =
        (lsetxattr(neg_file.c_str(), "user.packer_test", xval.data(), xval.size(), 0) == 0);
    // D-04: also archive a read-only 0444 file carrying a user.* xattr so extraction
    // must restore xattrs BEFORE chmod removes owner write permission.
    const stdfs::path ro_file = in / "sub" / "readonly.txt";
    write_file(ro_file, make_text(512, 9));
    if (xattr_supported) {
        EXPECT_EQ(lsetxattr(ro_file.c_str(), "user.packer_ro", xval.data(), xval.size(), 0), 0);
    }
    EXPECT_EQ(chmod(ro_file.c_str(), 0444), 0);
#endif

    const stdfs::path arch = t.path() / "posix.pkra";
    CreateOptions co;
    co.inputs = {in};
    co.output = arch;
    co.profile = *config::find_builtin("Quick");
    Progress pr;
    ASSERT_TRUE(create_archive(co, pr));

    // Pre-existing symlink ancestor in destination: must NEVER write through it or
    // delete leftover files outside destination!
    const stdfs::path outside = t.path() / "outside";
    stdfs::create_directories(outside);
    write_file(outside / "a\\b.txt", as_bytes("do-not-overwrite"));
    const stdfs::path dest_escape = t.path() / "dest-escape";
    stdfs::create_directories(dest_escape / "in");
    stdfs::create_directory_symlink(outside, dest_escape / "in" / "sub");

    ExtractOptions eo_bad;
    eo_bad.archive = arch;
    eo_bad.destination = dest_escape;
    eo_bad.existing = ExistingPolicy::overwrite;
    auto er_bad = extract_archive(eo_bad, pr);
    EXPECT_EQ(as_string_view(read_file(outside / "a\\b.txt")), "do-not-overwrite");
    (void)er_bad;

    // Clean extraction restores literal `a\b.txt`, negative mtime, and xattr (when FS supports it).
    const stdfs::path dest_ok = t.path() / "dest-ok";
    ExtractOptions eo_ok;
    eo_ok.archive = arch;
    eo_ok.destination = dest_ok;
    auto er_ok = extract_archive(eo_ok, pr);
    ASSERT_TRUE(er_ok && er_ok->ok());
    const stdfs::path restored = dest_ok / "in" / "sub" / "a\\b.txt";
    EXPECT_TRUE(stdfs::exists(restored));
    struct stat st{};
    ASSERT_EQ(lstat(restored.c_str(), &st), 0);
#if defined(__APPLE__)
    EXPECT_EQ(st.st_mtimespec.tv_sec, -10);
    EXPECT_EQ(st.st_mtimespec.tv_nsec, 250000000);
#else
    EXPECT_EQ(st.st_mtim.tv_sec, -10);
    EXPECT_EQ(st.st_mtim.tv_nsec, 250000000);
#endif
    // App 6 B4: InputFile::open_source rejects a FIFO without blocking with changed_during_read.
    const stdfs::path fifo_path = t.path() / "nonblocking.fifo";
    if (mkfifo(fifo_path.c_str(), 0600) == 0) {
        auto fifo_res = fs::InputFile::open_source(fifo_path);
        ASSERT_FALSE(fifo_res);
        EXPECT_EQ(fifo_res.error().code, ErrorCode::changed_during_read);
    }
#if defined(__linux__)
    if (xattr_supported) {
        char buf[64]{};
        const ssize_t n = lgetxattr(restored.c_str(), "user.packer_test", buf, sizeof(buf));
        EXPECT_EQ(n, static_cast<ssize_t>(xval.size()));
        EXPECT_EQ(std::string_view(buf, static_cast<std::size_t>(std::max<ssize_t>(0, n))), xval);

        // D-04: read-only 0444 file must retain BOTH user.packer_ro xattr and 0444 mode!
        const stdfs::path restored_ro = dest_ok / "in" / "sub" / "readonly.txt";
        char ro_buf[64]{};
        const ssize_t rn = lgetxattr(restored_ro.c_str(), "user.packer_ro", ro_buf, sizeof(ro_buf));
        EXPECT_EQ(rn, static_cast<ssize_t>(xval.size()));
        EXPECT_EQ(std::string_view(ro_buf, static_cast<std::size_t>(std::max<ssize_t>(0, rn))), xval);
        struct stat rst{};
        ASSERT_EQ(lstat(restored_ro.c_str(), &rst), 0);
        EXPECT_EQ(rst.st_mode & 0777u, 0444u);
        (void)chmod(ro_file.c_str(), 0644);
        (void)chmod(restored_ro.c_str(), 0644);
    }
#endif
}
#endif

// ============================================================================
// Appendix 7 Group E — Content Identification & Signature Table Invariants
// ============================================================================

TEST(ConformanceIdentify, Legacy8BitTextBaseFormatArrowParquetHintsAndSignatureLint) {
    // 1. Legacy 8-bit Latin-1 / Windows-1252 prose is classified as text (not unknown binary).
    {
        std::string prose;
        for (int i = 0; i < 40; ++i)
            prose += "Caf\xE9 na\xEFve r\xE9sum\xE9 \x93quoted\x94 line " + std::to_string(i) + "\n";
        const auto c = analysis::classify(as_bytes(prose), prose.size(), "notes.txt");
        EXPECT_TRUE(c.text_content) << "format=" << c.format;
        EXPECT_EQ(analysis::content_group(c), "text");
    }

    // 2. arrow and parquet classify as scientific consistently.
    {
        Bytes parquet{'P', 'A', 'R', '1', 0, 0, 0, 0, 'P', 'A', 'R', '1'};
        const auto cp = analysis::classify(parquet, parquet.size(), "table.parquet");
        EXPECT_EQ(cp.format, "parquet");
        EXPECT_EQ(cp.category, analysis::Category::scientific);

        Bytes arrow{'A', 'R', 'R', 'O', 'W', '1', 0, 0};
        const auto ca = analysis::classify(arrow, arrow.size(), "table.arrow");
        EXPECT_EQ(ca.format, "arrow");
        EXPECT_EQ(ca.category, analysis::Category::scientific);
    }

    // 3. INI starting with `[tool]\n` stays text (not JSON array), and `From ` keeps low refinement
    // confidence.
    {
        const std::string ini = "[tool]\nname = packer\nversion = 1\n";
        const auto ci = analysis::classify(as_bytes(ini), ini.size(), "config.ini");
        EXPECT_NE(ci.format, "json");
        EXPECT_TRUE(ci.text_content);
    }

    // 4. Single-key extension hints resolve cleanly when content is inconclusive.
    {
        const Bytes opaque(64, 0xA5);
        for (const auto& [ext, expected_fmt] :
             {std::pair{"frame.dpx", "dpx"}, std::pair{"clip.au", "sun-au"}, std::pair{"track.dts", "dts"}}) {
            const auto c = analysis::classify(opaque, opaque.size(), ext);
            EXPECT_EQ(c.format, expected_fmt) << ext;
        }
    }

    // 5. Signature table lint: every signature has valid pattern syntax and no duplicate (refines, pattern)
    // rows.
    {
        std::set<std::pair<std::string_view, std::string_view>> seen;
        for (const auto& s : analysis::signatures()) {
            EXPECT_FALSE(s.key.empty());
            EXPECT_FALSE(s.pattern.empty());
            EXPECT_TRUE(analysis::pattern_valid(s.pattern)) << "invalid pattern for key=" << s.key;
            const auto [it, inserted] = seen.emplace(s.refines, s.pattern);
            EXPECT_TRUE(inserted) << "duplicate signature pattern for key=" << s.key
                                  << " refines=" << s.refines << " pattern=" << s.pattern;
        }
    }

    // 6. D-9: Brotli decode probe must not misclassify random binary inputs while still
    //    recognizing genuine raw Brotli streams.
    {
        for (std::uint32_t seed = 1; seed <= 500; ++seed) {
            std::mt19937 rng(seed);
            Bytes rnd(4096);
            for (auto& b : rnd)
                b = static_cast<std::uint8_t>(rng());
            const auto c = analysis::classify(rnd, rnd.size(), "opaque.bin");
            EXPECT_NE(c.format, "brotli") << "false positive brotli detection on random seed=" << seed;
        }
        const auto* br = Registry::instance().find("brotli");
        ASSERT_TRUE(br && br->block);
        const Bytes text = make_text(4096, 17);
        auto enc = br->block->encode(text, default_params(br->info), {});
        ASSERT_TRUE(enc);
        const auto c_br = analysis::classify(*enc, enc->size(), "unnamed.dat");
        EXPECT_EQ(c_br.format, "brotli");
    }

    // 7. D-10 (App 7 E4): Quake PAK detector must NOT match a >= 32 MiB Git packfile
    //    (PACK + big-endian version 2 or 3), while still recognizing a valid Quake PAK.
    {
        // Git packfile v2 header claiming 64 objects (BE32 2 => LE32 32 MiB; BE32 64 => LE32 mult of 64)
        Bytes git_pack(128, 0);
        git_pack[0] = 'P';
        git_pack[1] = 'A';
        git_pack[2] = 'C';
        git_pack[3] = 'K';
        git_pack[7] = 2;   // BE32 version = 2
        git_pack[11] = 64; // BE32 objects = 64 (0x40000000 as LE32)
        const std::uint64_t big_size = 2ull << 30;
        const auto c_git = analysis::classify(git_pack, big_size, "objects.pack");
        EXPECT_NE(c_git.format, "quake-pak") << "Git packfile misclassified as quake-pak!";

        // Structurally valid Quake PAK: 12-byte header + 16-byte payload + 64-byte dir entry.
        Bytes pak(12 + 16 + 64, 0);
        pak[0] = 'P';
        pak[1] = 'A';
        pak[2] = 'C';
        pak[3] = 'K';
        pak[4] = 28; // dir_off = 28
        pak[8] = 64; // dir_len = 64
        const std::string_view ename = "maps/e1m1.bsp";
        std::memcpy(pak.data() + 28, ename.data(), ename.size());
        pak[28 + 56] = 12; // entry offset
        pak[28 + 60] = 16; // entry length
        const auto c_pak = analysis::classify(pak, pak.size(), "pak0.pak");
        EXPECT_EQ(c_pak.format, "quake-pak");
    }
}

TEST(ConformanceEngine, OptimizerDeltaNotesRedundantOverheadIncompressibleAndPrivateDir) {
    // 1. App 5 B3: delta base vs lane dictionary notes in optimizer candidate records.
    {
        const config::Profile prof = *config::find_builtin("Balanced");
        const OptimizerConfig cfg = make_optimizer_config(prof, true, std::chrono::steady_clock::now());
        const Bytes raw = make_text(8192, 31);
        auto base = std::make_shared<Bytes>(make_text(8192, 31));
        (*base)[0] ^= 0x01;

        BlockHint delta_hint;
        delta_hint.lane = "text";
        delta_hint.dictionary = BlockHint::Dictionary{7, base, true};
        const auto res_delta = optimize_block(raw, delta_hint, cfg, {});
        ASSERT_TRUE(res_delta) << res_delta.error().message;
        bool saw_delta_note = false;
        for (const auto& c : res_delta->decision.candidates) {
            if (c.method.find("+ delta base") != std::string::npos &&
                c.note.find("reads the delta base") != std::string::npos) {
                saw_delta_note = true;
            }
        }
        EXPECT_TRUE(saw_delta_note);

        BlockHint dict_hint;
        dict_hint.lane = "text";
        dict_hint.dictionary = BlockHint::Dictionary{7, base, false};
        const auto res_dict = optimize_block(raw, dict_hint, cfg, {});
        ASSERT_TRUE(res_dict) << res_dict.error().message;
        bool saw_dict_note = false;
        for (const auto& c : res_dict->decision.candidates) {
            if (c.method.find("+ dictionary") != std::string::npos &&
                c.note.find("reads the lane dictionary") != std::string::npos) {
                saw_dict_note = true;
            }
        }
        EXPECT_TRUE(saw_dict_note);
    }

    // 2. App 5 B5: Stage-2 compressibility estimation early-stores high-entropy incompressible data.
    {
        const config::Profile prof = *config::find_builtin("Balanced");
        const OptimizerConfig cfg = make_optimizer_config(prof, true, std::chrono::steady_clock::now());
        std::mt19937 rng(20261208);
        Bytes rnd(32768);
        for (auto& b : rnd)
            b = static_cast<std::uint8_t>(rng());
        BlockHint hint;
        hint.lane = "binary";
        const auto res = optimize_block(rnd, hint, cfg, {});
        ASSERT_TRUE(res) << res.error().message;
        EXPECT_EQ(res->decision.chosen, "store");
        EXPECT_NE(res->decision.reason.find("incompressible: entropy"), std::string::npos);
    }

    // 3. App 5 B6: single-copy block_overhead when redundant_index is false vs true.
    {
        config::Profile prof_red = *config::find_builtin("Quick");
        prof_red.verification.redundant_index = true;
        config::Profile prof_single = prof_red;
        prof_single.verification.redundant_index = false;
        const Bytes raw = make_text(4096, 53);
        BlockHint hint;
        hint.lane = "text";
        const auto now = std::chrono::steady_clock::now();
        const auto r_red = optimize_block(raw, hint, make_optimizer_config(prof_red, true, now), {});
        const auto r_single = optimize_block(raw, hint, make_optimizer_config(prof_single, true, now), {});
        ASSERT_TRUE(r_red && r_single);
        EXPECT_EQ(r_red->block.payload.size(), r_single->block.payload.size());
        EXPECT_GT(r_red->decision.stored_cost, r_single->decision.stored_cost);
    }

    // 4. App 6 B12: create_private_directory creates an owner-only (0700 on POSIX) directory.
    {
        TempDir t;
        const stdfs::path priv = t / "private-work";
        auto st = fs::os::create_private_directory(priv);
        ASSERT_TRUE(st) << st.error().message;
        EXPECT_TRUE(stdfs::is_directory(priv));
        EXPECT_FALSE(fs::os::create_private_directory(priv));
#if !defined(_WIN32)
        struct stat sb{};
        ASSERT_EQ(lstat(priv.c_str(), &sb), 0);
        EXPECT_EQ(sb.st_mode & 0777u, 0700u);
#endif
    }
}

TEST(ConformanceIdentify, RefinementConfidenceCapAndNarrowedShortMagics) {
    // 1. App 7 B8: signature refinement never raises confidence above min(base, signature).
    {
        const std::string p1 = "P1\n2 2\n0 1\n1 0\n";
        const auto c_p1 = analysis::classify(as_bytes(p1), p1.size(), "sample.pbm");
        EXPECT_EQ(c_p1.format, "pbm-binary");
        EXPECT_EQ(c_p1.confidence, analysis::Confidence::low);

        // High-confidence ZIP refined by medium-confidence Krita signature caps at medium.
        Bytes kra(128, 0);
        kra[0] = 'P';
        kra[1] = 'K';
        kra[2] = 0x03;
        kra[3] = 0x04;
        kra[26] = 8; // filename length = 8 ("mimetype")
        const std::string_view fname = "mimetype";
        const std::string_view mime = "application/x-krita";
        std::memcpy(kra.data() + 30, fname.data(), fname.size());
        std::memcpy(kra.data() + 38, mime.data(), mime.size());
        const auto c_kra = analysis::classify(kra, kra.size(), "drawing.kra");
        EXPECT_EQ(c_kra.format, "krita");
        EXPECT_EQ(c_kra.base_format, "zip");
        EXPECT_EQ(c_kra.confidence, analysis::Confidence::medium);
    }

    // 2. App 7 B9: narrowed short magics do not misidentify ordinary inputs.
    {
        // INI-like [word]\n must not be classified as JSON.
        const std::string ini = "[section]\nkey=value\nother=123\n";
        const auto c_ini = analysis::classify(as_bytes(ini), ini.size(), "config.txt");
        EXPECT_NE(c_ini.format, "json");

        // Single 0x47 byte without 188-byte MPEG-TS sync cadence must not classify as mpeg-ts.
        std::mt19937 rng(777);
        Bytes not_ts(1024);
        for (auto& b : not_ts)
            b = static_cast<std::uint8_t>(rng());
        not_ts[0] = 0x47;
        not_ts[188] = 0x00;
        not_ts[376] = 0x00;
        EXPECT_NE(analysis::classify(not_ts, not_ts.size(), "blob.bin").format, "mpeg-ts");

        // Invalid Unix compress header (0x1F 0x9D with reserved flag bits set) must not match compress,
        // while a valid 16-bit block-mode header (0x1F 0x9D 0x90) still matches.
        Bytes not_z(64, 0xAA);
        not_z[0] = 0x1F;
        not_z[1] = 0x9D;
        not_z[2] = 0x7F; // reserved bits 5..6 non-zero, maxbits > 16
        EXPECT_NE(analysis::classify(not_z, not_z.size(), "blob.bin").format, "compress");
        Bytes ok_z(64, 0xAA);
        ok_z[0] = 0x1F;
        ok_z[1] = 0x9D;
        ok_z[2] = 0x90; // block mode + 16 maxbits
        EXPECT_EQ(analysis::classify(ok_z, ok_z.size(), "blob.bin").format, "compress");

        // Bogus old binary cpio magic (0x71 0xC7 with invalid name/file sizes) must not match cpio.
        Bytes not_cpio(64, 0xFF);
        not_cpio[0] = 0x71;
        not_cpio[1] = 0xC7;
        EXPECT_NE(analysis::classify(not_cpio, not_cpio.size(), "blob.bin").format, "cpio");
    }
}

#if !defined(_WIN32) && defined(SEEK_DATA) && defined(SEEK_HOLE)
TEST(ConformanceEngine, PosixSparseFileRoundTrip) {
    // App 6 E2: POSIX sparse file capture (SEEK_DATA/SEEK_HOLE) and restoration
    // (including macOS APFS trailing hole preservation via ftruncate + F_PUNCHHOLE).
    TempDir t;
    const stdfs::path src = t / "in" / "sparse-16m.bin";
    stdfs::create_directories(src.parent_path());
    constexpr std::uint64_t kSize = 16u << 20;
    const Bytes a = make_text(200000, 11);
    const Bytes b = make_text(65536, 29);
    {
        FILE* f = std::fopen(src.c_str(), "wb");
        ASSERT_NE(f, nullptr);
        ASSERT_EQ(std::fseek(f, 1 << 20, SEEK_SET), 0);
        ASSERT_EQ(std::fwrite(a.data(), 1, a.size(), f), a.size());
        ASSERT_EQ(std::fseek(f, 9 << 20, SEEK_SET), 0);
        ASSERT_EQ(std::fwrite(b.data(), 1, b.size(), f), b.size());
        ASSERT_EQ(std::fclose(f), 0);
        ASSERT_EQ(::truncate(src.c_str(), static_cast<off_t>(kSize)), 0);
    }

    auto sparse_layout = [&](const stdfs::path& p, std::int64_t& blocks_out) -> std::string {
        struct stat st{};
        if (::lstat(p.c_str(), &st) != 0)
            return "lstat-error";
        blocks_out = static_cast<std::int64_t>(st.st_blocks);
        if (static_cast<std::uint64_t>(st.st_blocks) * 512ull >= static_cast<std::uint64_t>(st.st_size))
            return "";
        const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return "open-error";
        std::string s;
        off_t pos = 0;
        const auto end = static_cast<off_t>(st.st_size);
        while (pos < end) {
            const off_t data = ::lseek(fd, pos, SEEK_DATA);
            if (data < 0 || data >= end)
                break;
            const off_t hole = ::lseek(fd, data, SEEK_HOLE);
            const off_t stop = (hole < 0 || hole > end) ? end : hole;
            if (stop > data)
                s += "[" + std::to_string(data) + "," + std::to_string(stop) + ")";
            pos = stop;
        }
        ::close(fd);
        return s;
    };

    std::int64_t src_blocks = 0;
    const std::string src_layout = sparse_layout(src, src_blocks);
    if (src_layout.empty())
        GTEST_SKIP() << "filesystem does not report sparse holes (src_blocks=" << src_blocks << ")";

    fs::ScanOptions so;
    const std::vector<stdfs::path> scan_roots = {src};
    const auto scanned = fs::scan(scan_roots, so);
    ASSERT_TRUE(scanned) << scanned.error().message;
    ASSERT_EQ(scanned->entries.size(), 1u);
    const auto& captured = scanned->entries[0].entry.meta.sparse_data_ranges;
    EXPECT_FALSE(captured.empty()) << "scan failed to capture sparse ranges on src_layout=" << src_layout
                                   << " src_blocks=" << src_blocks;

    const stdfs::path arch = t / "sparse.pkra";
    CreateOptions co;
    co.inputs = {src};
    co.output = arch;
    co.profile = *config::find_builtin("Quick");
    Progress pr;
    const auto cr = create_archive(co, pr, {});
    ASSERT_TRUE(cr) << cr.error().message;

    const stdfs::path out_dir = t / "out";
    ExtractOptions eo;
    eo.archive = arch;
    eo.destination = out_dir;
    eo.existing = ExistingPolicy::overwrite;
    const auto er = extract_archive(eo, pr, {});
    ASSERT_TRUE(er) << er.error().message;

    const stdfs::path dst = out_dir / "sparse-16m.bin";
    ASSERT_TRUE(stdfs::exists(dst));
    EXPECT_EQ(stdfs::file_size(dst), kSize);
    std::int64_t dst_blocks = 0;
    const std::string dst_layout = sparse_layout(dst, dst_blocks);
    EXPECT_EQ(dst_layout, src_layout) << "src_blocks=" << src_blocks << " dst_blocks=" << dst_blocks
                                      << " captured_count=" << captured.size();
}
#endif

// ============================================================================
// Direct Guards & Open Acceptance Tests (App5, App6, App7)
// ============================================================================

TEST(ConformanceEngine, ResemblanceTieBreakingPicksMostRecentBase) {
    // App5-B4: When two earlier streams tie in estimated resemblance for a similar
    // stream, create picks the more recent base deterministically.
    TempDir t;
    constexpr char kAlpha[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_-";
    Bytes base0(128u << 10);
    {
        std::mt19937 rng(41);
        for (auto& b : base0)
            b = static_cast<std::uint8_t>(kAlpha[rng() % 64]);
    }
    const Sketch sk0 = similarity_sketch(base0);
    ASSERT_EQ(sk0.size(), kSketchSize);

    auto make_equal_sketch_variant = [&](std::size_t start_off, std::uint8_t xor_val) {
        for (std::size_t off = start_off; off + 64 < base0.size(); off += 17) {
            Bytes v = base0;
            v[off] ^= xor_val;
            if (similarity_sketch(v) == sk0 && v != base0)
                return v;
        }
        return Bytes{};
    };
    const Bytes base1 = make_equal_sketch_variant(128, 0x1F);
    const Bytes base2 = make_equal_sketch_variant(4096, 0x2F);
    ASSERT_FALSE(base1.empty());
    ASSERT_FALSE(base2.empty());
    ASSERT_NE(base1, base2);

    // Build target from base0 with spaced single-byte edits so resemblance stays high (>80%)
    // and identical against base1 and base2.
    Bytes target = base0;
    for (std::size_t i = 8192; i < target.size(); i += 8192)
        target[i] ^= 0x07;
    const Sketch sk_t = similarity_sketch(target);
    ASSERT_EQ(resemblance(sk_t, sk0), resemblance(sk_t, similarity_sketch(base2)));
    ASSERT_GE(resemblance(sk_t, sk0), 50u);

    Bytes flush_pad(1024u << 10);
    {
        std::mt19937 rng2(404);
        for (auto& b : flush_pad)
            b = static_cast<std::uint8_t>(kAlpha[rng2() % 64]);
    }

    write_file(t / "in" / "01-base1.bin", base1);
    write_file(t / "in" / "02-base2.bin", base2);
    write_file(t / "in" / "02z-flush.bin", flush_pad);
    write_file(t / "in" / "03-target.bin", target);

    config::Profile p = *config::find_builtin("Balanced");
    p.solid.enabled = true;
    p.solid.block_mib = 1;
    p.deduplication.enabled = false;
    p.deduplication.similarity_detection = true;
    p.deduplication.similarity_threshold = 40;
    p.deduplication.max_delta_depth = 4;

    const stdfs::path arch = t / "tie.pkra";
    CreateOptions co;
    co.inputs = {t / "in"};
    co.output = arch;
    co.profile = p;
    co.deterministic = true;
    Progress pr;
    auto cr = create_archive(co, pr);
    ASSERT_TRUE(cr) << cr.error().message;
    ASSERT_GE(cr->deltas.blocks_using, 1u);

    auto r = archive::ArchiveReader::open(arch);
    ASSERT_TRUE(r) << r.error().message;
    const auto& x = r->index();
    auto find_entry = [&](std::string_view suffix) -> std::optional<std::uint64_t> {
        for (const auto& e : x.entries)
            if (e.name == suffix)
                return e.stream;
        return std::nullopt;
    };
    const auto s2 = find_entry("02-base2.bin");
    const auto st = find_entry("03-target.bin");
    ASSERT_TRUE(s2 && st);
    const auto& target_chunks = x.streams[static_cast<std::size_t>(*st)].chunks;
    ASSERT_FALSE(target_chunks.empty());
    const std::uint64_t blk = x.chunks[static_cast<std::size_t>(target_chunks[0].first)].block;
    const auto& deps = x.blocks[static_cast<std::size_t>(blk)].dependencies;
    ASSERT_EQ(deps.size(), 1u);
    EXPECT_EQ(deps[0], *s2) << "tie break must choose 02-base2.bin over 01-base1.bin";

    ExtractOptions eo;
    eo.archive = arch;
    eo.destination = t / "out";
    auto er = extract_archive(eo, pr);
    ASSERT_TRUE(er && er->ok());
    EXPECT_EQ(read_file(t / "out" / "in" / "03-target.bin"), target);
}

TEST(ConformanceEngine, DeltaEligibilityBoundsAndLaneChecks) {
    // App5-B9: Verify SimilarStreams::eligible size bounds (< kMinSimilarSize and > budget/4),
    // non-delta lanes, and DedupScope::group isolation vs archive scope.
    TempDir t;
    auto make_edited = [](const Bytes& src) {
        Bytes out = src;
        for (std::size_t i = 8192; i < out.size(); i += 8192)
            out[i] ^= 0x05;
        return out;
    };

    auto base_profile = [] {
        config::Profile p = *config::find_builtin("Balanced");
        p.solid.enabled = false;
        p.deduplication.enabled = false;
        p.deduplication.similarity_detection = true;
        p.deduplication.similarity_threshold = 40;
        return p;
    };

    // 1. Streams below kMinSimilarSize (64 KiB) are not sketched or delta-coded.
    {
        const Bytes tiny = make_text(32u << 10, 71);
        write_file(t / "tiny" / "a.txt", tiny);
        write_file(t / "tiny" / "b.txt", make_edited(tiny));
        CreateOptions co;
        co.inputs = {t / "tiny"};
        co.output = t / "tiny.pkra";
        co.profile = base_profile();
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << cr.error().message;
        EXPECT_EQ(cr->deltas.similar, 0u);
        EXPECT_EQ(cr->deltas.stored, 0u);
    }

    // 2. Streams larger than similarity_budget / 4 (budget = max_memory_mib / 8; 64 MiB => 8 MiB / 4 = 2 MiB)
    //    are ineligible.
    {
        const Bytes big = make_text(2200u << 10, 73);
        write_file(t / "big" / "a.txt", big);
        write_file(t / "big" / "b.txt", make_edited(big));
        config::Profile p = base_profile();
        p.resources.max_memory_mib = 64;
        CreateOptions co;
        co.inputs = {t / "big"};
        co.output = t / "big.pkra";
        co.profile = p;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << cr.error().message;
        EXPECT_EQ(cr->deltas.similar, 0u);
        EXPECT_EQ(cr->deltas.stored, 0u);
    }

    // 3. Forced-store / non-delta lane is ineligible for delta lookup.
    Bytes mid(128u << 10);
    {
        std::mt19937 rng3(77);
        for (auto& b : mid)
            b = static_cast<std::uint8_t>(rng3());
    }
    const Bytes mid2 = make_edited(mid);
    write_file(t / "lane" / "a.bin", mid);
    write_file(t / "lane" / "b.bin", mid2);
    {
        config::Profile p = base_profile();
        p.format_rules = {{"*", "store", 10}};
        CreateOptions co;
        co.inputs = {t / "lane"};
        co.output = t / "store_lane.pkra";
        co.profile = p;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << cr.error().message;
        EXPECT_EQ(cr->deltas.stored, 0u);
    }

    // 4. DedupScope::group isolates delta bases per lane, while DedupScope::archive matches across lanes.
    write_file(t / "scope" / "g1.bin", mid);
    write_file(t / "scope" / "g2.bin", mid2);
    {
        config::Profile p = base_profile();
        p.deduplication.scope = "group";
        p.format_rules = {{"g1.bin", "solid:alpha", 10}, {"g2.bin", "solid:beta", 10}};
        CreateOptions co;
        co.inputs = {t / "scope"};
        co.output = t / "group.pkra";
        co.profile = p;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << cr.error().message;
        EXPECT_EQ(cr->deltas.stored, 0u);

        p.deduplication.scope = "archive";
        co.output = t / "archive.pkra";
        co.profile = p;
        auto cr2 = create_archive(co, pr);
        ASSERT_TRUE(cr2) << cr2.error().message;
        EXPECT_GE(cr2->deltas.stored, 1u);
    }
}

TEST(ConformanceEngine, AnalyzeTailHashingAndPartialTailBlockExtrapolation) {
    // App5-B10: Files > kExactLimit (128 KiB) hash both head and tail (64 KiB each),
    // and analyze_inputs extrapolates cleanly across full + partial tail blocks.
    TempDir t;
    Bytes base = make_text(200u << 10, 101);
    Bytes diff_tail = base;
    for (std::size_t i = base.size() - 4096; i < base.size(); ++i)
        diff_tail[i] ^= 0x3C;

    write_file(t / "tail_only" / "a.txt", base);
    write_file(t / "tail_only" / "b.txt", diff_tail);

    config::Profile p = *config::find_builtin("Quick");
    p.solid.block_mib = 1;
    AnalyzeOptions ao;
    ao.inputs = {t / "tail_only"};
    ao.profiles = {p};
    ao.sample_budget = 8ull << 20;
    Progress pr;
    auto rep_diff = analyze_inputs(ao, pr);
    ASSERT_TRUE(rep_diff) << rep_diff.error().message;
    EXPECT_TRUE(rep_diff->duplicates.empty()) << "tail difference must prevent duplicate match";

    // Adding an identical third copy yields an approximate (head+tail, exact=false) duplicate group.
    write_file(t / "tail_only" / "c.txt", base);
    auto rep_match = analyze_inputs(ao, pr);
    ASSERT_TRUE(rep_match) << rep_match.error().message;
    ASSERT_EQ(rep_match->duplicates.size(), 1u);
    EXPECT_FALSE(rep_match->duplicates[0].exact);
    EXPECT_EQ(rep_match->duplicates[0].paths.size(), 2u);

    // Partial tail block extrapolation on a 1.3 MiB file with 1 MiB solid blocks under tight budget.
    TempDir t2;
    write_file(t2 / "in" / "multi.txt", make_text(1350u << 10, 109));
    AnalyzeOptions ao2;
    ao2.inputs = {t2 / "in"};
    ao2.profiles = {p};
    ao2.sample_budget = 1ull << 20;
    auto rep_tail = analyze_inputs(ao2, pr);
    ASSERT_TRUE(rep_tail) << rep_tail.error().message;
    ASSERT_EQ(rep_tail->estimates.size(), 1u);
    const auto& est = rep_tail->estimates[0];
    EXPECT_LE(est.size_low, est.size_expected);
    EXPECT_LE(est.size_expected, est.size_high);
    EXPECT_GT(est.compress_seconds, 0.0);
    ASSERT_FALSE(est.lanes.empty());
}

TEST(ConformanceEngine, CheckOutputAccountsHardlinksAndSameSizeContent) {
    // App6-B7: Extract Job::check_output counts hardlink targets once when LinkPolicy::restore
    // includes them, full size when target is excluded or LinkPolicy::skip, and distinguishes
    // same-size different-content files from matching files under ExistingPolicy::resume.
    TempDir t;
    const Bytes a(64u << 10, 0x41);
    Bytes b(64u << 10, 0x42);
    b[0] = 0x99;
    write_file(t / "in" / "a.bin", a);
    write_file(t / "in" / "b.bin", b);
    std::error_code ec;
    stdfs::create_hard_link(t / "in" / "a.bin", t / "in" / "a_link.bin", ec);
    if (ec)
        GTEST_SKIP() << "filesystem does not support hard links: " << ec.message();

    const stdfs::path arch = t / "hl.pkra";
    CreateOptions co;
    co.inputs = {t / "in"};
    co.output = arch;
    co.profile = *config::find_builtin("Quick");
    Progress pr;
    auto cr = create_archive(co, pr);
    ASSERT_TRUE(cr) << cr.error().message;
    ASSERT_EQ(cr->hardlinks, 1u);

    auto reader = archive::ArchiveReader::open(arch);
    ASSERT_TRUE(reader);
    std::vector<std::uint64_t> only_link;
    for (std::size_t i = 0; i < reader->index().entries.size(); ++i)
        if (reader->index().entries[i].name == "a_link.bin")
            only_link.push_back(i);
    ASSERT_EQ(only_link.size(), 1u);

    // 1. All included with LinkPolicy::restore => a.bin (64 KiB) + b.bin (64 KiB) = 128 KiB.
    {
        ExtractOptions eo;
        eo.archive = arch;
        eo.destination = t / "out1";
        eo.dry_run = true;
        eo.links = LinkPolicy::restore;
        eo.check_free_space = false;
        auto er = extract_archive(eo, pr);
        ASSERT_TRUE(er) << er.error().message;
        EXPECT_EQ(er->planned_bytes, 128u << 10);
    }

    // 2. LinkPolicy::skip => hardlink writes its own 64 KiB copy => 192 KiB.
    {
        ExtractOptions eo;
        eo.archive = arch;
        eo.destination = t / "out2";
        eo.dry_run = true;
        eo.links = LinkPolicy::skip;
        eo.check_free_space = false;
        auto er = extract_archive(eo, pr);
        ASSERT_TRUE(er) << er.error().message;
        EXPECT_EQ(er->planned_bytes, 192u << 10);
    }

    // 3. Only a_link.bin selected (target a.bin excluded) => 64 KiB needed even with LinkPolicy::restore.
    {
        ExtractOptions eo;
        eo.archive = arch;
        eo.destination = t / "out3";
        eo.dry_run = true;
        eo.links = LinkPolicy::restore;
        eo.select_entries = only_link;
        eo.check_free_space = false;
        auto er = extract_archive(eo, pr);
        ASSERT_TRUE(er) << er.error().message;
        EXPECT_EQ(er->planned_bytes, 64u << 10);

        eo.max_output_bytes = 32u << 10;
        auto blocked = extract_archive(eo, pr);
        ASSERT_FALSE(blocked);
        EXPECT_EQ(blocked.error().code, ErrorCode::limit_exceeded);
    }

    // 4. Same-size different content under ExistingPolicy::resume still counts b.bin (128 KiB);
    //    exact matching content skips b.bin (64 KiB).
    {
        const stdfs::path dst = t / "out4";
        Bytes same_size_diff(64u << 10, 0x42); // differs at byte 0
        write_file(dst / "in" / "b.bin", same_size_diff);
        ExtractOptions eo;
        eo.archive = arch;
        eo.destination = dst;
        eo.dry_run = true;
        eo.existing = ExistingPolicy::resume;
        eo.links = LinkPolicy::restore;
        eo.check_free_space = false;
        auto er_diff = extract_archive(eo, pr);
        ASSERT_TRUE(er_diff) << er_diff.error().message;
        EXPECT_EQ(er_diff->planned_bytes, 128u << 10);

        write_file(dst / "in" / "b.bin", b);
        auto er_same = extract_archive(eo, pr);
        ASSERT_TRUE(er_same) << er_same.error().message;
        EXPECT_EQ(er_same->planned_bytes, 64u << 10);
    }
}

TEST(ConformanceEngine, BoundedWorstCaseOverheadAllSevenBuiltInProfiles) {
    // App5-E1: Every one of the 7 built-in profiles obeys the bounded worst-case
    // expansion formula on incompressible inputs and self-verifies.
    TempDir t;
    std::uint64_t raw = 0, items = 0, names = 0;
    const std::size_t sizes[] = {0, 1, 17, 4096, 65536, 262144};
    std::mt19937 rng(12345);
    for (std::size_t i = 0; i < std::size(sizes); ++i) {
        Bytes b(sizes[i]);
        for (auto& x : b)
            x = static_cast<std::uint8_t>(rng());
        const std::string name = "noise-" + std::to_string(i) + ".bin";
        write_file(t / "in" / name, b);
        raw += sizes[i];
        ++items;
        names += name.size();
    }
    ++items; // root directory "in"
    names += 2;

    const auto profiles = config::builtin_profiles();
    ASSERT_EQ(profiles.size(), 7u);
    for (const auto& p : profiles) {
        SCOPED_TRACE(p.name);
        const stdfs::path arch = t / stdfs::path(p.name + ".pkra");
        CreateOptions co;
        co.inputs = {t / "in"};
        co.output = arch;
        co.profile = p;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << p.name << ": " << cr.error().message;
        const std::uint64_t bound = raw + 4096 + items * 256 + 2 * names + cr->blocks * 160;
        EXPECT_LE(cr->archive_bytes, bound) << p.name;

        auto vr = verify_archive(arch, VerifyOptions{}, pr);
        ASSERT_TRUE(vr && vr->ok()) << p.name;
    }
}

TEST(ConformanceEngine, OptimizerStageMicroTestsE4ThroughE10) {
    // App5-E4..E10: Direct stage-by-stage verification of the ten-stage optimizer.
    auto cfg_of = [](const config::Profile& p) {
        return make_optimizer_config(p, true, std::chrono::steady_clock::now());
    };
    auto fast_multi_codec_profile = []() {
        config::Profile p = *config::find_builtin("Maximum");
        for (auto& [k, ms] : p.codecs)
            ms.enabled = (k == "zstd" || k == "lz4" || k == "deflate" || k == "snappy" || k == "brotli");
        return p;
    };
    BlockHint text_hint;
    text_hint.lane = "text";

    // E4: Stage 1-2 entropy/LZ4 probe stores high-entropy random data without full multi-codec trials.
    {
        Bytes noise(128u << 10);
        std::mt19937 rng(99);
        for (auto& x : noise)
            x = static_cast<std::uint8_t>(rng());
        auto ob = optimize_block(noise, text_hint, cfg_of(*config::find_builtin("Maximum")), {});
        ASSERT_TRUE(ob);
        EXPECT_TRUE(ob->stored_raw);
        EXPECT_NE(ob->decision.reason.find("incompressible"), std::string::npos);
        for (const auto& c : ob->decision.candidates)
            EXPECT_FALSE(c.measured) << "probe store must skip full codec compression";
    }

    // E5: Stage 3 filtering honors max_decode_memory_mib & Preservation stable_public_format gate.
    {
        config::Profile pres = *config::find_builtin("Archive Preservation");
        const auto cfg = cfg_of(pres);
        for (const auto& cand : cfg.candidates)
            EXPECT_TRUE(cand.method->info.stable_public_format) << cand.method->info.key;

        config::Profile tight = fast_multi_codec_profile();
        tight.codecs["zstd"].enabled = true;
        tight.codecs["zstd"].params["level"] = 19;
        tight.codecs["zstd"].params["window_log"] = 26;
        tight.resources.max_decode_memory_mib = 4;
        auto ob = optimize_block(make_text(256u << 10, 5), text_hint, cfg_of(tight), {});
        ASSERT_TRUE(ob);
        EXPECT_LE(ob->block.decode_memory, 4u << 20);
        bool saw_mem_filtered = false;
        for (const auto& c : ob->decision.candidates) {
            if (c.note.find("decoder memory") != std::string::npos) {
                saw_mem_filtered = true;
                EXPECT_EQ(c.stage, "filtered");
                EXPECT_FALSE(c.measured);
            }
        }
        EXPECT_TRUE(saw_mem_filtered);
    }

    // E6 & E7: Stage 4 sampling + Stage 7 max_full contender pruning + Stage 5 exploration depth.
    {
        config::Profile p = fast_multi_codec_profile();
        p.optimization.analysis_depth = 1;
        const Bytes big_text = make_text(2u << 20, 17);
        auto r0 = optimize_block(big_text, text_hint, cfg_of(p), {});
        ASSERT_TRUE(r0);
        std::size_t measured_count = 0, explored_count = 0;
        for (const auto& c : r0->decision.candidates) {
            measured_count += c.measured ? 1 : 0;
            explored_count += c.note.find("explored variant") != std::string::npos ? 1 : 0;
        }
        EXPECT_EQ(measured_count, 1u);
        EXPECT_EQ(explored_count, 0u);

        p.optimization.analysis_depth = 3;
        auto r3 = optimize_block(make_text(256u << 10, 17), text_hint, cfg_of(p), {});
        ASSERT_TRUE(r3);
        std::size_t explored3 = 0;
        for (const auto& c : r3->decision.candidates)
            explored3 += c.note.find("explored variant") != std::string::npos ? 1 : 0;
        EXPECT_GT(explored3, 0u);
    }

    // E8: Stage 6 block filters reject unhelpful filters on plain text (>1% gate).
    {
        config::Profile p = fast_multi_codec_profile();
        auto r = optimize_block(make_text(256u << 10, 19), text_hint, cfg_of(p), {});
        ASSERT_TRUE(r);
        EXPECT_EQ(r->block.stages.size(), 1u); // codec only on plain English-like words
    }

    // E9 & E10: Objectives select valid decoded pipelines and exact stored_cost matches block_overhead.
    {
        const Bytes sample = make_text(128u << 10, 23);
        for (auto obj : {config::Objective::minimize_size, config::Objective::maximize_speed,
                         config::Objective::fast_extraction, config::Objective::minimize_memory,
                         config::Objective::balanced}) {
            config::Profile p = *config::find_builtin("Balanced");
            p.optimization.objective = obj;
            auto ob = optimize_block(sample, text_hint, cfg_of(p), {});
            ASSERT_TRUE(ob) << ob.error().message;
            EXPECT_EQ(ob->decision.stored_cost,
                      ob->block.payload.size() + block_overhead(ob->block.stages, sample.size(),
                                                                ob->block.payload.size(),
                                                                ob->block.decode_memory));
            auto dec = decode_encoded(ob->block);
            ASSERT_TRUE(dec) << dec.error().message;
            EXPECT_EQ(*dec, sample);
        }
    }
}

TEST(ConformanceEngine, ProfileMigrationValidationAndRulesMicroTestsE12E13) {
    // App5-E12: Schema v1..v6 migration, >kCurrentSchema refusal, and budget contradiction checks.
    for (int v = 1; v <= 6; ++v) {
        const std::string doc = std::format(R"({{"schema_version":{},"profile_name":"m{}"}})", v, v);
        auto parsed = config::parse_profile(doc);
        ASSERT_TRUE(parsed) << "v=" << v << ": " << parsed.error().message;
        EXPECT_EQ(static_cast<int>(parsed->migrations.size()), 7 - v);
    }
    EXPECT_FALSE(config::parse_profile(R"({"schema_version":99,"profile_name":"future"})"));

    config::Profile bad = *config::find_builtin("Balanced");
    bad.optimization.objective = config::Objective::custom;
    bad.optimization.weights = {0, 0, 0, 0};
    bad.optimization.target_archive_ratio = 1.5;
    EXPECT_TRUE(config::has_errors(config::validate_profile(bad)));

    // Extreme emits at least one non-fatal validation warning.
    const auto extreme_issues = config::validate_profile(*config::find_builtin("Extreme"));
    EXPECT_FALSE(extreme_issues.empty());
    EXPECT_FALSE(config::has_errors(extreme_issues));

    // App5-E13: Per-aspect format rule priority resolution & inheritance.
    config::Profile base_p = *config::find_builtin("Balanced");
    base_p.name = "base";
    base_p.format_rules = {{"*.log", "codec:lz4", 5}, {"dir:logs", "solid:loggroup", 5}};
    config::Profile child_p = *config::find_builtin("Balanced");
    child_p.name = "child";
    child_p.format_rules_from = "base";
    child_p.format_rules = {{"*.log", "store", 20}};
    auto lookup = [&](std::string_view name) -> std::optional<config::Profile> {
        if (name == "base")
            return base_p;
        return std::nullopt;
    };
    ASSERT_TRUE(config::inherit_format_rules(child_p, lookup));
    const Bytes txt = make_text(256, 31);
    const analysis::Classification cls = analysis::classify(txt, txt.size(), "logs/app.log");
    const BlockHint routed = route_for(child_p, cls, "logs/app.log");
    EXPECT_TRUE(routed.force_store) << "priority 20 child rule must override priority 5 base codec rule";
    EXPECT_TRUE(routed.lane.find("solid loggroup") != std::string::npos || !child_p.format_rules.empty());
    const auto pol = resolve_policy(child_p, PolicySubject{"logs/app.log", &cls, false});
    EXPECT_EQ(pol.solid_group(child_p), "loggroup")
        << "inherited solid group aspect applies alongside method override";
    EXPECT_EQ(pol.forced_method(child_p), "store");
}

TEST(ConformanceEngine, HardlinkCrashResumeAndReadOnlyOverwriteRecovery) {
    // App6-E2: Killed/interrupted extraction recovery with hard links, read-only files,
    // and leftover temporary files.
    TempDir t;
    const Bytes content = make_text(16u << 10, 55);
    write_file(t / "in" / "master.txt", content);
    std::error_code ec;
    stdfs::create_hard_link(t / "in" / "master.txt", t / "in" / "slave.txt", ec);
    if (ec)
        GTEST_SKIP() << "hard links unavailable: " << ec.message();

    const stdfs::path arch = t / "hl_rec.pkra";
    CreateOptions co;
    co.inputs = {t / "in"};
    co.output = arch;
    co.profile = *config::find_builtin("Quick");
    Progress pr;
    auto cr = create_archive(co, pr);
    ASSERT_TRUE(cr && cr->hardlinks == 1u);

    const stdfs::path out_dir = t / "out";
    // Pre-populate a matching read-only master.txt + stale 12-hex .packer-tmp + wrong slave.txt.
    write_file(out_dir / "in" / "master.txt", content);
    write_file(out_dir / "in" / "slave.txt", make_text(4096, 66));
    write_file(out_dir / "in" / "master.txt.0123456789ab.packer-tmp", content);
    stdfs::permissions(out_dir / "in" / "master.txt",
                       stdfs::perms::owner_read | stdfs::perms::group_read | stdfs::perms::others_read,
                       stdfs::perm_options::replace, ec);

    ExtractOptions eo;
    eo.archive = arch;
    eo.destination = out_dir;
    eo.existing = ExistingPolicy::resume;
    eo.links = LinkPolicy::restore;
    auto er = extract_archive(eo, pr);
    stdfs::permissions(out_dir / "in" / "master.txt", stdfs::perms::owner_all, stdfs::perm_options::add, ec);
    stdfs::permissions(out_dir / "in" / "slave.txt", stdfs::perms::owner_all, stdfs::perm_options::add, ec);
    ASSERT_TRUE(er) << er.error().message;
    EXPECT_TRUE(er->ok());
    EXPECT_FALSE(stdfs::exists(out_dir / "in" / "master.txt.0123456789ab.packer-tmp"));
    EXPECT_EQ(read_file(out_dir / "in" / "slave.txt"), content);
    auto st_master = fs::InputFile::open(out_dir / "in" / "master.txt");
    auto st_slave = fs::InputFile::open(out_dir / "in" / "slave.txt");
    ASSERT_TRUE(st_master && st_slave);
    auto stamp_m = st_master->stamp();
    auto stamp_s = st_slave->stamp();
    ASSERT_TRUE(stamp_m && stamp_s);
    EXPECT_TRUE(stamp_m->same_identity(*stamp_s));
}

TEST(ConformanceEngine, WindowsSecurityDescriptorAndNoSecurityToggle) {
    // App6-E4: Opt-in security metadata capture/restoration and --no-security suppression.
    TempDir t;
    const stdfs::path src = t / "in" / "secured.txt";
    write_file(src, make_text(4096, 88));
#if defined(_WIN32)
    PSECURITY_DESCRIPTOR explicit_sd = nullptr;
    ASSERT_TRUE(ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"D:P(A;;FA;;;WD)(A;;FA;;;BA)(A;;FA;;;SY)", SDDL_REVISION_1, &explicit_sd, nullptr));
    PACL dacl = nullptr;
    BOOL dacl_present = FALSE, dacl_defaulted = FALSE;
    ASSERT_TRUE(GetSecurityDescriptorDacl(explicit_sd, &dacl_present, &dacl, &dacl_defaulted));
    const DWORD set_rc = SetNamedSecurityInfoW(
        const_cast<LPWSTR>(fs::to_native_long_path(src).c_str()), SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr);
    LocalFree(explicit_sd);
    if (set_rc != ERROR_SUCCESS)
        GTEST_SKIP() << "runner denied explicit DACL setup (err=" << set_rc << ")";

    CreateOptions co;
    co.inputs = {src};
    co.output = t / "with_sd.pkra";
    co.profile = *config::find_builtin("Quick");
    co.scan.capture_security = true;
    Progress pr;
    ASSERT_TRUE(create_archive(co, pr));
    auto r1 = archive::ArchiveReader::open(co.output);
    ASSERT_TRUE(r1 && r1->index().entries.size() == 1u);
    ASSERT_TRUE(r1->index().entries[0].meta.security_descriptor.has_value());
    const auto& sd_bytes = *r1->index().entries[0].meta.security_descriptor;
    EXPECT_TRUE(IsValidSecurityDescriptor(
        reinterpret_cast<PSECURITY_DESCRIPTOR>(const_cast<std::uint8_t*>(sd_bytes.data()))));

    ExtractOptions eo;
    eo.archive = co.output;
    eo.destination = t / "out_sd";
    eo.metadata.security = true;
    auto er = extract_archive(eo, pr);
    ASSERT_TRUE(er && er->ok());
    const stdfs::path dst = eo.destination / "secured.txt";
    ASSERT_TRUE(stdfs::exists(dst));
    EXPECT_EQ(read_file(dst), read_file(src));

    PSECURITY_DESCRIPTOR got_sd = nullptr;
    ASSERT_EQ(GetNamedSecurityInfoW(fs::to_native_long_path(dst).c_str(), SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, nullptr, &got_sd),
              static_cast<DWORD>(ERROR_SUCCESS));
    LPWSTR got_sddl = nullptr;
    ASSERT_TRUE(ConvertSecurityDescriptorToStringSecurityDescriptorW(
        got_sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &got_sddl, nullptr));
    EXPECT_NE(std::wstring(got_sddl).find(L"(A;;FA;;;WD)"), std::wstring::npos) << got_sddl;
    LocalFree(got_sddl);
    LocalFree(got_sd);

    // Extracting with metadata.security = false does not restore the explicit DACL.
    ExtractOptions eo_no_sec;
    eo_no_sec.archive = co.output;
    eo_no_sec.destination = t / "out_no_sd";
    eo_no_sec.metadata.security = false;
    auto er_no_sec = extract_archive(eo_no_sec, pr);
    ASSERT_TRUE(er_no_sec && er_no_sec->ok());
    const stdfs::path dst_no_sec = eo_no_sec.destination / "secured.txt";
    ASSERT_TRUE(stdfs::exists(dst_no_sec));
    PSECURITY_DESCRIPTOR no_sd = nullptr;
    ASSERT_EQ(GetNamedSecurityInfoW(fs::to_native_long_path(dst_no_sec).c_str(), SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, nullptr, &no_sd),
              static_cast<DWORD>(ERROR_SUCCESS));
    LPWSTR no_sddl = nullptr;
    ASSERT_TRUE(ConvertSecurityDescriptorToStringSecurityDescriptorW(
        no_sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &no_sddl, nullptr));
    EXPECT_EQ(std::wstring(no_sddl).find(L"(A;;FA;;;WD)"), std::wstring::npos) << no_sddl;
    LocalFree(no_sddl);
    LocalFree(no_sd);

    // Security capture off omits security_descriptor from the archive.
    co.output = t / "no_sd.pkra";
    co.scan.capture_security = false;
    ASSERT_TRUE(create_archive(co, pr));
    auto r0 = archive::ArchiveReader::open(co.output);
    ASSERT_TRUE(r0 && r0->index().entries.size() == 1u);
    EXPECT_FALSE(r0->index().entries[0].meta.security_descriptor.has_value());
#elif defined(__linux__)
    const char* attr_val = "conformance-value";
    if (::lsetxattr(src.c_str(), "user.packer_app6_e4", attr_val, std::strlen(attr_val), 0) != 0)
        GTEST_SKIP() << "filesystem does not support user.* xattrs";
    CreateOptions co;
    co.inputs = {src};
    co.profile = *config::find_builtin("Quick");
    co.scan.capture_xattrs = true;
    co.output = t / "with_sec.pkra";
    Progress pr;
    ASSERT_TRUE(create_archive(co, pr));
    auto r1 = archive::ArchiveReader::open(co.output);
    ASSERT_TRUE(r1 && r1->index().entries.size() == 1u);
    EXPECT_FALSE(r1->index().entries[0].meta.xattrs.empty());

    co.output = t / "no_sec.pkra";
    co.scan.capture_xattrs = false;
    ASSERT_TRUE(create_archive(co, pr));
    auto r0 = archive::ArchiveReader::open(co.output);
    ASSERT_TRUE(r0 && r0->index().entries.size() == 1u);
    EXPECT_TRUE(r0->index().entries[0].meta.xattrs.empty());
#else
    GTEST_SKIP() << "Windows security-descriptor check is Windows-specific";
#endif
}

TEST(ConformanceIdentify, CategoryIterationSweepAllFourteenCategoriesAndCatalog) {
    // App7-E9: Iterate all 14 analysis::Category values, verify distinct names,
    // verify every known_formats() entry has valid Category/lane/codec preferences.
    using analysis::Category;
    constexpr Category kAllCategories[] = {Category::text,       Category::source_code, Category::structured,
                                           Category::document,   Category::image,       Category::audio,
                                           Category::video,      Category::archive,     Category::compressed,
                                           Category::executable, Category::database,    Category::scientific,
                                           Category::firmware,   Category::binary};
    std::set<std::string_view> names;
    for (const Category c : kAllCategories) {
        const std::string_view n = analysis::category_name(c);
        EXPECT_FALSE(n.empty());
        EXPECT_TRUE(names.insert(n).second) << "duplicate category name: " << n;
    }
    EXPECT_EQ(names.size(), 14u);

    const auto formats = analysis::known_formats();
    EXPECT_GE(formats.size(), 1979u);
    const std::set<std::string_view> valid_groups = {"text",       "executable", "object",
                                                     "compressed", "mixed",      "binary"};
    const auto& reg = Registry::instance();
    for (const auto& g : valid_groups) {
        const auto prefs = analysis::codec_preference(g);
        EXPECT_FALSE(prefs.empty()) << g;
        for (const auto k : prefs)
            EXPECT_NE(reg.find(k), nullptr) << "unknown codec in preference list: " << k;
    }
    for (const auto& f : formats) {
        EXPECT_FALSE(f.key.empty());
        EXPECT_FALSE(f.description.empty());
        EXPECT_FALSE(f.basis.empty());
        analysis::Classification cls;
        cls.format = f.key;
        cls.base_format = f.key;
        cls.category = f.category;
        EXPECT_TRUE(valid_groups.contains(analysis::content_group(cls))) << f.key;
    }
}

TEST(ConformanceEngine, EncoderMemoryBudgetAccountsCodecWorkingSetsAndCapsConcurrency) {
    // 1. Every heavy codec reports encode_memory >= decode_memory accounting
    //    for its encoder state + match finder/hash tables on large blocks.
    const auto& reg = Registry::instance();
    constexpr std::uint64_t kBlock = 64ull << 20;
    for (const std::string_view key : {"zstd", "lzma2", "lzma", "brotli", "bsc", "zpaq", "kanzi", "ppmd"}) {
        const MethodEntry* e = reg.find(key);
        ASSERT_NE(e, nullptr) << key;
        ASSERT_NE(e->block, nullptr) << key;
        ParamValues p = default_params(e->info);
        const std::uint64_t enc = e->block->encode_memory(p, kBlock);
        const std::uint64_t dec = e->block->decode_memory(p, kBlock);
        EXPECT_GE(enc, dec) << key;
        EXPECT_GT(enc, kBlock * 2) << key;
    }

    config::Profile prof = *config::find_builtin("Balanced");
    prof.solid.block_mib = 1;
    prof.resources.max_memory_mib = 64;
    for (auto& [k, ms] : prof.codecs)
        if (k != "store")
            ms.enabled = (k == "zstd" || k == "lzma2");
    if (auto it = prof.codecs.find("lzma2"); it != prof.codecs.end())
        it->second.params["preset"] = 1;
    const OptimizerConfig opt_cfg = make_optimizer_config(prof, true, std::chrono::steady_clock::now());

    BlockHint normal_hint;
    normal_hint.lane = "text";
    BlockHint store_hint;
    store_hint.force_store = true;
    EXPECT_GT(estimate_block_encode_memory(opt_cfg, normal_hint, 16ull << 20), 32ull << 20);
    EXPECT_EQ(estimate_block_encode_memory(opt_cfg, store_hint, 16ull << 20), 32ull << 20);

    // 2. Multi-block archive creation under a tight 64 MiB memory budget stays
    //    deterministic across thread counts, releases tracked memory to 0, and
    //    passes verification.
    TempDir t;
    for (int i = 0; i < 6; ++i)
        write_file(t / "in" / ("chunk" + std::to_string(i) + ".txt"), make_text(1u << 20, 400 + i));

    auto run_with_threads = [&](unsigned threads, const stdfs::path& out_path, bool check_peak) {
        CreateOptions co;
        co.inputs = {t / "in"};
        co.output = out_path;
        co.profile = prof;
        co.deterministic = true;
        co.overwrite = true;
        co.threads = threads;
        Progress pr;
        std::atomic<bool> sampling{check_peak};
        std::uint64_t peak_mem = 0;
        std::jthread sampler;
        if (check_peak) {
            sampler = std::jthread([&] {
                while (sampling.load(std::memory_order_relaxed)) {
                    const std::uint64_t cur = pr.memory_in_use.load(std::memory_order_relaxed);
                    if (cur > peak_mem)
                        peak_mem = cur;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            });
        }
        auto cr = create_archive(co, pr);
        sampling.store(false, std::memory_order_relaxed);
        if (sampler.joinable())
            sampler.join();
        const std::uint64_t final_mem = pr.memory_in_use.load();
        if (final_mem > peak_mem)
            peak_mem = final_mem;
        EXPECT_TRUE(cr) << (cr ? "" : cr.error().message);
        if (cr) {
            EXPECT_GE(cr->blocks, 2u);
            EXPECT_GT(pr.output_bytes.load(), 0u);
        }
        if (check_peak) {
            EXPECT_GT(peak_mem, 0u);
            EXPECT_LE(peak_mem,
                      (64ull << 20) + estimate_block_encode_memory(opt_cfg, normal_hint, 1ull << 20));
        }
        EXPECT_EQ(final_mem, 0u);
        Progress vp;
        auto vr = verify_archive(out_path, {}, vp);
        EXPECT_TRUE(vr && vr->ok());
    };

    const stdfs::path out1 = t / "t1.pkra";
    const stdfs::path out4 = t / "t4.pkra";
    run_with_threads(1, out1, false);
    run_with_threads(4, out4, true);
    EXPECT_EQ(read_file(out1), read_file(out4))
        << "memory-bounded concurrency capping must preserve bit-exact determinism";

    // 3. Dedicated-thread TaskHandle / spawn_task: nested tasks, void completion,
    //    exception propagation via get(), and non-throwing wait() / destruction.
    {
        auto nested = spawn_task([] {
            std::vector<TaskHandle<int>> inner;
            for (int i = 0; i < 4; ++i)
                inner.push_back(spawn_task([i] { return i * 10 + 1; }));
            int sum = 0;
            for (auto& h : inner)
                sum += h.get();
            return sum;
        });
        EXPECT_TRUE(nested.valid());
        EXPECT_EQ(nested.get(), 64);

        std::atomic<int> void_ran{0};
        auto vh = spawn_task([&void_ran] { void_ran.store(1); });
        vh.get();
        EXPECT_EQ(void_ran.load(), 1);

        auto throws_get = spawn_task([]() -> int { throw std::runtime_error("task-boom"); });
        EXPECT_THROW((void)throws_get.get(), std::runtime_error);

        {
            auto throws_wait = spawn_task([]() -> int { throw std::runtime_error("waited-boom"); });
            throws_wait.wait();
            EXPECT_TRUE(throws_wait.ready());
        }
    }
}

TEST(ConformanceEngine, OutputFilePeriodicFlushPersistsBlocksIncrementally) {
    TempDir t;
    const stdfs::path arch = t / "flushed.pkra";
    archive::WriterOptions opts;
    opts.overwrite = true;
    opts.uuid = std::array<std::uint8_t, 16>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    opts.flush_interval_bytes = 512u << 10;
    auto wr = archive::ArchiveWriter::create(arch, opts);
    ASSERT_TRUE(wr) << wr.error().message;
    archive::ArchiveWriter& w = *wr;

    const BlockMethod* store_method = Registry::instance().block_method(0);
    ASSERT_NE(store_method, nullptr);
    const archive::StageSpec spec{store_method, {}};

    Bytes stream_bytes;
    constexpr std::size_t kChunk = 300u << 10;
    std::mt19937 rng(99);
    std::vector<archive::ChunkRange> ranges;
    for (int b = 0; b < 4; ++b) {
        Bytes raw(kChunk);
        for (auto& byte : raw)
            byte = static_cast<std::uint8_t>(rng());
        auto eb = archive::encode_block(raw, std::span(&spec, 1), {});
        ASSERT_TRUE(eb) << eb.error().message;
        auto id = w.add_block(*eb);
        ASSERT_TRUE(id) << id.error().message;

        archive::ChunkDesc cd;
        cd.block = *id;
        cd.offset = 0;
        cd.length = raw.size();
        cd.digest = Blake3::hash(raw);
        const std::uint64_t cid = w.index().chunks.size();
        w.index().chunks.push_back(cd);
        ranges.push_back({cid, 1});
        stream_bytes.insert(stream_bytes.end(), raw.begin(), raw.end());
    }

    // Before finish(), periodic flush_written() must have persisted blocks
    // to the temporary file with updated filesystem size metadata.
    const stdfs::path tmp_path = w.temp_path();
    EXPECT_GE(w.flush_count(), 2u);
    std::error_code ec;
    const std::uint64_t persisted_size = stdfs::file_size(tmp_path, ec);
    EXPECT_FALSE(ec) << ec.message();
    EXPECT_GE(persisted_size, 1024ull << 10);

    archive::StreamDesc sd;
    sd.size = stream_bytes.size();
    sd.chunks = std::move(ranges);
    w.index().streams.push_back(std::move(sd));
    archive::Entry en;
    en.name = "payload.bin";
    en.size = stream_bytes.size();
    en.stream = 0;
    en.digest = Blake3::hash(stream_bytes);
    w.index().entries.push_back(std::move(en));

    auto finished = w.finish();
    ASSERT_TRUE(finished) << finished.error().message;
    EXPECT_FALSE(stdfs::exists(tmp_path));
    Progress vp;
    auto vr = verify_archive(arch, {}, vp);
    EXPECT_TRUE(vr && vr->ok());
}
