// Integrated benchmarking (Sections 15.11, 23): candidate construction, real
// archive/extract/compare runs with repeated-run statistics, environment
// records, exports, and failure handling.
#include "config/profile.hpp"
#include "engine/bench.hpp"
#include "engine/report_json.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <random>
#include <set>

using namespace packer;
using namespace packer::engine;
namespace stdfs = std::filesystem;

namespace {

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() /
                ("packer-bench-test-" + std::to_string(rd()) + std::to_string(rd()));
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

void put(const stdfs::path& p, const std::string& s) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(s.data(), static_cast<std::streamsize>(s.size()));
}

std::string words(std::size_t n, unsigned seed) {
    static const char* w[] = {"archive", "block", "codec", "data", "entropy", "format", "header", "index"};
    std::mt19937 g(seed);
    std::string s;
    while (s.size() < n)
        s += std::string(w[g() % 8]) + (g() % 7 ? " " : "\n");
    s.resize(n);
    return s;
}

std::string noise(std::size_t n) {
    std::mt19937 g(5);
    std::string s(n, '\0');
    for (auto& c : s)
        c = static_cast<char>(g());
    return s;
}

config::Profile builtin(std::string_view name) {
    return *config::find_builtin(name);
}

const BenchCandidate* by_label(const std::vector<BenchCandidate>& v, std::string_view label) {
    for (const auto& c : v)
        if (c.label == label)
            return &c;
    return nullptr;
}

} // namespace

TEST(Bench, CandidatesFromSpecsProfilesAndAblation) {
    const auto base = builtin("Balanced");
    auto z = codec_candidate(base, "zstd:level=19");
    ASSERT_TRUE(z) << z.error().message;
    EXPECT_EQ(z->label, "zstd level=19");
    EXPECT_EQ(z->kind, BenchKind::codec);
    EXPECT_TRUE(config::method_enabled(z->profile, "zstd"));
    EXPECT_FALSE(config::method_enabled(z->profile, "lzma2"));
    EXPECT_EQ(z->profile.codecs.at("zstd").params.at("level"), 19);
    // Identical blocks for every codec: no transforms, deduplication, dictionaries.
    EXPECT_EQ(z->profile.resources.max_nesting_depth, 0u);
    EXPECT_FALSE(z->profile.deduplication.enabled);
    EXPECT_FALSE(z->profile.dictionaries.enabled);
    EXPECT_EQ(z->profile.solid, base.solid);

    // Rules choosing a method are dropped; inclusion and solid-group rules stay.
    auto ruled = base;
    ruled.format_rules = {
        {"*.txt", "codec:lzma2"}, {"dir:tmp", "exclude"}, {"*.c", "solid:sources"}, {"*.bin", "store"}};
    auto zr = codec_candidate(ruled, "zstd");
    ASSERT_TRUE(zr) << zr.error().message;
    ASSERT_EQ(zr->profile.format_rules.size(), 2u);
    EXPECT_EQ(zr->profile.format_rules[0].action, "exclude");
    EXPECT_EQ(zr->profile.format_rules[1].action, "solid:sources");

    auto msg = [&](std::string_view spec) {
        auto c = codec_candidate(base, spec);
        return c ? std::string("accepted") : c.error().message;
    };
    EXPECT_EQ(msg("zstd:levl=3"), "codec 'zstd' has no parameter 'levl'");
    EXPECT_EQ(msg("zstd:level=x"), "'zstd:level=x': 'level' needs an integer");
    EXPECT_EQ(msg("zstd:level"), "'zstd:level': parameters are written name=value");
    EXPECT_NE(msg("zstd:level=99").find("zstd level=99: codecs.zstd"), std::string::npos)
        << msg("zstd:level=99");
    EXPECT_EQ(msg("nope"), "unknown codec 'nope'");

    std::vector<std::string> skipped;
    const auto all = default_codec_candidates(base, skipped);
    ASSERT_NE(by_label(all, "store"), nullptr);
    ASSERT_NE(by_label(all, "zstd"), nullptr);
    std::set<std::string> labels;
    for (const auto& c : all) {
        EXPECT_EQ(c.kind, BenchKind::codec);
        EXPECT_TRUE(labels.insert(c.label).second) << c.label;
    }

    skipped.clear();
    const std::vector<std::string> features = {"deduplication", "deltas", "solid"};
    auto ab = ablation_candidates(base, features, skipped);
    ASSERT_TRUE(ab) << ab.error().message;
    ASSERT_EQ(ab->size(), 3u);
    EXPECT_EQ((*ab)[0].label, "Balanced (reference)");
    EXPECT_EQ((*ab)[0].profile, base);
    EXPECT_EQ((*ab)[1].label, "Balanced without deduplication");
    EXPECT_FALSE((*ab)[1].profile.deduplication.enabled);
    EXPECT_EQ((*ab)[1].profile.solid, base.solid);
    EXPECT_EQ((*ab)[2].label, "Balanced without solid blocks (1 MiB blocks)");
    EXPECT_FALSE((*ab)[2].profile.solid.enabled);
    EXPECT_EQ((*ab)[2].profile.deduplication, base.deduplication);
    ASSERT_EQ(skipped.size(), 1u);
    EXPECT_EQ(skipped[0], "delta coding: already off in Balanced");
    const std::vector<std::string> bad = {"colour"};
    auto e = ablation_candidates(base, bad, skipped);
    ASSERT_FALSE(e);
    EXPECT_EQ(e.error().message, "unknown feature 'colour' (features: deduplication, dictionaries, deltas, "
                                 "filters, transforms, solid)");

    const auto pc = profile_candidate(builtin("Maximum"));
    EXPECT_EQ(pc.label, "profile Maximum");
    EXPECT_EQ(pc.kind, BenchKind::profile);
}

