// Memory-leak detection with the debug CRT heap (Debug builds
// with MSVC; the test is registered only there). After a warm-up round fills
// every lazily created table and cache, more rounds of the same jobs must
// leave no allocation behind.
#include "archive/reader.hpp"
#include "engine/analyze.hpp"
#include "engine/inspect.hpp"
#include "engine/verify.hpp"
#include "fault_support.hpp"

#include <crtdbg.h>
#include <cstddef>

using namespace packer;
using namespace packer::engine;
using namespace packer::fault_support;

namespace {

// Creation (with deduplication, solid blocks, and a JPEG transform),
// extraction, full and structure verification, inspection, and analysis.
void round(const TempDir& t) {
    std::error_code ec;
    stdfs::remove_all(t / "out", ec);
    stdfs::remove(t / "a.pkra", ec);
    CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "a.pkra";
    co.profile = *config::find_builtin("Balanced");
    co.threads = 4;
    Progress cp;
    auto c = create_archive(co, cp);
    ASSERT_TRUE(c) << c.error().message;
    auto x = extract(t / "a.pkra", t / "out", false);
    ASSERT_TRUE(x && x->ok());
    for (const bool structure : {false, true}) {
        VerifyOptions vo;
        vo.structure_only = structure;
        vo.threads = 4;
        Progress vp;
        auto v = verify_archive(t / "a.pkra", vo, vp);
        ASSERT_TRUE(v && v->ok());
    }
    auto r = archive::ArchiveReader::open(t / "a.pkra");
    ASSERT_TRUE(r);
    const ArchiveSummary s = summarize(*r, true);
    EXPECT_TRUE(s.decodable);
    AnalyzeOptions ao;
    ao.inputs = {t / "in"};
    ao.profiles = {*config::find_builtin("Quick"), *config::find_builtin("Maximum")};
    ao.sample_budget = 1u << 20;
    Progress ap;
    auto a = analyze_inputs(ao, ap);
    ASSERT_TRUE(a) << a.error().message;
}

} // namespace

TEST(Leaks, RepeatedJobsLeaveNoAllocationBehind) {
    TempDir t;
    make_inputs(t / "in");
    put(t / "in/copy/a.bin", get(t / "in/a.bin")); // whole-file deduplication
    stdfs::copy_file(stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg/progressive.jpg",
                     t / "in/photo.jpg");
    round(t); // warm-up 1: populate lazy registries, caches, and CRT state
    round(t); // warm-up 2: settle into steady state
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtMemState before{}, after{}, diff{};
    _CrtMemCheckpoint(&before);
    for (int i = 0; i < 3; ++i)
        round(t);
    _CrtMemCheckpoint(&after);
    const auto leaked_blocks = static_cast<std::ptrdiff_t>(after.lCounts[_NORMAL_BLOCK]) -
                               static_cast<std::ptrdiff_t>(before.lCounts[_NORMAL_BLOCK]);
    const auto leaked_bytes = static_cast<std::ptrdiff_t>(after.lSizes[_NORMAL_BLOCK]) -
                              static_cast<std::ptrdiff_t>(before.lSizes[_NORMAL_BLOCK]);
    if ((leaked_blocks != 0 || leaked_bytes != 0) && _CrtMemDifference(&diff, &before, &after)) {
        _CrtMemDumpStatistics(&diff);
        _CrtMemDumpAllObjectsSince(&before);
    }
    RecordProperty("leaked_blocks", static_cast<int>(leaked_blocks));
    RecordProperty("leaked_bytes", static_cast<int>(leaked_bytes));
    // Refuse any positive leak (blocks or bytes); negative fluctuations from internal
    // cache trimming are tolerated while diagnostics above still log any non-zero delta (D-11).
    EXPECT_LE(leaked_blocks, 0) << "allocations left behind by 3 rounds of jobs";
    EXPECT_LE(leaked_bytes, 0);
}
