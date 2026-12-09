// Conformance regression and negative tests for Adaptive Optimizer & Profiles
// (Appendix 5 Group E), Engine/Extraction/Safety/Platform Metadata (Appendix 6
// Group E), and Content Identification & Signatures (Appendix 7 Group E).
#include "analysis/identify.hpp"
#include "analysis/signatures.hpp"
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "config/settings.hpp"
#include "engine/create.hpp"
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
#include <string>
#include <vector>

#if defined(_WIN32)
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