TEST(Bench, MeasuresRoundTripsAndAggregatesRepeatedRuns) {
    TempDir t;
    const std::string a = words(200000, 1), b = noise(60000), c = words(30000, 2);
    put(t / "data/a.txt", a);
    put(t / "data/b.bin", b);
    put(t / "data/sub/c.txt", c);
    const std::uint64_t total = a.size() + b.size() + c.size();
    stdfs::create_directories(t / "work");

    const auto base = builtin("Balanced");
    BenchOptions o;
    o.inputs = {t / "data"};
    o.candidates = {*codec_candidate(base, "store"), *codec_candidate(base, "zstd"), profile_candidate(base)};
    o.repetitions = 2;
    o.work_dir = t / "work";
    o.deterministic = true; // sizes repeat exactly
    Progress progress;
    auto r = run_benchmark(o, progress);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(stdfs::is_empty(t / "work")); // archives and extractions are removed
    EXPECT_EQ(progress.done_bytes.load(), progress.total_bytes.load());
    EXPECT_EQ(progress.done_bytes.load(), total * 2 * 2 * 3);
    EXPECT_EQ(progress.done_items.load(), 3u);
    EXPECT_EQ(r->repetitions, 2u);
    EXPECT_EQ(r->input_bytes, total);
    EXPECT_EQ(r->files, 3u);
    EXPECT_GE(r->environment.system.logical_processors, 1u);
    EXPECT_FALSE(r->environment.system.os.empty());
    EXPECT_NE(r->environment.build.find("C++"), std::string::npos);
    EXPECT_TRUE(std::any_of(r->environment.libraries.begin(), r->environment.libraries.end(),
                            [](const std::string& s) { return s.starts_with("zstd: "); }));

    ASSERT_EQ(r->results.size(), 3u);
    for (const auto& x : r->results) {
        SCOPED_TRACE(x.label);
        EXPECT_TRUE(x.error.empty()) << x.error;
        EXPECT_TRUE(x.round_trip_ok) << x.round_trip_note;
        EXPECT_TRUE(x.ok());
        ASSERT_EQ(x.runs.size(), 2u);
        EXPECT_EQ(x.compared_files, 3u);
        EXPECT_EQ(x.compared_bytes, total);
        EXPECT_EQ(x.input_bytes, total);
        EXPECT_EQ(x.payload_bytes + x.overhead_bytes, x.runs[0].archive_bytes);
        EXPECT_GT(x.overhead_bytes, 0u);
        EXPECT_LE(x.archive_bytes.min, x.archive_bytes.mean);
        EXPECT_LE(x.archive_bytes.mean, x.archive_bytes.max);
        EXPECT_GT(x.compress_seconds.mean, 0.0);
        EXPECT_GT(x.extract_seconds.mean, 0.0);
        EXPECT_LE(x.compress_seconds.min, x.compress_seconds.max);
        EXPECT_DOUBLE_EQ(x.ratio, x.archive_bytes.mean / static_cast<double>(total));
        EXPECT_GT(x.compress_mib_s, 0.0);
        EXPECT_FALSE(x.methods.empty());
        const auto settings = nlohmann::json::parse(x.settings_json);
        EXPECT_TRUE(settings.contains("codecs"));
    }
    const auto& store = r->results[0];
    const auto& zstd = r->results[1];
    EXPECT_EQ(store.label, "store");
    EXPECT_GT(store.ratio, 1.0); // stored data plus the archive's own overhead
    EXPECT_LT(zstd.ratio, store.ratio);
    EXPECT_EQ(store.archive_bytes.min, store.archive_bytes.max);
    EXPECT_EQ(zstd.archive_bytes.min, zstd.archive_bytes.max);
    EXPECT_EQ(r->results[2].label, "profile Balanced");

    const std::string csv = bench_report_csv(*r);
    EXPECT_TRUE(csv.starts_with("candidate,kind,input_bytes,archive_bytes,ratio,"));
    EXPECT_EQ(std::count(csv.begin(), csv.end(), '\n'), 4);
    EXPECT_NE(csv.find("\n\"zstd\",codec," + std::to_string(total) + ","), std::string::npos);
    EXPECT_NE(csv.find(",2,verified,\"\"\n"), std::string::npos);

    const auto j = nlohmann::json::parse(bench_report_json(*r, true));
    EXPECT_EQ(j.at("repetitions"), 2);
    ASSERT_EQ(j.at("results").size(), 3u);
    EXPECT_EQ(j.at("results")[1].at("candidate"), "zstd");
    EXPECT_EQ(j.at("results")[1].at("runs").size(), 2u);
    EXPECT_TRUE(j.at("results")[1].at("round_trip_ok").get<bool>());
    EXPECT_TRUE(j.at("results")[1].contains("settings"));
    EXPECT_FALSE(nlohmann::json::parse(bench_report_json(*r, false)).at("results")[1].contains("settings"));
    EXPECT_GE(j.at("environment").at("logical_processors").get<unsigned>(), 1u);
}

