// Pre-execution analysis and estimation (Sections 8, 22): classification
// records, duplicate groups, exact and sampled estimates checked against
// real archives, profile comparison, and target feasibility.
#include "archive/reader.hpp"
#include "archive/writer.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "engine/analyze.hpp"
#include "engine/create.hpp"
#include "engine/inspect.hpp"
#include "engine/report_json.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>

using namespace packer;
using namespace packer::engine;
namespace stdfs = std::filesystem;

namespace {

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-an-" + std::to_string(rd()) + std::to_string(rd()));
        stdfs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(path_, ec);
    }
    stdfs::path operator/(const char* s) const { return path_ / s; }

private:
    stdfs::path path_;
};

void put(const stdfs::path& p, const Bytes& b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary)
        .write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes text(std::size_t n, unsigned seed = 1) {
    static const char* words[] = {"archive", "block",  "codec",    "data",  "entropy", "format",
                                  "header",  "index",  "lossless", "model", "packer",  "ratio",
                                  "stream",  "verify", "window",   "zstd"};
    std::mt19937 g(seed);
    Bytes b;
    b.reserve(n);
    while (b.size() < n) {
        const std::string_view w = words[g() % 16];
        b.insert(b.end(), w.begin(), w.end());
        b.push_back(g() % 9 == 0 ? '\n' : ' ');
    }
    b.resize(n);
    return b;
}

Bytes noise(std::size_t n, unsigned seed = 2) {
    std::mt19937 g(seed);
    Bytes b(n);
    for (auto& x : b)
        x = static_cast<std::uint8_t>(g());
    return b;
}

config::Profile builtin(std::string_view name) {
    return *config::find_builtin(name);
}

AnalysisReport analyze(const stdfs::path& in, std::vector<config::Profile> profiles,
                       std::uint64_t budget = 32ull << 20) {
    AnalyzeOptions o;
    o.inputs = {in};
    o.profiles = std::move(profiles);
    o.sample_budget = budget;
    Progress pr;
    auto r = analyze_inputs(o, pr);
    EXPECT_TRUE(r) << (r ? "" : r.error().message);
    return r ? std::move(*r) : AnalysisReport{};
}

std::uint64_t create_size(const stdfs::path& in, const stdfs::path& out, const config::Profile& p) {
    CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = p;
    o.overwrite = true;
    Progress pr;
    auto r = create_archive(o, pr);
    EXPECT_TRUE(r) << (r ? "" : r.error().message);
    return r ? r->archive_bytes : 0;
}

const FileRecord* record(const AnalysisReport& r, std::string_view suffix) {
    for (const auto& f : r.records)
        if (f.path.ends_with(suffix))
            return &f;
    return nullptr;
}

} // namespace

TEST(Analyze, ClassifiesFilesAndFindsPotentialDuplicates) {
    TempDir t;
    put(t / "in/notes.txt", text(20000));
    put(t / "in/a/small.dat", noise(5000, 7));
    put(t / "in/b/small-copy.dat", noise(5000, 7));
    put(t / "in/big1.bin", noise(300000, 9));
    put(t / "in/big2.bin", noise(300000, 9));
    put(t / "in/empty", {});
    const auto r = analyze(t / "in", {builtin("Quick")});
    EXPECT_EQ(r.files, 6u);
    EXPECT_EQ(r.records.size(), 6u);
    EXPECT_EQ(r.bytes, 20000u + 2 * 5000u + 2 * 300000u);
    ASSERT_NE(record(r, "notes.txt"), nullptr);
    EXPECT_EQ(record(r, "notes.txt")->classification.format, "text");
    EXPECT_EQ(record(r, "a/small.dat")->classification.compressibility, analysis::Compressibility::none);
    // Two groups: the large pair matched by size, head, and tail; the small pair by its whole content.
    ASSERT_EQ(r.duplicates.size(), 2u);
    EXPECT_EQ(r.duplicates[0].size, 300000u);
    EXPECT_FALSE(r.duplicates[0].exact);
    EXPECT_EQ(r.duplicates[1].size, 5000u);
    EXPECT_TRUE(r.duplicates[1].exact);
    EXPECT_EQ(r.duplicate_bytes, 305000u);
    std::uint64_t files = 0;
    for (const auto& b : r.size_distribution)
        files += b.files;
    EXPECT_EQ(files, 6u);
    EXPECT_EQ(r.size_distribution[0].files, 1u); // the empty file
    bool text_summary = false;
    for (const auto& f : r.formats)
        text_summary |= f.format == "text" && f.files == 1 && f.bytes == 20000;
    EXPECT_TRUE(text_summary);
}

