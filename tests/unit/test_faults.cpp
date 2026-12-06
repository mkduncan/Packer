// Fault injection (Section 31.7): a full volume, failing reads, and denied
// permissions during creation and extraction, injected with the file layer's
// test hook. Every run either fails with the operating system's error or
// reports the affected items; no final name ever holds an incomplete file,
// and no temporary file stays behind. Allocation failure is covered by
// full.Cli.MemoryCapEndsWithADocumentedExitCode.
#include "engine/verify.hpp"
#include "fault_support.hpp"

using namespace packer;
using namespace packer::engine;
using namespace packer::fault_support;

TEST(Fault, FullVolumeDuringCreationLeavesNoArchiveAndNoTemporaryFile) {
    TempDir t;
    make_inputs(t / "in");
    std::uint64_t written = 0;
    FaultGuard g([&](IoOp op, const stdfs::path& f, std::uint64_t, std::size_t n) {
        if (op != IoOp::write || f.filename() != "x.pkra")
            return 0;
        written += n;
        return written > (256u << 10) ? kDiskFull : 0;
    });
    auto r = create(t / "in", t / "x.pkra");
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::io);
    EXPECT_NE(r.error().message.find("write failed"), std::string::npos) << r.error().message;
    EXPECT_FALSE(stdfs::exists(t / "x.pkra"));
    EXPECT_EQ(temporary_files(t.path()), 0u);
}

TEST(Fault, FullVolumeDuringExtractionKeepsOnlyCompleteFiles) {
    TempDir t;
    make_inputs(t / "in");
    ASSERT_TRUE(create(t / "in", t / "x.pkra"));
    for (const bool keep_going : {true, false}) {
        const auto dest = t.path() / (keep_going ? "all" : "first");
        std::uint64_t written = 0;
        FaultGuard g([&](IoOp op, const stdfs::path&, std::uint64_t, std::size_t n) {
            if (op != IoOp::write)
                return 0;
            written += n;
            return written > (600u << 10) ? kDiskFull : 0;
        });
        auto r = extract(t / "x.pkra", dest, keep_going);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_FALSE(r->ok());
        EXPECT_TRUE(mentions(r->failures, "write failed"));
        EXPECT_EQ(r->stopped_early, !keep_going);
        const auto complete = complete_files(t.path(), dest);
        EXPECT_GE(complete, 1u);
        EXPECT_LT(complete, 4u);
        EXPECT_EQ(complete, r->files);
        if (keep_going) {
            EXPECT_EQ(r->files + r->failures.size(), 4u);
        }
        EXPECT_EQ(temporary_files(dest), 0u);
    }
}

TEST(Fault, ReadErrorsAreReportedAndNeverTrusted) {
    TempDir t;
    make_inputs(t / "in");
    // Creation: an input that fails mid-read is skipped and reported, or
    // ends the job under the abort policy.
    {
        FaultGuard g([&](IoOp op, const stdfs::path& f, std::uint64_t offset, std::size_t n) {
            return op == IoOp::read && f.filename() == "c.bin" && offset + n > (64u << 10) ? kReadError : 0;
        });
        auto r = create(t / "in", t / "skip.pkra");
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(r->files, 3u);
        ASSERT_EQ(r->issues.size(), 1u);
        EXPECT_NE(r->issues[0].path.find("c.bin"), std::string::npos);
        EXPECT_TRUE(r->issues[0].skipped);
        auto a = create(t / "in", t / "abort.pkra", UnreadablePolicy::abort);
        EXPECT_FALSE(a);
        EXPECT_FALSE(stdfs::exists(t / "abort.pkra"));
        EXPECT_EQ(temporary_files(t.path()), 0u);
    }
    // Extraction and verification: a damaged region of the archive (reads
    // that touch the middle of its payload fail) fails the affected items.
    ASSERT_TRUE(create(t / "in", t / "x.pkra"));
    const std::uint64_t bad = stdfs::file_size(t / "x.pkra") / 3;
    FaultGuard g([&](IoOp op, const stdfs::path& f, std::uint64_t offset, std::size_t n) {
        return op == IoOp::read && f.filename() == "x.pkra" && offset <= bad && bad < offset + n ? kReadError
                                                                                                 : 0;
    });
    auto r = extract(t / "x.pkra", t / "out", true);
    ASSERT_TRUE(r) << r.error().message; // the header and index are intact
    EXPECT_FALSE(r->ok());
    EXPECT_TRUE(mentions(r->failures, "read failed"));
    EXPECT_GE(r->files, 1u);
    EXPECT_EQ(complete_files(t.path(), t / "out"), r->files);
    EXPECT_EQ(temporary_files(t / "out"), 0u);
    Progress p;
    auto v = verify_archive(t / "x.pkra", {}, p);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_FALSE(v->ok());
    EXPECT_TRUE(mentions(v->problems, "read failed"));
}