// The byte-for-byte comparison behind the round-trip status.
TEST(Bench, ExtractionComparisonFindsChangedMissingAndExtraFiles) {
    TempDir t;
    put(t / "in/dir/a.txt", "alpha");
    put(t / "in/dir/sub/b.txt", "bravo");
    put(t / "in/single.bin", "charlie");
    put(t / "out/dir/a.txt", "alpha");
    put(t / "out/dir/sub/b.txt", "bravo");
    put(t / "out/single.bin", "charlie");
    const std::vector<stdfs::path> inputs = {t / "in/dir", t / "in/single.bin"};
    auto c = compare_extraction(inputs, t / "out", 3);
    EXPECT_EQ(c.problem, "");
    EXPECT_EQ(c.files, 3u);
    EXPECT_EQ(c.bytes, 17u);
    EXPECT_EQ(compare_extraction(inputs, t / "out", 4).problem, "3 files extracted, 4 archived");

    put(t / "out/dir/sub/b.txt", "bravO"); // same size, one byte changed
    EXPECT_EQ(compare_extraction(inputs, t / "out", 3).problem, "'dir/sub/b.txt' differs from the input");
    put(t / "out/dir/sub/b.txt", "bravo!"); // longer
    EXPECT_EQ(compare_extraction(inputs, t / "out", 3).problem, "'dir/sub/b.txt' differs from the input");
    put(t / "out/dir/sub/b.txt", "bravo");
    put(t / "out/dir/extra.txt", "x"); // not in the inputs
    EXPECT_EQ(compare_extraction(inputs, t / "out", 3).problem, "'dir/extra.txt' differs from the input");
    stdfs::remove(t / "out/dir/extra.txt");
    stdfs::remove(t / "out/single.bin");
    EXPECT_EQ(compare_extraction(inputs, t / "out", 3).problem, "'single.bin' differs from the input");
}

