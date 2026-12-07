// Multi-thread stress: several creation, extraction, and
// verification jobs run at once in one process, each on its own thread
// count, and every result must equal the single-threaded one: archives byte
// for byte (deterministic mode), restored files bit for bit. Cross-
// configuration decoding across thread counts is part of the same check.
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/selftest.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "test_support.hpp"

#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace packer;
using namespace packer::engine;
namespace stdfs = std::filesystem;

namespace {

using packer::testsupport::TempDir;

std::string get(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

void put(const stdfs::path& p, const std::string& s) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}

Result<CreateReport> create(const stdfs::path& in, const stdfs::path& out, unsigned threads) {
    CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = *config::find_builtin("Balanced");
    o.profile.solid.block_mib = 1; // many blocks, so many tasks
    o.deterministic = true;
    o.threads = threads;
    Progress p;
    return create_archive(o, p);
}

} // namespace

TEST(Stress, ConcurrentJobsOnManyThreadsAgreeWithOneThread) {
    TempDir t;
    // 24 files of text, noise, and repeated content: about 5 MB.
    std::mt19937 g(31);
    std::vector<std::pair<std::string, std::string>> files;
    for (int f = 0; f < 24; ++f) {
        std::string s;
        const std::size_t n = 120000 + (g() % 160000);
        for (std::size_t i = 0; i < n; ++i) {
            switch (f % 3) {
            case 0:
                s += static_cast<char>('a' + (g() % 9 == 0 ? g() % 26 : i % 17));
                break;
            case 1:
                s += static_cast<char>(g());
                break;
            default:
                s += static_cast<char>("repeated block "[i % 15]);
                break;
            }
        }
        files.emplace_back(std::format("in/d{}/f{:02}.dat", f % 4, f), s);
        put(t.path() / files.back().first, s);
    }
    // Also exercise concurrent decomposition (deflate-rebuild, bzip2-rebuild, zstd-rebuild)
    // alongside raw files under multi-threaded stress and TSan.
    if (auto gz = deflate_rebuild_kat_input()) {
        std::string gs(gz->begin(), gz->end());
        files.emplace_back("in/containers/sample.gz", gs);
        put(t.path() / files.back().first, gs);
    }
    if (auto zs = zstd_rebuild_kat_input()) {
        std::string zss(zs->begin(), zs->end());
        files.emplace_back("in/containers/sample.zst", zss);
        put(t.path() / files.back().first, zss);
    }
    const auto in = t.path() / "in";
    ASSERT_TRUE(create(in, t.path() / "ref.pkra", 1));
    const std::string ref = get(t.path() / "ref.pkra");

    constexpr unsigned kJobs = 6, kRounds = 3;
    std::atomic<unsigned> failures{0};
    std::vector<std::string> errors(kJobs);
    {
        std::vector<std::jthread> jobs;
        for (unsigned j = 0; j < kJobs; ++j) {
            jobs.emplace_back([&, j] {
                auto fail = [&](std::string what) {
                    errors[j] += what + "\n";
                    ++failures;
                };
                for (unsigned round = 0; round < kRounds; ++round) {
                    const unsigned threads = 2u << ((j + round) % 6); // 2 .. 64
                    const auto dir = t.path() / std::format("job{}-{}", j, round);
                    stdfs::create_directories(dir);
                    auto c = create(in, dir / "a.pkra", threads);
                    if (!c) {
                        fail(std::format("create on {} threads: {}", threads, c.error().message));
                        continue;
                    }
                    if (get(dir / "a.pkra") != ref)
                        fail(std::format("archive on {} threads differs", threads));
                    ExtractOptions o;
                    o.archive = (round % 2 ? t.path() / "ref.pkra" : dir / "a.pkra");
                    o.destination = dir / "out";
                    o.threads = 1 + (j * 3 + round) % 16;
                    o.decode_ahead_bytes = 2u << 20;
                    Progress xp;
                    auto x = extract_archive(o, xp);
                    if (!x || !x->ok()) {
                        fail(std::format("extract on {} threads failed", o.threads));
                        continue;
                    }
                    for (const auto& [name, content] : files)
                        if (get(dir / "out" / name) != content)
                            fail(std::format("{} differs after extraction on {} threads", name, o.threads));
                    VerifyOptions vo;
                    vo.threads = 1 + (j + round) % 8;
                    Progress vp;
                    auto v = verify_archive(o.archive, vo, vp);
                    if (!v || !v->ok())
                        fail(std::format("verify on {} threads failed", vo.threads));
                }
            });
        }
    }
    for (unsigned j = 0; j < kJobs; ++j)
        EXPECT_TRUE(errors[j].empty()) << "job " << j << ":\n" << errors[j];
    EXPECT_EQ(failures.load(), 0u);
}

// A build tree on a real machine held directories nested 992 deep; walking it
// one stack frame per level ended the process (access violation on the
// 1 MiB stack). Each level costs the operating system a walk of the whole
// path, so the run time grows with the square of the depth.
TEST(Stress, DeeplyNestedDirectoriesAreArchivedAndRestored) {
    TempDir t;
#if defined(__APPLE__)
    // APFS enforces PATH_MAX = 1024 bytes; 400 nested directories fit below it.
    constexpr int kDepth = 400;
#else
    constexpr int kDepth = 1200;
#endif
#if defined(_WIN32)
    const auto mkdir = [](const stdfs::path& p) {
        return CreateDirectoryW(fs::to_native_long_path(p).c_str(), nullptr) != 0;
    };
    const auto rmdir = [](const stdfs::path& p) { RemoveDirectoryW(fs::to_native_long_path(p).c_str()); };
#else
    const auto mkdir = [](const stdfs::path& p) { return stdfs::create_directory(p); };
    const auto rmdir = [](const stdfs::path& p) {
        std::error_code ec;
        stdfs::remove(p, ec);
    };
#endif
    const stdfs::path root = t.path();
    std::vector<stdfs::path> in{root / "in"}, out{root / "out" / "in"};
    ASSERT_TRUE(mkdir(in[0]));
    for (int i = 0; i < kDepth; ++i) {
        in.push_back(in.back() / "d");
        out.push_back(out.back() / "d");
        ASSERT_TRUE(mkdir(in.back())) << i;
    }
    auto c = create(root / "in", root / "x.pkra", 0);
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_EQ(c->directories, static_cast<std::uint64_t>(kDepth + 1));
    EXPECT_TRUE(c->issues.empty());

    ExtractOptions o;
    o.archive = root / "x.pkra";
    o.destination = root / "out";
    Progress p;
    auto x = extract_archive(o, p);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(x->directories, static_cast<std::uint64_t>(kDepth + 1));
    // The deepest restored directory exists: creating it again fails.
    EXPECT_FALSE(mkdir(out.back()));

    // Paths beyond MAX_PATH are removed level by level, deepest first.
    for (auto* v : {&in, &out})
        for (auto it = v->rbegin(); it != v->rend(); ++it)
            rmdir(*it);
}