TEST(Fault, PermissionFailuresAreReportedPerItem) {
    TempDir t;
    make_inputs(t / "in");
    {
        FaultGuard g([&](IoOp op, const stdfs::path& f, std::uint64_t, std::size_t) {
            return op == IoOp::open && f.filename() == "b.txt" ? kDenied : 0;
        });
        auto r = create(t / "in", t / "x.pkra");
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(r->files, 3u);
        ASSERT_EQ(r->issues.size(), 1u);
        EXPECT_NE(r->issues[0].path.find("b.txt"), std::string::npos);
    }
    ASSERT_TRUE(create(t / "in", t / "full.pkra"));
    FaultGuard g([&](IoOp op, const stdfs::path& f, std::uint64_t, std::size_t) {
        return op == IoOp::create && f.filename() == "c.bin" ? kDenied : 0;
    });
    auto r = extract(t / "full.pkra", t / "out", true);
    ASSERT_TRUE(r) << r.error().message;
    ASSERT_EQ(r->failures.size(), 1u);
    EXPECT_NE(r->failures[0].path.find("c.bin"), std::string::npos);
    EXPECT_NE(r->failures[0].message.find("cannot create temporary file"), std::string::npos)
        << r->failures[0].message;
    EXPECT_EQ(r->files, 3u);
    EXPECT_EQ(complete_files(t.path(), t / "out"), 3u);
    EXPECT_FALSE(stdfs::exists(t / "out/in/c.bin"));
    EXPECT_EQ(temporary_files(t / "out"), 0u);
}

// Regression (found by Corruption.EveryFlippedBitAndTruncationIsDetectedOrHarmless):
// verification did not read the index copy, so a damaged copy went unnoticed
// until the primary index failed too.
TEST(Corruption, VerifyReportsADamagedIndexCopy) {
    TempDir t;
    make_inputs(t / "in");
    ASSERT_TRUE(create(t / "in", t / "x.pkra"));
    std::string b = get(t / "x.pkra");
    std::uint64_t copy = 0;
    for (std::size_t k = 8; k-- > 0;)
        copy = (copy << 8) | static_cast<unsigned char>(b[b.size() - 64 + 16 + k]);
    ASSERT_NE(copy, 0u);
    b[static_cast<std::size_t>(copy) + 60] ^= 0x10;
    {
        std::ofstream(t / "d.pkra", std::ios::binary) << b;
    }
    Progress p;
    auto v = verify_archive(t / "d.pkra", {}, p);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->ok());
    EXPECT_NE(v->index_warning.find("index copy differs"), std::string::npos) << v->index_warning;
    VerifyOptions so;
    so.structure_only = true;
    auto s = verify_archive(t / "d.pkra", so, p);
    ASSERT_TRUE(s) << s.error().message;
    EXPECT_NE(s->index_warning.find("index copy differs"), std::string::npos) << s->index_warning;
    auto x = extract(t / "d.pkra", t / "out", false);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(complete_files(t.path(), t / "out"), 4u);
}