TEST(Bench, FailingCandidatesAreReportedAndInvalidOptionsRejected) {
    TempDir t;
    put(t / "data/a.txt", words(5000, 3));
    const auto base = builtin("Balanced");
    BenchOptions o;
    o.inputs = {t / "data"};
    o.repetitions = 1;
    o.work_dir = t / "work";
    stdfs::create_directories(o.work_dir);
    // A candidate creation refuses (an out-of-range level) is reported, and
    // the next candidate still runs.
    BenchCandidate broken = *codec_candidate(base, "zstd");
    broken.label = "zstd broken";
    broken.profile.codecs["zstd"].params["level"] = 99;
    o.candidates = {broken, *codec_candidate(base, "zstd")};
    Progress progress;
    auto r = run_benchmark(o, progress);
    ASSERT_TRUE(r) << r.error().message;
    ASSERT_EQ(r->results.size(), 2u);
    EXPECT_FALSE(r->results[0].error.empty());
    EXPECT_FALSE(r->results[0].ok());
    EXPECT_TRUE(r->results[0].runs.empty());
    EXPECT_TRUE(r->results[1].ok()) << r->results[1].error << r->results[1].round_trip_note;
    EXPECT_EQ(progress.done_bytes.load(), progress.total_bytes.load());
    EXPECT_NE(bench_report_csv(*r).find(",0,not run,"), std::string::npos);

    auto code = [&](BenchOptions x) {
        Progress p;
        auto res = run_benchmark(x, p);
        return res ? std::string("ran") : res.error().message;
    };
    BenchOptions x = o;
    x.inputs.clear();
    EXPECT_EQ(code(x), "no inputs to benchmark");
    x = o;
    x.candidates.clear();
    EXPECT_EQ(code(x), "no candidates to compare");
    x = o;
    x.repetitions = 0;
    EXPECT_EQ(code(x), "repetitions must be between 1 and 20");
    x = o;
    x.candidates = {o.candidates[1], o.candidates[1]};
    EXPECT_EQ(code(x), "the candidate 'zstd' is listed twice");

    std::stop_source stop;
    stop.request_stop();
    Progress p;
    auto cancelled = run_benchmark(o, p, stop.get_token());
    ASSERT_FALSE(cancelled);
    EXPECT_EQ(cancelled.error().code, ErrorCode::cancelled);
    EXPECT_TRUE(stdfs::is_empty(o.work_dir));
}

TEST(Bench, AblationDeterministicSizesRepeatAndDedupShrinksDuplicateInput) {
    TempDir t;
    // Duplicate incompressible blobs: deduplication stores the 64 KiB payload
    // once instead of twice, so reference is strictly smaller by ~64 KiB.
    const std::string blob = noise(65536);
    put(t / "data/copy1.bin", blob);
    put(t / "data/copy2.bin", blob);
    stdfs::create_directories(t / "work");

    const auto base = builtin("Balanced");
    std::vector<std::string> skipped;
    const std::vector<std::string> features = {"deduplication", "deltas"};
    auto cands = ablation_candidates(base, features, skipped);
    ASSERT_TRUE(cands) << cands.error().message;
    ASSERT_EQ(cands->size(), 2u);

    BenchOptions o;
    o.inputs = {t / "data"};
    o.candidates = std::move(*cands);
    o.repetitions = 3;
    o.work_dir = t / "work";
    o.deterministic = true;
    Progress progress;
    auto r = run_benchmark(o, progress);
    ASSERT_TRUE(r) << r.error().message;
    ASSERT_EQ(r->results.size(), 2u);
    const auto& ref = r->results[0];
    const auto& nodedup = r->results[1];
    EXPECT_EQ(ref.label, "Balanced (reference)");
    EXPECT_EQ(nodedup.label, "Balanced without deduplication");
    EXPECT_TRUE(ref.ok());
    EXPECT_TRUE(nodedup.ok());
    EXPECT_EQ(ref.archive_bytes.min, ref.archive_bytes.max);
    EXPECT_EQ(nodedup.archive_bytes.min, nodedup.archive_bytes.max);
    EXPECT_LT(ref.archive_bytes.mean + 32768.0, nodedup.archive_bytes.mean);
}