// Text taken from file content is not always UTF-8: ZIP member names are
// often in a legacy code page (0x91 is a Windows-1252 quote). The JSON report
// of such a tree used to end in an internal error after the whole scan.
TEST(Analyze, ReportOfLegacyEncodedContentIsValidJson) {
    TempDir t;
    Bytes zip{'P', 'K', 3, 4, 20, 0, 0, 0, 0, 0};
    zip.resize(26, 0);
    const std::string name = "caf\x91.txt";
    zip.insert(zip.end(), {static_cast<std::uint8_t>(name.size()), 0, 0, 0});
    zip.insert(zip.end(), name.begin(), name.end());
    zip.insert(zip.end(), {'h', 'i'});
    put(t / "in/a.zip", zip);
    put(t / "in/a.mp4", Bytes{0, 0, 0, 16, 'f', 't', 'y', 'p', 'm', 0x91, 'x', 0xff, 0, 0, 0, 0});
    const auto r = analyze(t / "in", {builtin("Quick")});
    ASSERT_NE(record(r, "a.zip"), nullptr);
    EXPECT_NE(record(r, "a.zip")->classification.structure.find("first member 'caf\xef\xbf\xbd.txt'"),
              std::string::npos)
        << record(r, "a.zip")->classification.structure;
    ASSERT_NE(record(r, "a.mp4"), nullptr);
    EXPECT_EQ(record(r, "a.mp4")->classification.format, "mp4");
    std::string report;
    EXPECT_NO_THROW(report = analysis_report_json(r, true));
    EXPECT_NE(report.find("caf\xef\xbf\xbd.txt"), std::string::npos);
}

// Names that are not Unicode (an unpaired surrogate on Windows, Latin-1 bytes
// on POSIX) and an --exclude pattern that matches them appear in the report
// as display text.
TEST(Analyze, ReportOfNamesThatAreNotUnicodeIsValidJson) {
    TempDir t;
#if defined(__APPLE__)
    // APFS refuses to create non-UTF-8 filenames on disk (EILSEQ); test display-UTF-8
    // sanitization through an archive holding raw_bytes entries and an exclude pattern.
    const auto in = t / "in";
    put(in / "b.txt", text(5000, 3));
    const auto archive = t / "bad.pkra";
    {
        auto w = archive::ArchiveWriter::create(archive, {.overwrite = true});
        ASSERT_TRUE(w) << w.error().message;
        archive::StreamDesc st;
        st.size = 0;
        w->index().streams.push_back(st);
        archive::Entry e;
        e.name = "\xe9-a.txt";
        e.name_encoding = archive::NameEncoding::raw_bytes;
        e.type = archive::EntryType::file;
        e.stream = 0;
        e.digest = Blake3::hash({});
        w->index().entries.push_back(std::move(e));
        ASSERT_TRUE(w->finish());
    }
    auto reader = archive::ArchiveReader::open(archive);
    ASSERT_TRUE(reader) << reader.error().message;
    const ArchiveSummary s = summarize(*reader);
    std::string report;
    EXPECT_NO_THROW(report = summary_to_json(s));
    EXPECT_NE(report.find("\xef\xbf\xbd-a.txt"), std::string::npos);
#else
#if defined(_WIN32)
    const std::wstring bad(1, static_cast<wchar_t>(0xD800));
    const std::string bad_pattern = "\xed\xa0\x80x*";
#else
    const std::string bad = "\xe9";
    const std::string bad_pattern = "\xe9x*";
#endif
    const auto in = t / "in";
    const Bytes same = text(5000, 3);
    put(in / (bad + stdfs::path::string_type{'-', 'a', '.', 't', 'x', 't'}), same);
    put(in / "b.txt", same);
    put(in / (bad + stdfs::path::string_type{'x', '.', 't', 'x', 't'}), text(100, 4));
    AnalyzeOptions o;
    o.inputs = {in};
    o.profiles = {builtin("Quick")};
    o.scan.exclude = {bad_pattern};
    Progress pr;
    auto r = analyze_inputs(o, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->files, 2u);
    ASSERT_EQ(r->duplicates.size(), 1u);
    ASSERT_EQ(r->excluded.size(), 1u);
    std::string report;
    EXPECT_NO_THROW(report = analysis_report_json(*r, true));
    EXPECT_NE(report.find("\xef\xbf\xbd-a.txt"), std::string::npos);
    EXPECT_NE(report.find("excluded by the pattern '\xef\xbf\xbd"), std::string::npos);

    // `inspect --json` of an archive with such a name.
    const auto archive = t / "out" / (bad + stdfs::path::string_type{'.', 'p', 'k', 'r', 'a'});
    stdfs::create_directories(archive.parent_path());
    ASSERT_GT(create_size(in / "b.txt", archive, builtin("Quick")), 0u);
    auto reader = archive::ArchiveReader::open(archive);
    ASSERT_TRUE(reader) << reader.error().message;
    const ArchiveSummary s = summarize(*reader);
    EXPECT_TRUE(s.path.ends_with("\xef\xbf\xbd.pkra")) << s.path;
    EXPECT_NO_THROW(report = summary_to_json(s));
#endif
}

TEST(Analyze, FullyCompressedInputsGiveAnExactEstimate) {
    TempDir t;
    put(t / "in/t1.txt", text(400000, 1));
    put(t / "in/t2.txt", text(300000, 2));
    put(t / "in/r.bin", noise(200000, 3));
    put(t / "in/d/t3.cpp", text(50000, 4));
    for (const char* name : {"Quick", "Balanced"}) {
        const auto p = builtin(name);
        const auto r = analyze(t / "in", {p});
        ASSERT_EQ(r.estimates.size(), 1u);
        const auto& e = r.estimates[0];
        EXPECT_EQ(e.confidence, "high") << name;
        for (const auto& l : e.lanes)
            EXPECT_TRUE(l.exact) << name << " " << l.lane;
        EXPECT_EQ(e.sampled_bytes, e.input_bytes);
        const std::uint64_t actual = create_size(t / "in", t / "a.pkra", p);
        EXPECT_LE(e.size_low, actual) << name;
        EXPECT_GE(e.size_high, actual) << name;
        // Blocks are exact; only the compressed index is modeled.
        EXPECT_LT(std::abs(static_cast<double>(e.size_expected) - static_cast<double>(actual)), 512.0)
            << name;
        EXPECT_GT(e.compress_seconds, 0.0);
        EXPECT_GT(e.extract_seconds, 0.0);
        EXPECT_GE(e.temp_storage, e.size_high);
        EXPECT_GT(e.peak_memory, 0u);
    }
}

TEST(Analyze, SampledEstimateRangeContainsTheActualArchive) {
    TempDir t;
    // 28 MiB against a 4 MiB budget: well under half is compressed.
    for (unsigned i = 0; i < 24; ++i) {
        const std::string n = "in/t" + std::to_string(i) + ".txt";
        put(t / n.c_str(), text(1u << 20, 10 + i));
    }
    for (unsigned i = 0; i < 4; ++i) {
        const std::string n = "in/r" + std::to_string(i) + ".bin";
        put(t / n.c_str(), noise(1u << 20, 50 + i));
    }
    auto p = builtin("Balanced");
    p.solid.block_mib = 1; // real-size sample blocks
    const auto r = analyze(t / "in", {p}, 4ull << 20);
    ASSERT_EQ(r.estimates.size(), 1u);
    const auto& e = r.estimates[0];
    EXPECT_LT(e.sampled_bytes, e.input_bytes);
    EXPECT_NE(e.confidence, "high");
    bool sampled = false;
    for (const auto& l : e.lanes)
        sampled |= l.measured && !l.exact && l.samples >= 2;
    EXPECT_TRUE(sampled);
    const std::uint64_t actual = create_size(t / "in", t / "a.pkra", p);
    EXPECT_LE(e.size_low, actual);
    EXPECT_GE(e.size_high, actual);
    EXPECT_LT(e.size_low, e.size_high);
}

TEST(Analyze, ComparesProfilesAndJudgesTargetFeasibility) {
    TempDir t;
    put(t / "in/a.txt", text(600000));
    auto unlikely = builtin("Quick");
    unlikely.name = "tight";
    unlikely.optimization.target_archive_ratio = 0.001;
    auto likely = builtin("Balanced");
    likely.name = "loose";
    likely.optimization.target_archive_ratio = 0.99;
    likely.optimization.target_is_best_effort = false;
    const auto r = analyze(t / "in", {unlikely, likely});
    ASSERT_EQ(r.estimates.size(), 2u);
    EXPECT_EQ(r.estimates[0].profile, "tight");
    EXPECT_EQ(r.estimates[1].profile, "loose");
    ASSERT_TRUE(r.estimates[0].target);
    EXPECT_TRUE(r.estimates[0].target->starts_with("unlikely")) << *r.estimates[0].target;
    ASSERT_TRUE(r.estimates[1].target);
    EXPECT_TRUE(r.estimates[1].target->starts_with("likely")) << *r.estimates[1].target;
    EXPECT_NE(r.estimates[1].target->find("create fails"), std::string::npos);
    // The heavier profile is estimated smaller on text.
    EXPECT_LT(r.estimates[1].size_expected, r.estimates[0].size_expected);
    EXPECT_NE(r.estimates[0].codecs, r.estimates[1].codecs);
}

TEST(Analyze, ZeroSampleBudgetUsesHeuristicsWithLowConfidence) {
    TempDir t;
    put(t / "in/a.txt", text(200000));
    put(t / "in/b.bin", noise(100000));
    const auto r = analyze(t / "in", {builtin("Balanced")}, 0);
    ASSERT_EQ(r.estimates.size(), 1u);
    const auto& e = r.estimates[0];
    EXPECT_EQ(e.confidence, "low");
    EXPECT_EQ(e.sampled_bytes, 0u);
    for (const auto& l : e.lanes)
        EXPECT_FALSE(l.measured);
    EXPECT_LT(e.size_low, e.size_expected);
    EXPECT_LT(e.size_expected, e.size_high);
    EXPECT_NE(e.basis.find("heuristic"), std::string::npos);
}

TEST(Analyze, FormatRulesRouteLanesAsCreateDoes) {
    TempDir t;
    put(t / "in/a.txt", text(200000));
    put(t / "in/b.log", text(200000, 5));
    auto p = builtin("Balanced");
    p.format_rules.push_back({"*.log", "store"});
    const auto r = analyze(t / "in", {p});
    ASSERT_EQ(r.estimates.size(), 1u);
    const LaneEstimate* rule = nullptr;
    for (const auto& l : r.estimates[0].lanes)
        if (l.lane.starts_with("rule 1 "))
            rule = &l;
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->bytes, 200000u);
    EXPECT_GE(rule->ratio, 1.0);
    const std::uint64_t actual = create_size(t / "in", t / "a.pkra", p);
    EXPECT_LE(r.estimates[0].size_low, actual);
    EXPECT_GE(r.estimates[0].size_high, actual);
}

TEST(Analyze, HardLinksAreCountedOnce) {
    TempDir t;
    put(t / "in/a.txt", text(100000));
    std::error_code ec;
    stdfs::create_hard_link(t / "in/a.txt", t / "in/b.txt", ec);
    if (ec)
        GTEST_SKIP() << "hard links unsupported here: " << ec.message();
    const auto r = analyze(t / "in", {builtin("Quick")});
    EXPECT_EQ(r.hardlinks, 1u);
    EXPECT_EQ(r.bytes, 100000u);
    EXPECT_TRUE(r.duplicates.empty());
    EXPECT_EQ(r.estimates[0].input_bytes, 100000u);
}

TEST(Analyze, RejectsInvalidProfilesAndMissingInputs) {
    TempDir t;
    put(t / "in/a.txt", text(1000));
    AnalyzeOptions o;
    o.inputs = {t / "in"};
    Progress pr;
    EXPECT_FALSE(analyze_inputs(o, pr)); // no profile
    auto bad = builtin("Balanced");
    bad.solid.block_mib = 0;
    o.profiles = {bad};
    auto r = analyze_inputs(o, pr);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::invalid_argument);
    o.profiles = {builtin("Quick")};
    o.inputs = {t / "missing"};
    EXPECT_FALSE(analyze_inputs(o, pr));
}
