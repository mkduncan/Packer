// Adaptive optimizer: selection by objective, hard limits,
// format rules, content lanes, deadlines, targets, and the bounded worst case.
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/create_internal.hpp"
#include "engine/extract.hpp"
#include "engine/optimizer.hpp"
#include "engine/policy.hpp"
#include "engine/report_json.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <random>
#include <set>

using namespace packer;
using namespace packer::engine;
namespace stdfs = std::filesystem;

namespace {

using packer::testsupport::TempDir;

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

// An 8-bit RGB PNG of noise, its rows unfiltered and deflated by zlib.
Bytes noise_png(std::uint32_t w, std::uint32_t h, unsigned seed) {
    const Bytes px = noise(static_cast<std::size_t>(w) * 3 * h, seed);
    Bytes rows;
    for (std::uint32_t y = 0; y < h; ++y) {
        rows.push_back(0);
        rows.insert(rows.end(), px.begin() + y * w * 3, px.begin() + (y + 1) * w * 3);
    }
    Bytes out{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    auto chunk = [&](const char* type, const Bytes& body) {
        testdata::be32(out, static_cast<std::uint32_t>(body.size()));
        Bytes t(type, type + 4);
        t.insert(t.end(), body.begin(), body.end());
        out.insert(out.end(), t.begin(), t.end());
        testdata::be32(out, testdata::crc(t));
    };
    Bytes ihdr;
    testdata::be32(ihdr, w);
    testdata::be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk("IHDR", ihdr);
    chunk("IDAT", testdata::zlib_stream(rows));
    chunk("IEND", {});
    return out;
}

// A 16-bit stereo PCM WAVE file of noise.
Bytes noise_wav(std::uint32_t frames, unsigned seed) {
    Bytes out{'R', 'I', 'F', 'F'};
    testdata::le32(out, 36 + frames * 4);
    out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    testdata::le32(out, 16);
    testdata::le16(out, 1);
    testdata::le16(out, 2);
    testdata::le32(out, 44100);
    testdata::le32(out, 44100 * 4);
    testdata::le16(out, 4);
    testdata::le16(out, 16);
    out.insert(out.end(), {'d', 'a', 't', 'a'});
    testdata::le32(out, frames * 4);
    const Bytes s = noise(static_cast<std::size_t>(frames) * 4, seed);
    out.insert(out.end(), s.begin(), s.end());
    return out;
}

config::Profile builtin(std::string_view name) {
    return *config::find_builtin(name);
}

OptimizerConfig cfg_for(const config::Profile& p, bool deterministic = true) {
    return make_optimizer_config(p, deterministic, std::chrono::steady_clock::now());
}

BlockHint lane(std::string_view l) {
    BlockHint h;
    h.lane = std::string(l);
    return h;
}

const CandidateResult* selected(const BlockDecision& d) {
    for (const auto& c : d.candidates)
        if (c.stage == "selected")
            return &c;
    return nullptr;
}

Result<CreateReport> create(const config::Profile& p, const std::vector<stdfs::path>& in,
                            const stdfs::path& out, unsigned threads = 0, bool deterministic = false) {
    CreateOptions o;
    o.inputs = in;
    o.output = out;
    o.profile = p;
    o.threads = threads;
    o.deterministic = deterministic;
    Progress pr;
    return create_archive(o, pr);
}

} // namespace

TEST(Optimizer, ObjectiveDrivesTheChoice) {
    const Bytes raw = text(512u << 10);
    config::Profile p = builtin("Quick");
    auto quick = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(quick) << quick.error().message;
    EXPECT_TRUE(quick->decision.chosen.starts_with("zstd")) << quick->decision.chosen;
    p.codecs["lz4"].enabled = true;
    quick = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(quick) << quick.error().message;
    EXPECT_TRUE(quick->decision.chosen.starts_with("lz4")) << quick->decision.chosen;

    p = builtin("Maximum");
    auto max = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(max) << max.error().message;
    const BlockDecision& d = max->decision;
    EXPECT_FALSE(d.chosen.starts_with("lz4"));
    EXPECT_FALSE(d.reason.empty());
    // minimize_archive_size: the selected candidate has the smallest measured stored cost.
    const auto* s = selected(d);
    ASSERT_NE(s, nullptr);
    for (const auto& c : d.candidates)
        if (c.measured) {
            EXPECT_LE(s->stored_cost, c.stored_cost) << c.method;
        }
    EXPECT_EQ(s->stored_cost, max->block.payload.size() + block_overhead(max->block.stages, raw.size(),
                                                                         max->block.payload.size(),
                                                                         max->block.decode_memory));
    EXPECT_LT(max->block.payload.size(), quick->block.payload.size());
}

TEST(Optimizer, IncompressibleBlocksAreStoredAfterTheProbe) {
    auto r = optimize_block(noise(2u << 20), lane("binary"), cfg_for(builtin("Balanced")), {});
    ASSERT_TRUE(r);
    EXPECT_TRUE(r->stored_raw);
    EXPECT_NE(r->decision.reason.find("incompressible"), std::string::npos) << r->decision.reason;
}

// A codec is chosen only when its whole stored cost (payload, block header,
// and descriptors with its parameters) is below storing the block raw, so a
// block never costs more than its raw size plus the store overhead.
TEST(Optimizer, CodecIsChosenOnlyWhenItsStoredCostBeatsStoringRaw) {
    const config::Profile p = builtin("Maximum");
    BlockHint forced = lane("binary");
    forced.force_store = true;
    forced.rule = "test";
    int compressed = 0;
    for (std::size_t n = 16; n <= 400; n += 3) {
        Bytes raw = noise(n, static_cast<unsigned>(n));
        std::fill_n(raw.begin(), std::min<std::size_t>(n / 4, 24), std::uint8_t{0});
        auto st = optimize_block(raw, forced, cfg_for(p), {});
        auto r = optimize_block(raw, lane("binary"), cfg_for(p), {});
        ASSERT_TRUE(st && r);
        const std::uint64_t raw_cost = st->decision.stored_cost;
        EXPECT_LE(r->decision.stored_cost, raw_cost) << n << ": " << r->decision.chosen;
        if (!r->stored_raw) {
            ++compressed;
            EXPECT_LT(r->decision.stored_cost, raw_cost) << n << ": " << r->decision.chosen;
        }
    }
    EXPECT_GT(compressed, 0); // the zero run makes some blocks compressible
}

TEST(Optimizer, DecoderMemoryLimitFiltersCandidates) {
    config::Profile p = builtin("Balanced");
    p.resources.max_decode_memory_mib = 8;
    const Bytes raw = text(4u << 20);
    auto r = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_LE(r->block.decode_memory, 8u << 20);
    bool lzma_filtered = false;
    for (const auto& c : r->decision.candidates)
        if (c.method.starts_with("lzma2") && c.stage == "filtered" &&
            c.note.find("decoder memory") != std::string::npos)
            lzma_filtered = true;
    EXPECT_TRUE(lzma_filtered);
}

TEST(Optimizer, DictionaryLimitAdjustsParameters) {
    config::Profile p = builtin("Balanced");
    p.resources.max_dictionary_mib = 1;
    const Bytes raw = text(4u << 20);
    auto r = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(r) << r.error().message;
    const auto& reg = Registry::instance();
    const auto& st = r->block.stages.back();
    const MethodEntry* e = reg.find(st.method.id);
    ASSERT_TRUE(e && e->block);
    auto params = parse_params(e->info, st.params);
    ASSERT_TRUE(params);
    EXPECT_LE(e->block->dictionary_size(*params, raw.size()), 1u << 20) << r->decision.chosen;
    bool limited = false;
    for (const auto& c : r->decision.candidates)
        limited |= c.note.find("dictionary limited") != std::string::npos;
    EXPECT_TRUE(limited);
}

// A document that inflates a lot is read one block at a time: a method whose
// decoder needs many times the block is left out, unless it is the only one.
TEST(Optimizer, BulkBlocksBoundTheDecoderMemory) {
    const Bytes raw = text(3u << 20);
    auto bsc_was_too_large = [](const BlockDecision& d) {
        return std::any_of(d.candidates.begin(), d.candidates.end(), [](const CandidateResult& c) {
            return c.method.starts_with("bsc") && c.note.find("decoder memory") != std::string::npos;
        });
    };
    OptimizerConfig cfg = cfg_for(builtin("Maximum"));
    BlockHint hint = lane("text");
    auto r = optimize_block(raw, hint, cfg, {});
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_FALSE(bsc_was_too_large(r->decision));

    hint.max_block = raw.size();
    r = optimize_block(raw, hint, cfg, {});
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(bsc_was_too_large(r->decision));
    EXPECT_FALSE(r->stored_raw);
    EXPECT_LE(r->block.decode_memory, 4 * raw.size());

    std::erase_if(cfg.candidates, [](const auto& c) { return c.method->info.key != "bsc"; });
    ASSERT_EQ(cfg.candidates.size(), 1u);
    r = optimize_block(raw, hint, cfg, {});
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->decision.chosen.starts_with("bsc")) << r->decision.chosen;
}

TEST(Optimizer, MinimumSavingsStoresMarginalBlocks) {
    config::Profile p = builtin("Balanced");
    p.optimization.min_savings_percent = 95; // text compresses well, but not by 95%
    auto r = optimize_block(text(256u << 10), lane("text"), cfg_for(p), {});
    ASSERT_TRUE(r);
    EXPECT_TRUE(r->stored_raw);
    EXPECT_NE(r->decision.reason.find("below the required 95%"), std::string::npos) << r->decision.reason;
}

TEST(Optimizer, ExplorationTriesParameterVariants) {
    config::Profile p = builtin("Extreme");
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "zstd");
    p.codecs["zstd"].params["level"] = 12;
    auto r = optimize_block(text(256u << 10), lane("text"), cfg_for(p), {});
    ASSERT_TRUE(r) << r.error().message;
    std::size_t explored = 0;
    for (const auto& c : r->decision.candidates)
        explored += c.note.find("explored variant") != std::string::npos;
    EXPECT_EQ(explored, 2u); // depth 3: midpoint and maximum level
}

TEST(Optimizer, ExplorationTriesTheCodecsOtherEncoder) {
    // From depth 2 on, the same stream format is also written by the other
    // encoder the codec offers (D-0066). Maximum names that one, and has no
    // other to try (D-0113).
    config::Profile p = builtin("Maximum");
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "lzma2");
    const auto one = optimize_block(text(256u << 10), lane("text"), cfg_for(p), {});
    ASSERT_TRUE(one) << one.error().message;
    ASSERT_EQ(one->decision.candidates.size(), 1u);
    EXPECT_EQ(one->decision.chosen, "lzma2(preset=9,extreme=1,dict_log=0,encoder=1)");
    p.codecs["lzma2"].params = {{"preset", 9}};
    auto r = optimize_block(text(256u << 10), lane("text"), cfg_for(p), {});
    ASSERT_TRUE(r) << r.error().message;
    const CandidateResult* alt = nullptr;
    for (const auto& c : r->decision.candidates)
        if (c.note.find("alternative to lzma2(preset=9,extreme=0,dict_log=0,encoder=0)") != std::string::npos)
            alt = &c;
    ASSERT_NE(alt, nullptr);
    EXPECT_EQ(alt->method, "lzma2(preset=9,extreme=1,dict_log=0,encoder=1)");
    EXPECT_GT(alt->sample_out, 0u);
}

TEST(Optimizer, CandidateDeadlineStopsLowPriorityTrials) {
    config::Profile p = builtin("Maximum");
    p.optimization.candidate_deadline_ms = 1;
    // Inject a deterministic clock so the deadline always fires right after
    // the first candidate trial, independent of CPU speed.
    OptimizerConfig cfg = cfg_for(p, /*deterministic=*/false);
    const auto base = std::chrono::steady_clock::time_point{std::chrono::seconds(100)};
    std::atomic<int> ticks{0};
    cfg.clock = [base, &ticks]() {
        // Call 0 sets t0; call 1 checks pre-sampling deadline; call 2+ jumps past 1 ms.
        const int n = ticks.fetch_add(1, std::memory_order_relaxed);
        return n < 2 ? base : base + std::chrono::milliseconds(10);
    };
    auto r = optimize_block(text(3u << 20), lane("text"), cfg, {});
    ASSERT_TRUE(r) << r.error().message;
    std::size_t skipped = 0;
    for (const auto& c : r->decision.candidates)
        skipped += c.note.find("not sampled: deadline") != std::string::npos;
    EXPECT_GE(skipped, 1u);
    EXPECT_FALSE(r->decision.chosen.empty());
}

TEST(Optimizer, FormatRulesForceStoreAndCodecs) {
    TempDir t;
    put(t / "in/a.log", text(200000, 3));
    put(t / "in/b.dat", text(200000, 4));
    put(t / "in/c.txt", text(200000, 5));
    config::Profile p = builtin("Balanced");
    p.format_rules = {{"*.log", "codec:lz4"}, {"*.dat", "store"}};
    auto c = create(p, {t / "in"}, t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    bool lz4_rule = false, store_rule = false, text_lane = false;
    for (const auto& d : c->decisions) {
        if (d.lane.starts_with("rule 1 "))
            lz4_rule = d.chosen.starts_with("lz4");
        if (d.lane.starts_with("rule 2 "))
            store_rule = d.chosen == "store";
        if (d.lane == "text")
            text_lane = !d.chosen.starts_with("store");
    }
    EXPECT_TRUE(lz4_rule);
    EXPECT_TRUE(store_rule);
    EXPECT_TRUE(text_lane);
    ExtractOptions eo;
    eo.archive = t / "x.pkra";
    eo.destination = t / "out";
    Progress pr;
    auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const char* f : {"a.log", "b.dat", "c.txt"}) {
        std::ifstream a(t / "in" / f, std::ios::binary), b(t / "out/in" / f, std::ios::binary);
        EXPECT_TRUE(std::equal(std::istreambuf_iterator<char>(a), {}, std::istreambuf_iterator<char>(b), {}))
            << f;
    }
}

// Priority, per-aspect conflict resolution, directory
// inheritance, overrides, and the explanation of a policy.
TEST(Policy, PrioritiesAspectsDirectoriesAndExplanations) {
    config::Profile p = builtin("Balanced");
    p.format_rules = {
        {"*.c", "codec:zstd"},               // 0
        {"type:text", "store", 10},          // 1
        {"*.c", "solid:sources"},            // 2
        {"dir:vendor", "exclude"},           // 3
        {"path:vendor/keep*", "include", 5}, // 4
        {"mime:text/*", "no_transforms"},    // 5
        {"type:zip", "depth:1"},             // 6
    };
    analysis::Classification text;
    text.format = "text";
    text.category = analysis::Category::text;
    text.mime = "text/x-c";
    const Policy c = resolve_policy(p, {"src/a.c", &text});
    ASSERT_TRUE(c.method && c.solid && c.transforms);
    EXPECT_FALSE(c.inclusion);
    EXPECT_EQ(*c.method, 1u); // priority 10 before list order
    EXPECT_EQ(*c.solid, 2u);
    EXPECT_EQ(*c.transforms, 5u);
    ASSERT_EQ(c.matches.size(), 4u);
    EXPECT_EQ(c.matches[0].rule, 1u); // evaluated first
    EXPECT_EQ(c.matches[1].rule, 0u);
    EXPECT_EQ(c.matches[1].shadowed_by, std::optional<std::size_t>(1u));
    EXPECT_FALSE(c.matches[2].shadowed_by); // another aspect: both apply
    EXPECT_EQ(c.forced_method(p), "store");
    EXPECT_EQ(c.depth_limit(p), std::optional<std::uint32_t>(0u));
    EXPECT_EQ(c.solid_group(p), "sources");
    EXPECT_EQ(route_for(p, text, "src/a.c").lane, "solid sources, rule 2 (type:text -> store)");
    // Without the content (while scanning) only name, path, and directory rules match.
    const Policy n = resolve_policy(p, {"src/a.c"});
    EXPECT_EQ(n.method, std::optional<std::size_t>(0u));
    EXPECT_FALSE(n.transforms);
    // A directory rule covers the directory and everything below it; a
    // higher-priority include overrides it.
    EXPECT_TRUE(resolve_policy(p, {"vendor", nullptr, true}).excluded(p));
    EXPECT_TRUE(resolve_policy(p, {"vendor/lib/x.c"}).excluded(p));
    EXPECT_FALSE(resolve_policy(p, {"vendor/keep/y.c"}).excluded(p));
    EXPECT_FALSE(resolve_policy(p, {"vendor", nullptr, false}).excluded(p)); // a file named vendor
    EXPECT_FALSE(resolve_policy(p, {"src/vendors/x.c"}).excluded(p));
    analysis::Classification zip;
    zip.format = "zip";
    zip.category = analysis::Category::archive;
    zip.mime = "application/zip";
    EXPECT_EQ(resolve_policy(p, {"in/a.zip", &zip}).depth_limit(p), std::optional<std::uint32_t>(1u));
    EXPECT_FALSE(resolve_policy(p, {"in/a.bin"}).depth_limit(p));

    const auto lines = explain_policy(p, {"src/a.c", &text}, c);
    auto has = [&](std::string_view s) { return std::find(lines.begin(), lines.end(), s) != lines.end(); };
    EXPECT_TRUE(has("rule 1 (*.c -> codec:zstd): overridden: rule 2 (type:text -> store, priority 10) "
                    "decides the method first"));
    EXPECT_TRUE(has("rule 3 (*.c -> solid:sources): applies (solid group)"));
    EXPECT_TRUE(has("method: stored without compression"));
    EXPECT_TRUE(has("transforms: none"));
    EXPECT_TRUE(has("solid group: 'sources'"));

    const auto ex = exclusion_rule(p);
    ASSERT_TRUE(ex);
    EXPECT_EQ(ex("vendor", true), "rule 4 (dir:vendor -> exclude)");
    EXPECT_EQ(ex("vendor/keep.txt", false), "");
    EXPECT_EQ(ex("src/a.c", false), "");
    EXPECT_FALSE(exclusion_rule(builtin("Balanced")));
}

// Exclusion rules remove items entirely and the report lists
// every one; solid:<name> groups related files into shared blocks.
TEST(Policy, ExclusionsAreListedAndSolidGroupsShareBlocks) {
    TempDir t;
    put(t / "in/a.c", text(20000, 1));
    put(t / "in/b.h", text(20000, 2));
    put(t / "in/notes.txt", text(20000, 3));
    put(t / "in/x.tmp", Bytes{1, 2, 3});
    put(t / "in/build/obj.o", Bytes{4, 5});
    put(t / "in/build/keep.txt", Bytes{6});
    config::Profile p = builtin("Balanced");
    p.format_rules = {
        {"*.tmp", "exclude"}, {"dir:build", "exclude"}, {"*.c", "solid:sources"}, {"*.h", "solid:sources"}};
    auto c = create(p, {t / "in"}, t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    ASSERT_EQ(c->excluded.size(), 2u);
    EXPECT_EQ(c->excluded[0].path, "in/build");
    EXPECT_TRUE(c->excluded[0].directory);
    EXPECT_EQ(c->excluded[0].reason, "rule 2 (dir:build -> exclude)");
    EXPECT_EQ(c->excluded[1].path, "in/x.tmp");
    EXPECT_FALSE(c->excluded[1].directory);
    EXPECT_EQ(c->excluded[1].reason, "rule 1 (*.tmp -> exclude)");
    EXPECT_EQ(c->files, 3u);
    EXPECT_EQ(c->directories, 1u);
    const std::string j = create_report_json(*c, p.name);
    EXPECT_NE(j.find("\"excluded\""), std::string::npos);
    EXPECT_NE(j.find("\"rule 1 (*.tmp -> exclude)\""), std::string::npos);
    bool sources = false;
    for (const auto& d : c->decisions)
        sources = sources || d.lane == "solid sources";
    EXPECT_TRUE(sources);
    ExtractOptions eo;
    eo.archive = t / "x.pkra";
    eo.destination = t / "out";
    Progress pr;
    auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_EQ(x->files, 3u);
    EXPECT_TRUE(stdfs::exists(t / "out/in/a.c"));
    EXPECT_FALSE(stdfs::exists(t / "out/in/x.tmp"));
    EXPECT_FALSE(stdfs::exists(t / "out/in/build"));

    // --exclude patterns are reported the same way.
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "y.pkra";
    o.profile = builtin("Balanced");
    o.scan.exclude = {"*.h"};
    Progress pr2;
    auto y = create_archive(o, pr2);
    ASSERT_TRUE(y) << y.error().message;
    ASSERT_EQ(y->excluded.size(), 1u);
    EXPECT_EQ(y->excluded[0].path, "in/b.h");
    EXPECT_EQ(y->excluded[0].reason, "excluded by the pattern '*.h'");
}

TEST(Optimizer, ContentLanesSeparateTextFromIncompressibleData) {
    TempDir t;
    put(t / "in/notes.txt", text(300000));
    put(t / "in/blob.bin", noise(300000));
    auto c = create(builtin("Balanced"), {t / "in"}, t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    std::set<std::string> lanes;
    for (const auto& d : c->decisions) {
        lanes.insert(d.lane);
        if (d.lane == "text") {
            EXPECT_NE(d.chosen, "store");
        }
        if (d.lane == "compressed") {
            EXPECT_EQ(d.chosen, "store");
        }
    }
    EXPECT_TRUE(lanes.contains("text"));
    EXPECT_TRUE(lanes.contains("compressed"));

    config::Profile p = builtin("Balanced");
    p.solid.group_by_type = false;
    auto one = create(p, {t / "in"}, t / "y.pkra");
    ASSERT_TRUE(one);
    for (const auto& d : one->decisions)
        EXPECT_EQ(d.lane, "all");
}

TEST(Optimizer, DeterministicOutputIndependentOfThreadsAndConcurrency) {
    TempDir t;
    put(t / "in/a.txt", text(1500000, 7));
    put(t / "in/b.bin", noise(200000, 8));
    put(t / "in/c.txt", text(900000, 9));
    config::Profile p = builtin("Maximum");
    p.solid.block_mib = 1;
    auto a = create(p, {t / "in"}, t / "a.pkra", 1, true);
    p.optimization.max_concurrent_candidates = 4;
    auto b = create(p, {t / "in"}, t / "b.pkra", 8, true);
    ASSERT_TRUE(a && b);
    std::ifstream fa(t / "a.pkra", std::ios::binary), fb(t / "b.pkra", std::ios::binary);
    EXPECT_TRUE(std::equal(std::istreambuf_iterator<char>(fa), {}, std::istreambuf_iterator<char>(fb), {}));
}

TEST(Optimizer, BalancedDeterministicOutputIndependentOfThreadsAndConcurrency) {
    TempDir t;
    put(t / "in/a.txt", text(1500000, 7));
    put(t / "in/b.bin", noise(200000, 8));
    put(t / "in/c.txt", text(900000, 9));
    config::Profile p = builtin("Balanced");
    p.solid.block_mib = 1;
    auto a = create(p, {t / "in"}, t / "a.pkra", 1, true);
    p.optimization.max_concurrent_candidates = 4;
    auto b = create(p, {t / "in"}, t / "b.pkra", 8, true);
    ASSERT_TRUE(a && b);
    std::ifstream fa(t / "a.pkra", std::ios::binary), fb(t / "b.pkra", std::ios::binary);
    EXPECT_TRUE(std::equal(std::istreambuf_iterator<char>(fa), {}, std::istreambuf_iterator<char>(fb), {}));
}

// The memory limit shapes the archive (early sealing of open blocks, the
// deduplication index, delta bases), so the derived identifier covers it.
TEST(Optimizer, DerivedIdentifierCoversTheMemoryLimit) {
    TempDir t;
    put(t / "in/a.txt", text(200000, 3));
    config::Profile p = builtin("Balanced");
    auto uuid = [&](const char* name) {
        auto c = create(p, {t / "in"}, t / name, 1, true);
        EXPECT_TRUE(c) << c.error().message;
        auto r = archive::ArchiveReader::open(t / name);
        EXPECT_TRUE(r) << r.error().message;
        return r ? r->header().uuid : std::array<std::uint8_t, 16>{};
    };
    const auto automatic = uuid("a.pkra");
    p.resources.max_memory_mib = 64;
    const auto limited = uuid("b.pkra");
    EXPECT_EQ(limited, uuid("c.pkra"));
    EXPECT_NE(automatic, limited);
    p.resources.max_threads = 3;
    EXPECT_EQ(limited, uuid("d.pkra"));
    // Touching file mtime must not change the derived identifier (D-0088).
    const auto stamp = stdfs::last_write_time(t / "in/a.txt");
    stdfs::last_write_time(t / "in/a.txt", stamp + std::chrono::hours(24));
    EXPECT_EQ(limited, uuid("e.pkra"));
}

TEST(Optimizer, HardTimeLimitWritesNoArchive) {
    TempDir t;
    for (int i = 0; i < 4; ++i)
        put(t / "in" / ("f" + std::to_string(i) + ".txt").c_str(), text(64u << 10, 20 + i));
    config::Profile p = builtin("Balanced");
    p.solid.block_mib = 1;
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "lzma2");
    p.optimization.time_budget_seconds = 1;
    p.optimization.hard_time_limit = true;
    CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "x.pkra";
    co.profile = p;
    co.threads = 1;
    // Inject a deterministic clock that advances past the 1 s limit as soon as
    // creation checks elapsed time, so the test never depends on CPU speed.
    Progress prog;
    const auto base = std::chrono::steady_clock::time_point{std::chrono::seconds(100)};
    std::atomic<int> calls{0};
    prog.clock = [base, &calls]() {
        // Call 0 sets Progress::started in reset(); later checks advance past 1 s.
        const int n = calls.fetch_add(1, std::memory_order_relaxed);
        return n == 0 ? base : base + std::chrono::seconds(2);
    };
    auto c = create_archive(co, prog);
    ASSERT_FALSE(c);
    EXPECT_EQ(c.error().code, ErrorCode::cancelled);
    EXPECT_NE(c.error().message.find("hard time limit"), std::string::npos) << c.error().message;
    EXPECT_FALSE(stdfs::exists(t / "x.pkra"));
}

TEST(Optimizer, TargetSizeIsBestEffortUnlessRequired) {
    TempDir t;
    put(t / "in/r.bin", noise(1u << 20));
    config::Profile p = builtin("Balanced");
    p.optimization.target_archive_ratio = 0.5;
    auto soft = create(p, {t / "in"}, t / "a.pkra");
    ASSERT_TRUE(soft) << soft.error().message;
    EXPECT_FALSE(soft->target_met);
    p.optimization.target_is_best_effort = false;
    auto hard = create(p, {t / "in"}, t / "b.pkra");
    ASSERT_FALSE(hard);
    EXPECT_EQ(hard.error().code, ErrorCode::limit_exceeded);
    EXPECT_FALSE(stdfs::exists(t / "b.pkra"));
}

TEST(Optimizer, TemporaryStorageLimitWritesNoArchive) {
    TempDir t;
    put(t / "in/r.bin", noise(3u << 20));
    config::Profile p = builtin("Balanced");
    p.resources.max_temp_storage_mib = 1;
    auto c = create(p, {t / "in"}, t / "x.pkra");
    ASSERT_FALSE(c);
    EXPECT_EQ(c.error().code, ErrorCode::limit_exceeded);
    EXPECT_FALSE(stdfs::exists(t / "x.pkra"));
}

// Bounded worst-case overhead gate (docs/optimizer.md): stored size <= raw + 4 KiB per archive + (256 bytes +
// 2x the name) per item + 160 bytes per block (docs/optimizer.md), also for files that stream transforms open
// (D-0061).
TEST(Optimizer, BoundedWorstCaseOverhead) {
    TempDir t;
    std::uint64_t raw = 0, items = 0, names = 0;
    const std::size_t sizes[] = {0, 1, 7, 1000, 65536, 1u << 20, (3u << 20) + 5};
    for (std::size_t i = 0; i < std::size(sizes); ++i) {
        const std::string name = "incompressible-" + std::to_string(i) + ".bin";
        put(t / "in" / name.c_str(), noise(sizes[i], 40 + static_cast<unsigned>(i)));
        raw += sizes[i];
        ++items;
        names += name.size();
    }
    const std::pair<std::string, Bytes> opened[] = {
        {"noise.gz", testdata::gzip_member(noise(1u << 20, 50), 6)},
        {"noise.png", noise_png(512, 512, 51)},
        {"noise.wav", noise_wav(65536, 52)}};
    for (const auto& [name, data] : opened) {
        put(t / "in" / name.c_str(), data);
        raw += data.size();
        ++items;
        names += name.size();
    }
    ++items; // the input directory
    names += 2;
    for (const char* prof : {"Quick", "Balanced", "Maximum", "Archive Preservation"}) {
        auto c = create(builtin(prof), {t / "in"}, t / (std::string(prof) + ".pkra").c_str());
        ASSERT_TRUE(c) << prof << ": " << c.error().message;
        const std::uint64_t bound = raw + 4096 + items * 256 + 2 * names + c->blocks * 160;
        EXPECT_LE(c->archive_bytes, bound) << prof << " overhead " << (c->archive_bytes - raw)
                                           << " bytes for " << items << " items, " << c->blocks << " blocks";
    }
}

TEST(Optimizer, ProfileSchemaV1IsMigrated) {
    auto r = config::parse_profile(
        R"({"schema_version":1,"profile_name":"old","optimization":{"objective":"balanced"}})");
    ASSERT_TRUE(r);
    ASSERT_EQ(r->migrations.size(), 6u); // 1 -> 2 -> 3 -> 4 -> 5 -> 6 -> 7
    EXPECT_EQ(r->profile.optimization.max_concurrent_candidates, 1u);
    EXPECT_EQ(r->profile.resources.max_decode_memory_mib, 0u);
    EXPECT_TRUE(r->profile.verification.redundant_index);
    EXPECT_EQ(r->profile.optimization.fidelity, config::Fidelity::bytes);
    // Round trip of every new field.
    config::Profile p = builtin("Custom");
    p.optimization.objective = config::Objective::custom;
    p.optimization.weights = {10, 20, 30, 40};
    p.optimization.candidate_deadline_ms = 500;
    p.optimization.min_savings_percent = 3;
    p.optimization.max_concurrent_candidates = 2;
    p.resources.max_task_memory_mib = 512;
    p.resources.max_decode_memory_mib = 256;
    p.resources.max_dictionary_mib = 64;
    p.verification.redundant_index = false;
    p.optimization.fidelity = config::Fidelity::content;
    auto back = config::parse_profile(config::profile_to_json(p));
    ASSERT_TRUE(back);
    back->profile.builtin = p.builtin;
    EXPECT_EQ(back->profile, p);
    EXPECT_FALSE(config::has_errors(config::validate_profile(p)));
}

TEST(Optimizer, ValidationRejectsContradictoryBudgets) {
    config::Profile p = builtin("Balanced");
    p.optimization.objective = config::Objective::constrained_size;
    EXPECT_TRUE(config::has_errors(config::validate_profile(p))) << "constrained objective without a target";
    p = builtin("Balanced");
    p.resources.max_task_memory_mib = 32; // three 32 MiB blocks do not fit
    EXPECT_TRUE(config::has_errors(config::validate_profile(p)));
    p = builtin("Balanced");
    p.optimization.objective = config::Objective::custom;
    p.optimization.weights = {0, 0, 0, 0};
    EXPECT_TRUE(config::has_errors(config::validate_profile(p)));
    p = builtin("Balanced");
    p.solid.block_mib = 2048;
    const auto issues = config::validate_profile(p);
    EXPECT_FALSE(config::has_errors(issues));
    EXPECT_FALSE(issues.empty()) << "extreme block size warns";
}

// Stage 6: block filters before the best sampled codec, kept only when the
// sample shrinks by at least 1% and the measured cost wins.
namespace {

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

// Little-endian 32-bit counters with small noisy steps.
Bytes integer_series(std::size_t count, unsigned seed) {
    std::mt19937 g(seed);
    Bytes b;
    std::uint32_t v = 1000;
    for (std::size_t i = 0; i < count; ++i) {
        v += static_cast<std::uint32_t>(7 + g() % 3);
        for (int k = 0; k < 4; ++k)
            b.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
    }
    return b;
}

config::Profile smallest() {
    config::Profile p = builtin("Balanced");
    p.optimization.objective = config::Objective::minimize_size;
    return p;
}

bool has_chain(const BlockDecision& d) {
    for (const auto& c : d.candidates)
        if (c.method.find(" + ") != std::string::npos)
            return true;
    return false;
}

void expect_decodes(const Bytes& raw, const OptimizedBlock& b) {
    archive::BlockDesc d;
    d.raw_size = b.block.raw_size;
    d.stored_size = b.block.payload.size();
    d.stages = b.block.stages;
    d.decode_memory = b.block.decode_memory;
    Bytes out(raw.size());
    ASSERT_TRUE(archive::decode_block(b.block.payload, d, out, {}));
    EXPECT_EQ(out, raw);
}

} // namespace

TEST(Optimizer, EnabledFiltersComeFromTheProfile) {
    std::set<std::string> keys;
    for (const auto& f : cfg_for(builtin("Balanced")).filters)
        keys.insert(std::string(f.method->info.key));
    for (const char* k : {"delta", "delta-of-delta", "byte-shuffle", "bit-shuffle", "rle", "bcj-x86",
                          "bcj-arm", "bcj-armthumb", "bcj-arm64", "bcj-riscv"})
        EXPECT_TRUE(keys.contains(k)) << k;
    config::Profile p = builtin("Balanced");
    p.codecs["bcj-x86"].enabled = false;
    for (const auto& f : cfg_for(p).filters)
        EXPECT_NE(f.method->info.key, "bcj-x86");
    ASSERT_TRUE(config::select_single_codec(p, "zstd", {}));
    EXPECT_TRUE(cfg_for(p).filters.empty());
    EXPECT_TRUE(cfg_for(builtin("Quick")).filters.empty());
    // Archive Preservation keeps transformations off; a preservation profile
    // may enable only filters with a public, frozen definition.
    config::Profile keep = builtin("Archive Preservation");
    EXPECT_TRUE(cfg_for(keep).filters.empty());
    keep.codecs["bcj-x86"].enabled = true;
    keep.codecs["delta"].enabled = true;
    EXPECT_TRUE(config::validate_profile(keep).empty());
    keep.codecs["rle"].enabled = true;
    const auto issues = config::validate_profile(keep);
    ASSERT_EQ(issues.size(), 1u);
    EXPECT_NE(issues[0].message.find("'rle' is not a stable public format"), std::string::npos)
        << issues[0].message;
}

TEST(Optimizer, BranchFilterIsChosenForIdentifiedMachineCode) {
    Bytes raw = testsupport::synthetic_x86_pe(1u << 20);
    BlockHint h = lane("executable");
    h.formats["pe"] = raw.size();
    h.filters["bcj-x86"] = raw.size();
    auto r = optimize_block(raw, h, cfg_for(smallest()), {});
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->decision.chosen.starts_with("bcj-x86 + "))
        << r->decision.chosen << ": " << r->decision.reason;
    const auto* s = selected(r->decision);
    ASSERT_NE(s, nullptr);
    EXPECT_NE(s->note.find("x86 machine code"), std::string::npos) << s->note;
    expect_decodes(raw, *r);

    // Without the recommendation no branch filter is tried.
    BlockHint plain = lane("executable");
    plain.formats["pe"] = raw.size();
    auto u = optimize_block(raw, plain, cfg_for(smallest()), {});
    ASSERT_TRUE(u);
    for (const auto& c : u->decision.candidates)
        EXPECT_FALSE(c.method.starts_with("bcj-")) << c.method;
    EXPECT_LT(r->decision.stored_cost, u->decision.stored_cost);
}

TEST(Optimizer, NumericFilterIsChosenForFixedWidthIntegers) {
    const Bytes raw = integer_series(500000, 11);
    auto r = optimize_block(raw, lane("binary"), cfg_for(smallest()), {});
    ASSERT_TRUE(r) << r.error().message;
    const std::string& c = r->decision.chosen;
    EXPECT_TRUE(c.starts_with("delta(") || c.starts_with("delta-of-delta(") || c.starts_with("int-delta(") ||
                c.starts_with("xor-delta(") || c.starts_with("byte-shuffle("))
        << c << ": " << r->decision.reason;
    expect_decodes(raw, *r);

    OptimizerConfig none = cfg_for(smallest());
    none.filters.clear();
    auto u = optimize_block(raw, lane("binary"), none, {});
    ASSERT_TRUE(u);
    EXPECT_FALSE(has_chain(u->decision));
    EXPECT_LT(r->decision.stored_cost, u->decision.stored_cost);
}

TEST(Optimizer, UnhelpfulFiltersAreRejectedAndRecorded) {
    // A branch converter recommended for text finds no branch opcodes to
    // convert: its sample is no smaller, so the chain is rejected.
    const Bytes raw = text(1u << 20, 12);
    BlockHint h = lane("binary");
    h.formats["pe"] = raw.size();
    h.filters["bcj-x86"] = raw.size();
    auto r = optimize_block(raw, h, cfg_for(smallest()), {});
    ASSERT_TRUE(r);
    EXPECT_FALSE(r->decision.chosen.starts_with("bcj-"));
    bool rejected = false;
    for (const auto& c : r->decision.candidates)
        if (c.method.starts_with("bcj-x86 + ")) {
            EXPECT_EQ(c.stage, "filtered");
            rejected = c.note.find("must save at least 1%") != std::string::npos;
        }
    EXPECT_TRUE(rejected);

    // Text lanes and incompressible blocks never try numeric filters.
    auto t = optimize_block(text(1u << 20, 13), lane("text"), cfg_for(smallest()), {});
    ASSERT_TRUE(t);
    EXPECT_FALSE(has_chain(t->decision));
    auto n = optimize_block(noise(1u << 20), lane("binary"), cfg_for(smallest()), {});
    ASSERT_TRUE(n);
    EXPECT_EQ(n->decision.chosen, "store");
    EXPECT_FALSE(has_chain(n->decision));
}

TEST(Optimizer, FilterChainsRoundTripThroughArchives) {
    TempDir t;
    Bytes exe = testsupport::synthetic_x86_pe(1u << 20);
    put(t / "in/tool.exe", exe);
    put(t / "in/counters.bin", integer_series(400000, 14));
    auto c = create(smallest(), {t / "in"}, t / "x.pkra", 0, true);
    ASSERT_TRUE(c) << c.error().message;
    bool bcj = false, numeric = false;
    for (const auto& d : c->decisions) {
        bcj = bcj || d.chosen.starts_with("bcj-x86 + ");
        numeric = numeric || d.chosen.starts_with("delta") || d.chosen.starts_with("int-delta") ||
                  d.chosen.starts_with("xor-delta") || d.chosen.starts_with("byte-shuffle");
    }
    EXPECT_TRUE(bcj);
    EXPECT_TRUE(numeric);
    ExtractOptions eo;
    eo.archive = t / "x.pkra";
    eo.destination = t / "out";
    Progress pr;
    auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const char* f : {"tool.exe", "counters.bin"})
        EXPECT_EQ(read_file(t / "out/in" / f), read_file(t / "in" / f)) << f;
}

// D-0046: a trial whose modeled time alone scores above a sampled candidate
// cannot be selected, so it is recorded as filtered without being sampled,
// and the block is encoded exactly as when the trial is not a candidate.
TEST(Optimizer, TrialsThatCannotBeSelectedAreNotSampled) {
    for (const std::size_t size :
         {std::size_t{256} << 10, std::size_t{3} << 20}) { // whole-block sample, and slices
        const Bytes raw = text(size, 46);
        config::Profile p = builtin("Balanced"); // zstd, lz4, lzma2
        auto r = optimize_block(raw, lane("text"), cfg_for(p), {});
        ASSERT_TRUE(r) << r.error().message;
        bool pruned = false;
        for (const auto& c : r->decision.candidates)
            if (c.method.starts_with("lzma2")) {
                EXPECT_EQ(c.stage, "filtered") << c.note;
                EXPECT_EQ(c.sample_in, 0u);
                pruned = c.note.find("cannot be selected under balanced") != std::string::npos;
            }
        EXPECT_TRUE(pruned) << size;
        p.codecs["lzma2"].enabled = false;
        auto without = optimize_block(raw, lane("text"), cfg_for(p), {});
        ASSERT_TRUE(without);
        EXPECT_EQ(r->decision.chosen, without->decision.chosen) << size;
        EXPECT_EQ(r->block.payload, without->block.payload) << size;
    }
    // Size-leaning objectives sample every candidate.
    auto m = optimize_block(text(256u << 10, 47), lane("text"), cfg_for(builtin("Maximum")), {});
    ASSERT_TRUE(m);
    for (const auto& c : m->decision.candidates)
        EXPECT_EQ(c.note.find("cannot be selected"), std::string::npos) << c.method;
}

// A block lz4 compresses well but zstd far better: the balanced score alone
// (the custom objective with the same weights) picks lz4; the size guard
// ranks lz4 last because it is more than 1.10 x zstd's size (D-0074).
TEST(Optimizer, BalancedSizeGuardRanksMuchLargerCandidatesLast) {
    const Bytes period = text(1024, 48);
    Bytes raw;
    while (raw.size() < (4u << 20))
        raw.insert(raw.end(), period.begin(), period.end());
    raw.resize(4u << 20);
    std::mt19937 g(1);
    for (std::size_t i = period.size(); i < raw.size(); ++i)
        if (g() % 1000 == 0)
            raw[i] = static_cast<std::uint8_t>('a' + g() % 26); // 0.1% of bytes changed
    config::Profile p = builtin("Balanced");
    auto guarded = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(guarded) << guarded.error().message;
    p.optimization.objective = config::Objective::custom;
    p.optimization.weights = {2, 1, 2, 0};
    auto score_only = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(score_only) << score_only.error().message;
    EXPECT_TRUE(score_only->decision.chosen.starts_with("lz4")) << score_only->decision.chosen;
    EXPECT_TRUE(guarded->decision.chosen.starts_with("zstd")) << guarded->decision.chosen;
    EXPECT_LT(guarded->block.payload.size() * 11, score_only->block.payload.size() * 10);
    bool noted = false;
    for (const auto& c : guarded->decision.candidates)
        if (c.method.starts_with("lz4"))
            noted = c.note.find("ranked last") != std::string::npos;
    EXPECT_TRUE(noted);
    expect_decodes(raw, *guarded);
}

// D-0076: Balanced's zstd window covers the whole block, so a repeat further
// back than the window zstd picks for level 9 (4 MiB) is still found.
TEST(Optimizer, BalancedZstdWindowCoversTheBlock) {
    std::mt19937 g(1);
    Bytes raw(6u << 20);
    for (auto& b : raw)
        b = static_cast<std::uint8_t>('a' + g() % 16);
    const Bytes half = raw;
    raw.insert(raw.end(), half.begin(), half.end());
    config::Profile p = builtin("Balanced");
    auto whole = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(whole) << whole.error().message;
    EXPECT_TRUE(whole->decision.chosen.starts_with("zstd(level=9,window_log=27")) << whole->decision.chosen;
    p.codecs["zstd"].params["window_log"] = 0;
    auto automatic = optimize_block(raw, lane("text"), cfg_for(p), {});
    ASSERT_TRUE(automatic) << automatic.error().message;
    EXPECT_TRUE(automatic->decision.chosen.starts_with("zstd(level=9,window_log=0"))
        << automatic->decision.chosen;
    EXPECT_LT(whole->block.payload.size() * 10, automatic->block.payload.size() * 7);
    expect_decodes(raw, *whole);
}

// D-0082: every available codec and filter has an explicit throughput and
// size model, and Extreme sets 256 MiB match windows on lzma2 and zstd.
TEST(Optimizer, PostReleaseCodecsAreModeledAndExtremeCoversItsBlock) {
    for (const auto& e : Registry::instance().methods()) {
        if (!e.block || e.availability != Availability::available)
            continue;
        const ParamValues def = default_params(e.info);
        const SpeedModel sp = modeled_speed(e.info.key, def);
        EXPECT_GT(sp.encode_mbps, 0.0) << e.info.key;
        EXPECT_GT(sp.decode_mbps, 0.0) << e.info.key;
        if (e.info.kind == MethodKind::codec) {
            EXPECT_NE(typical_size_factor(e.info.key, def), 1.0) << e.info.key;
        }
    }
    EXPECT_LT(modeled_speed("zopfli", {15}).encode_mbps, 1.0);
    EXPECT_GT(modeled_speed("lzfse", {}).encode_mbps, 20.0);
    EXPECT_GT(modeled_speed("kanzi", {3, 0}).encode_mbps, 20.0);
    EXPECT_LT(modeled_speed("kanzi", {9, 0}).encode_mbps, 2.0);
    EXPECT_LT(typical_size_factor("kanzi", {9, 0}), typical_size_factor("kanzi", {3, 0}));

    const config::Profile ext = builtin("Extreme");
    EXPECT_EQ(ext.solid.block_mib, 256u);
    EXPECT_EQ(ext.codecs.at("lzma2").params.at("dict_log"), 28);
    EXPECT_EQ(ext.codecs.at("zstd").params.at("window_log"), 28);
    EXPECT_FALSE(ext.codecs.at("kanzi").enabled);

    const auto* lz = Registry::instance().find("lzma2");
    const auto* zs = Registry::instance().find("zstd");
    ASSERT_TRUE(lz && zs);
    EXPECT_EQ(lz->block->dictionary_size(config::effective_params(ext, "lzma2"), 256ull << 20), 256ull << 20);
    EXPECT_EQ(zs->block->dictionary_size(config::effective_params(ext, "zstd"), 256ull << 20), 256ull << 20);
}

// D-0083: parallel Stage 7 contender encoding and byte-accurate large-block
// scheduling produce identical block decisions and deterministic archives
// across thread counts.
TEST(Optimizer, ParallelContendersAndLargeBlockSchedulingStayDeterministic) {
    const Bytes raw = text(2u << 20, 77); // > 1 MiB sample so Stage 7 runs full contender encodes
    config::Profile p = builtin("Extreme");
    p.codecs["zpaq"].enabled = false; // keep unit test fast while exercising depth-3 (max_full=3) contenders
    const OptimizerConfig cfg = cfg_for(p, /*deterministic=*/true);
    auto one = optimize_block(raw, lane("text"), cfg, {}, 1);
    auto many = optimize_block(raw, lane("text"), cfg, {}, 8);
    ASSERT_TRUE(one) << one.error().message;
    ASSERT_TRUE(many) << many.error().message;
    EXPECT_EQ(one->decision.chosen, many->decision.chosen);
    EXPECT_EQ(one->decision.stored_cost, many->decision.stored_cost);
    EXPECT_EQ(one->block.payload, many->block.payload);
    ASSERT_EQ(one->decision.candidates.size(), many->decision.candidates.size());
    std::size_t full_measured = 0;
    for (std::size_t i = 0; i < one->decision.candidates.size(); ++i) {
        EXPECT_EQ(one->decision.candidates[i].method, many->decision.candidates[i].method);
        EXPECT_EQ(one->decision.candidates[i].stage, many->decision.candidates[i].stage);
        EXPECT_EQ(one->decision.candidates[i].payload, many->decision.candidates[i].payload);
        if (one->decision.candidates[i].measured)
            ++full_measured;
    }
    EXPECT_GE(full_measured, 3u);
    expect_decodes(raw, *many);

    // Under a 256 MiB block setting, several smaller lane blocks still run
    // concurrently within the byte budget and write byte-identical archives.
    TempDir t;
    put(t / "in/a.txt", text(1500u << 10, 81));
    put(t / "in/b.bin", noise(256u << 10, 82));
    Bytes exe = text(1500u << 10, 83);
    exe[0] = 'M';
    exe[1] = 'Z';
    put(t / "in/c.dat", exe);

    CreateOptions o1;
    o1.inputs = {t / "in"};
    o1.output = t / "t1.pkra";
    o1.profile = p;
    o1.deterministic = true;
    o1.threads = 1;
    Progress pr1;
    auto r1 = create_archive(o1, pr1);
    ASSERT_TRUE(r1) << r1.error().message;

    CreateOptions o8 = o1;
    o8.output = t / "t8.pkra";
    o8.threads = 8;
    Progress pr8;
    auto r8 = create_archive(o8, pr8);
    ASSERT_TRUE(r8) << r8.error().message;
    EXPECT_GE(r8->blocks, 2u);
    EXPECT_EQ(read_file(t / "t1.pkra"), read_file(t / "t8.pkra"));
}

TEST(Optimizer, LaneFileOrderingIsTotalAndDeterministic) {
    // Non-parallel single tree: returns identity order so scan.cpp's DFS directory order is untouched.
    {
        const std::vector<std::string> paths = {
            "repo/src/z.CPP", "repo/include/a.h", "repo/src/a.cpp",
            "repo/README",    "repo/.gitignore",  "repo/src/.",
        };
        const std::vector<std::uint64_t> sizes(paths.size(), 100);
        const auto order = order_lane_entries(paths, sizes);
        EXPECT_EQ(order, (std::vector<std::size_t>{0, 1, 2, 3, 4, 5}));
    }
    // Parallel trees whose total size fits within 2 * solid_block_bytes keep identity (DFS) order.
    {
        const std::vector<std::string> paths = {"v1/b.c", "v1/a.c", "v2/b.c", "v2/a.c"};
        const std::vector<std::uint64_t> sizes = {500, 500, 500, 500}; // 2000 B total
        EXPECT_EQ(order_lane_entries(paths, sizes, 1000), (std::vector<std::size_t>{0, 1, 2, 3}));
        EXPECT_EQ(order_lane_entries(paths, sizes, 1500), (std::vector<std::size_t>{0, 1, 2, 3}));
        // Exceeding 2 * solid_block_bytes enables pairing.
        const auto paired = order_lane_entries(paths, sizes, 999);
        ASSERT_EQ(paired.size(), 4u);
        EXPECT_EQ(paths[paired[0]], "v1/a.c");
        EXPECT_EQ(paths[paired[1]], "v2/a.c");
        EXPECT_EQ(paths[paired[2]], "v1/b.c");
        EXPECT_EQ(paths[paired[3]], "v2/b.c");
    }
    // Parallel multi-release trees at depth 1 and nested depth 2 pair matching sub-paths adjacently
    // in component-wise DFS order (so "a/x" sorts before "a-b/y", matching scan.cpp).
    for (const std::string pfx : {"", "releases/"}) {
        const std::vector<std::string> paths = {
            pfx + "v1/a-b/y.c", pfx + "v1/a/x.c", pfx + "v1/include/api.h",
            pfx + "v2/a-b/y.c", pfx + "v2/a/x.c", pfx + "v2/include/api.h",
        };
        const std::vector<std::uint64_t> sizes(paths.size(), 1000);
        const auto order = order_lane_entries(paths, sizes);
        ASSERT_EQ(order.size(), 6u);
        EXPECT_EQ(paths[order[0]], pfx + "v1/a/x.c");
        EXPECT_EQ(paths[order[1]], pfx + "v2/a/x.c");
        EXPECT_EQ(paths[order[2]], pfx + "v1/a-b/y.c");
        EXPECT_EQ(paths[order[3]], pfx + "v2/a-b/y.c");
        EXPECT_EQ(paths[order[4]], pfx + "v1/include/api.h");
        EXPECT_EQ(paths[order[5]], pfx + "v2/include/api.h");
    }
    // Exact tie-break on identical strings keeps a deterministic permutation of 0..N-1.
    {
        const std::vector<std::string> paths = {"v1/x.txt", "v1/x.txt", "v2/x.txt"};
        const std::vector<std::uint64_t> sizes = {10, 20, 30};
        const auto order = order_lane_entries(paths, sizes);
        EXPECT_EQ(order, (std::vector<std::size_t>{0, 1, 2}));
    }
}

TEST(Optimizer, LaneFileOrderingShrinksTwoReleaseTreeAndRoundTrips) {
    TempDir t;
    // Two releases of a synthetic source tree > 1 solid block at solid.block_mib=2.
    // Each file is 256 KiB of distinct seeded pseudo-random prose; v2 changes 1% of bytes.
    const std::size_t nfiles = 10; // 2.5 MiB per release, 5.0 MiB combined (> 2 MiB solid block)
    const std::size_t fsize = 256u << 10;
    std::vector<std::string> rels;
    for (std::size_t i = 0; i < nfiles; ++i) {
        Bytes v1 = text(fsize, static_cast<unsigned>(200 + i));
        Bytes v2 = v1;
        for (std::size_t k = 0; k < v2.size(); k += 128)
            v2[k] = static_cast<std::uint8_t>('A' + (k / 128 + i) % 26);
        const std::string rel = "src/mod_" + std::to_string(i) + ".c";
        rels.push_back(rel);
        put(t / "releases/v1" / rel.c_str(), v1);
        put(t / "releases/v2" / rel.c_str(), v2);
    }
    // Create a hardlink inside v1 to verify hardlink preservation across reordering.
    std::error_code ec;
    stdfs::create_hard_link(t / "releases/v1/src/mod_0.c", t / "releases/v1/src/mod_0_link.c", ec);
    ASSERT_FALSE(ec) << ec.message();

    config::Profile p = builtin("Balanced");
    p.solid.block_mib = 2;
    p.deduplication.enabled = false; // isolate solid-block ordering from chunk dedup
    p.dictionaries.enabled = false;

    auto r1 = create(p, {t / "releases"}, t / "t1.pkra", 1, true);
    auto r4 = create(p, {t / "releases"}, t / "t4.pkra", 4, true);
    ASSERT_TRUE(r1) << r1.error().message;
    ASSERT_TRUE(r4) << r4.error().message;
    EXPECT_GE(r1->blocks, 2u);
    EXPECT_EQ(read_file(t / "t1.pkra"), read_file(t / "t4.pkra"));
    EXPECT_EQ(r1->hardlinks, 1u);

    // Compare against compressing v1 alone: pairing v1/mod_i.c with v2/mod_i.c
    // inside the same 2 MiB solid block makes both releases far smaller than 2x v1.
    auto rv1 = create(p, {t / "releases/v1"}, t / "v1.pkra", 1, true);
    ASSERT_TRUE(rv1) << rv1.error().message;
    EXPECT_LT(r1->archive_bytes, rv1->archive_bytes * 15 / 10)
        << "ordered=" << r1->archive_bytes << " v1=" << rv1->archive_bytes;

    // Entries stay in valid pre-order (every parent before its children).
    auto rd = archive::ArchiveReader::open(t / "t1.pkra");
    ASSERT_TRUE(rd) << rd.error().message;
    for (std::size_t i = 0; i < rd->index().entries.size(); ++i)
        EXPECT_LE(rd->index().entries[i].parent, i);

    // Byte-exact extraction of every file in both releases.
    ExtractOptions eo;
    eo.archive = t / "t1.pkra";
    eo.destination = t / "out";
    Progress pr;
    auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const auto& rel : rels) {
        EXPECT_EQ(read_file(t / "out/releases/v1" / rel.c_str()), read_file(t / "releases/v1" / rel.c_str()))
            << rel;
        EXPECT_EQ(read_file(t / "out/releases/v2" / rel.c_str()), read_file(t / "releases/v2" / rel.c_str()))
            << rel;
    }
    EXPECT_EQ(read_file(t / "out/releases/v1/src/mod_0_link.c"), read_file(t / "releases/v1/src/mod_0.c"));
}

TEST(Optimizer, SlowDecodeCodecClassification) {
    EXPECT_TRUE(is_slow_decode_codec("bsc", {0, 0}));
    EXPECT_TRUE(is_slow_decode_codec("ppmd", {8, 64}));
    EXPECT_FALSE(is_slow_decode_codec("zpaq", {2}));
    EXPECT_TRUE(is_slow_decode_codec("zpaq", {3}));
    EXPECT_TRUE(is_slow_decode_codec("zpaq", {5}));
    EXPECT_FALSE(is_slow_decode_codec("kanzi", {6, 0}));
    EXPECT_TRUE(is_slow_decode_codec("kanzi", {7, 0}));
    EXPECT_TRUE(is_slow_decode_codec("kanzi", {9, 0}));
    EXPECT_FALSE(is_slow_decode_codec("zstd", {22, 0, 0}));
    EXPECT_FALSE(is_slow_decode_codec("lzma2", {9, 1, 0, 0}));
    EXPECT_FALSE(is_slow_decode_codec("lz4", {9}));
    EXPECT_FALSE(is_slow_decode_codec("brotli", {11, 24}));
    EXPECT_FALSE(is_slow_decode_codec("bzip2", {9}));
    EXPECT_FALSE(is_slow_decode_codec("store", {}));
}

TEST(Optimizer, SlowDecodeBlockCapSplitsHeterogeneousBlockAndRoundTrips) {
    // Three distinct regimes aligned to 512 KiB slices: text, uniform runs,
    // and incompressible noise. Independent per-slice optimization lets slice
    // 2 store raw instead of dragging a single slow-decode context block.
    Bytes raw = text(512u << 10, 91);
    const Bytes runs(512u << 10, static_cast<std::uint8_t>('A'));
    const Bytes high = noise(256u << 10, 99);
    raw.insert(raw.end(), runs.begin(), runs.end());
    raw.insert(raw.end(), high.begin(), high.end());
    const std::uint64_t cap = 512u << 10;

    config::Profile p = builtin("Maximum");
    p.dictionaries.enabled = false;
    p.optimization.analysis_depth = 1;
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "bsc");
    OptimizerConfig cfg = cfg_for(p, /*deterministic=*/true);
    cfg.slow_decode_block_cap = cap;

    BlockHint split_hint = lane("mixed");
    split_hint.allow_split = true;

    auto split_res = optimize_block(raw, split_hint, cfg, {}, /*threads=*/2);
    ASSERT_TRUE(split_res) << split_res.error().message;
    ASSERT_EQ(split_res->extra_blocks.size(), 2u);
    EXPECT_EQ(split_res->block.raw_size, cap);
    EXPECT_EQ(split_res->extra_blocks[0].raw_size, cap);
    EXPECT_EQ(split_res->extra_blocks[1].raw_size, 256u << 10);
    EXPECT_NE(split_res->decision.chosen.find("(3 blocks)"), std::string::npos) << split_res->decision.chosen;

    // Compare against the unsplit cost to verify the +0.35% size-loss guard.
    OptimizerConfig nosplit_cfg = cfg;
    nosplit_cfg.slow_decode_block_cap = 0;
    BlockHint nosplit_hint = lane("mixed");
    auto whole_res = optimize_block(raw, nosplit_hint, nosplit_cfg, {}, /*threads=*/1);
    ASSERT_TRUE(whole_res) << whole_res.error().message;
    const std::uint64_t max_allowed =
        whole_res->decision.stored_cost +
        (whole_res->decision.stored_cost * kSlowDecodeSplitMaxOverheadBps) / 10000ull;
    EXPECT_LE(split_res->decision.stored_cost, max_allowed);

    // Decode every slice independently and verify byte-exact reassembly.
    Bytes reassembled;
    auto decode_one = [&](const archive::EncodedBlock& eb) {
        archive::BlockDesc d;
        d.raw_size = eb.raw_size;
        d.stored_size = eb.payload.size();
        d.stages = eb.stages;
        d.decode_memory = eb.decode_memory;
        Bytes slice(static_cast<std::size_t>(eb.raw_size));
        ASSERT_TRUE(archive::decode_block(eb.payload, d, slice, {}));
        reassembled.insert(reassembled.end(), slice.begin(), slice.end());
    };
    decode_one(split_res->block);
    for (const auto& eb : split_res->extra_blocks)
        decode_one(eb);
    EXPECT_EQ(reassembled, raw);

    // Without allow_split, even bsc keeps one block.
    auto bsc_single = optimize_block(raw, nosplit_hint, cfg, {});
    ASSERT_TRUE(bsc_single) << bsc_single.error().message;
    EXPECT_TRUE(bsc_single->extra_blocks.empty());
    EXPECT_EQ(bsc_single->block.raw_size, raw.size());
}

TEST(Optimizer, SlowDecodeBlockCapKeepsLargeBlockWhenSmallBlockLosesSize) {
    // Two identical 640 KiB sections over a 64-symbol alphabet (entropy ~6.0
    // bits/byte, below kIncompressibleEntropy so bsc runs): one 1280 KiB bsc
    // block matches the second half against the first, while 512 KiB slices
    // separate most of the repeat and grow far beyond kSlowDecodeSplitMaxOverheadBps.
    Bytes half = noise(640u << 10, 107);
    for (auto& b : half)
        b = static_cast<std::uint8_t>('A' + (b & 0x3Fu));
    Bytes raw = half;
    raw.insert(raw.end(), half.begin(), half.end());
    const std::uint64_t cap = 512u << 10;

    config::Profile p = builtin("Maximum");
    p.dictionaries.enabled = false;
    p.optimization.analysis_depth = 1;
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "bsc");
    OptimizerConfig cfg = cfg_for(p, /*deterministic=*/true);
    cfg.slow_decode_block_cap = cap;

    BlockHint split_hint = lane("text");
    split_hint.allow_split = true;

    auto res = optimize_block(raw, split_hint, cfg, {}, /*threads=*/2);
    ASSERT_TRUE(res) << res.error().message;
    EXPECT_TRUE(res->extra_blocks.empty());
    EXPECT_EQ(res->block.raw_size, raw.size());
    EXPECT_NE(res->decision.reason.find("kept single block"), std::string::npos) << res->decision.reason;
    expect_decodes(raw, *res);
}

TEST(Optimizer, SlowDecodeBlockCapPreservesFastDecodeBlocks) {
    Bytes raw = text(512u << 10, 91);
    const Bytes runs(512u << 10, static_cast<std::uint8_t>('A'));
    const Bytes high = noise(256u << 10, 99);
    raw.insert(raw.end(), runs.begin(), runs.end());
    raw.insert(raw.end(), high.begin(), high.end());

    config::Profile p = builtin("Maximum");
    p.dictionaries.enabled = false;
    p.optimization.analysis_depth = 1;
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "zstd");
    OptimizerConfig cfg = cfg_for(p, /*deterministic=*/true);
    cfg.slow_decode_block_cap = 512u << 10;

    BlockHint split_hint = lane("mixed");
    split_hint.allow_split = true;

    auto zstd_res = optimize_block(raw, split_hint, cfg, {});
    ASSERT_TRUE(zstd_res) << zstd_res.error().message;
    EXPECT_TRUE(zstd_res->extra_blocks.empty());
    EXPECT_EQ(zstd_res->block.raw_size, raw.size());
    expect_decodes(raw, *zstd_res);
}

TEST(Optimizer, SlowDecodeBlockCapCreateRoundTripAndDeterminism) {
    TempDir t;
    const Bytes repeated = text(256u << 10, 93);
    Bytes crossing = text((12u << 20) - (100u << 10), 94);
    crossing.insert(crossing.end(), repeated.begin(), repeated.end());
    crossing.insert(crossing.end(), (1u << 20), static_cast<std::uint8_t>('x'));
    Bytes tail = repeated;
    const Bytes tail_pad = text(256u << 10, 95);
    tail.insert(tail.end(), tail_pad.begin(), tail_pad.end());
    put(t / "in/a.txt", crossing);
    put(t / "in/b.txt", tail);

    config::Profile p = builtin("Maximum");
    p.solid.block_mib = 16;
    p.dictionaries.enabled = false;
    p.deduplication.enabled = true;
    p.deduplication.chunking = "fastcdc";
    p.deduplication.average_chunk_kib = 8;
    p.optimization.analysis_depth = 1;
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "bsc");

    auto a = create(p, {t / "in"}, t / "t1.pkra", 1, true);
    auto b = create(p, {t / "in"}, t / "t4.pkra", 4, true);
    ASSERT_TRUE(a) << a.error().message;
    ASSERT_TRUE(b) << b.error().message;
    EXPECT_EQ(read_file(t / "t1.pkra"), read_file(t / "t4.pkra"));

    auto r = archive::ArchiveReader::open(t / "t4.pkra");
    ASSERT_TRUE(r) << r.error().message;
    for (const auto& ch : r->index().chunks) {
        ASSERT_LT(ch.block, r->index().blocks.size());
        const auto& blk = r->index().blocks[static_cast<std::size_t>(ch.block)];
        EXPECT_LE(ch.offset + ch.length, blk.raw_size);
    }

    ExtractOptions eo;
    eo.archive = t / "t4.pkra";
    eo.destination = t / "out";
    Progress pr;
    auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_EQ(read_file(t / "out/in/a.txt"), crossing);
    EXPECT_EQ(read_file(t / "out/in/b.txt"), tail);
}

TEST(Optimizer, SlowDecodeBlockWorthSplittingGate) {
    BlockHint empty;
    EXPECT_TRUE(slow_decode_block_worth_splitting(empty));

    BlockHint single;
    single.formats = {{"xml", 10000}};
    EXPECT_FALSE(slow_decode_block_worth_splitting(single));

    BlockHint exact_95;
    exact_95.formats = {{"text", 9500}, {"json", 500}};
    EXPECT_FALSE(slow_decode_block_worth_splitting(exact_95));

    BlockHint below_95;
    below_95.formats = {{"text", 9499}, {"json", 501}};
    EXPECT_TRUE(slow_decode_block_worth_splitting(below_95));

    BlockHint mixed;
    mixed.formats = {{"tar", 650}, {"unknown", 350}};
    EXPECT_TRUE(slow_decode_block_worth_splitting(mixed));
}

TEST(Optimizer, SlowDecodeBlockCapSkipsDominantSingleFormatBlock) {
    Bytes raw = text(512u << 10, 91);
    const Bytes runs(512u << 10, static_cast<std::uint8_t>('A'));
    const Bytes high = noise(256u << 10, 99);
    raw.insert(raw.end(), runs.begin(), runs.end());
    raw.insert(raw.end(), high.begin(), high.end());
    const std::uint64_t cap = 512u << 10;

    config::Profile p = builtin("Maximum");
    p.dictionaries.enabled = false;
    p.optimization.analysis_depth = 1;
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "bsc");
    OptimizerConfig cfg = cfg_for(p, /*deterministic=*/true);
    cfg.slow_decode_block_cap = cap;

    BlockHint single_hint = lane("text");
    single_hint.allow_split = true;
    single_hint.formats = {{"xml", raw.size()}};
    auto skipped = optimize_block(raw, single_hint, cfg, {}, /*threads=*/2);
    ASSERT_TRUE(skipped) << skipped.error().message;
    EXPECT_TRUE(skipped->extra_blocks.empty());
    EXPECT_EQ(skipped->block.raw_size, raw.size());
    EXPECT_NE(skipped->decision.reason.find("split skipped"), std::string::npos) << skipped->decision.reason;
    expect_decodes(raw, *skipped);

    BlockHint mixed_hint = lane("binary");
    mixed_hint.allow_split = true;
    mixed_hint.formats = {{"tar", 650}, {"unknown", 350}};
    auto split = optimize_block(raw, mixed_hint, cfg, {}, /*threads=*/2);
    ASSERT_TRUE(split) << split.error().message;
    ASSERT_EQ(split->extra_blocks.size(), 2u);
    EXPECT_NE(split->decision.chosen.find("(3 blocks)"), std::string::npos) << split->decision.chosen;
    Bytes reassembled;
    for (const auto* eb : {&split->block, &split->extra_blocks[0], &split->extra_blocks[1]}) {
        archive::BlockDesc d;
        d.raw_size = eb->raw_size;
        d.stored_size = eb->payload.size();
        d.stages = eb->stages;
        d.decode_memory = eb->decode_memory;
        Bytes slice(static_cast<std::size_t>(eb->raw_size));
        ASSERT_TRUE(archive::decode_block(eb->payload, d, slice, {}));
        reassembled.insert(reassembled.end(), slice.begin(), slice.end());
    }
    EXPECT_EQ(reassembled, raw);
}

TEST(Optimizer, SlowDecodeBlockCapEarlyAbortDeterminism) {
    // Repeat a 512 KiB 64-symbol block four times: whole block compresses far
    // better than independent 512 KiB slices, so the prefix exceeds +0.35%
    // before the final slice runs.
    Bytes slice = noise(512u << 10, 113);
    for (auto& b : slice)
        b = static_cast<std::uint8_t>('A' + (b & 0x3Fu));
    Bytes raw;
    raw.reserve(slice.size() * 4);
    for (int i = 0; i < 4; ++i)
        raw.insert(raw.end(), slice.begin(), slice.end());
    const std::uint64_t cap = 512u << 10;

    config::Profile p = builtin("Maximum");
    p.dictionaries.enabled = false;
    p.optimization.analysis_depth = 1;
    for (auto& [k, ms] : p.codecs)
        if (k != "store")
            ms.enabled = (k == "bsc");
    OptimizerConfig cfg = cfg_for(p, /*deterministic=*/true);
    cfg.slow_decode_block_cap = cap;

    BlockHint split_hint = lane("text");
    split_hint.allow_split = true;

    auto r1 = optimize_block(raw, split_hint, cfg, {}, /*threads=*/1);
    auto r4 = optimize_block(raw, split_hint, cfg, {}, /*threads=*/4);
    ASSERT_TRUE(r1) << r1.error().message;
    ASSERT_TRUE(r4) << r4.error().message;
    EXPECT_TRUE(r1->extra_blocks.empty());
    EXPECT_TRUE(r4->extra_blocks.empty());
    EXPECT_EQ(r1->block.payload, r4->block.payload);
    ASSERT_EQ(r1->block.stages.size(), r4->block.stages.size());
    for (std::size_t i = 0; i < r1->block.stages.size(); ++i) {
        EXPECT_EQ(r1->block.stages[i].method.id, r4->block.stages[i].method.id);
        EXPECT_EQ(r1->block.stages[i].method.version, r4->block.stages[i].method.version);
        EXPECT_EQ(r1->block.stages[i].params, r4->block.stages[i].params);
    }
    EXPECT_NE(r1->decision.reason.find("kept single block"), std::string::npos) << r1->decision.reason;
    EXPECT_NE(r4->decision.reason.find("kept single block"), std::string::npos) << r4->decision.reason;
    EXPECT_NE(r1->decision.reason.find("early"), std::string::npos) << r1->decision.reason;
    expect_decodes(raw, *r1);
}

namespace {

std::shared_ptr<const OldBlock> old_block(const archive::EncodedBlock& b) {
    return std::make_shared<const OldBlock>(OldBlock{b.stages, b.raw_size, b.payload.size(), false});
}

archive::Stage stage_of(std::string_view key, const ParamValues& v, std::uint64_t input) {
    const MethodInfo& info = Registry::instance().find(key)->info;
    return {{info.id, info.version}, serialize_params(info, v), input};
}

bool same_stages(const std::vector<archive::Stage>& a, const std::vector<archive::Stage>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const auto& x, const auto& y) {
        return x.method == y.method && x.params == y.params;
    });
}

} // namespace

TEST(Optimizer, AnUpdateTriesTheMethodOfTheOldBlockFirst) {
    const Bytes before = text(256u << 10, 21);
    Bytes after = before;
    const Bytes changed = text(4096, 22);
    std::copy(changed.begin(), changed.end(), after.begin() + 100'000);
    for (const char* name : {"Balanced", "Maximum"}) {
        OptimizerConfig cfg = cfg_for(builtin(name));
        cfg.min_recorded = 0;
        BlockHint h = lane("text");
        const auto first = optimize_block(before, h, cfg, {});
        ASSERT_TRUE(first) << first.error().message;
        ASSERT_GT(first->decision.candidates.size(), 1u) << name;

        h.origins = {{0, 100'000, old_block(first->block)},
                     {104'096, after.size() - 104'096, old_block(first->block)}};
        const auto again = optimize_block(after, h, cfg, {});
        ASSERT_TRUE(again) << again.error().message;
        EXPECT_EQ(again->decision.candidates.size(), 1u) << name;
        EXPECT_NE(again->decision.reason.find("the method of the old block"), std::string::npos)
            << again->decision.reason;
        EXPECT_EQ(again->block.stages.back().method, first->block.stages.back().method) << name;
        expect_decodes(after, *again);

        const auto four = optimize_block(after, h, cfg, {}, /*threads=*/4);
        ASSERT_TRUE(four) << four.error().message;
        EXPECT_EQ(four->block.payload, again->block.payload) << name;
    }
}

TEST(Optimizer, TheMethodOfTheOldBlockIsNotKeptWhenItPacksWorse) {
    const Bytes raw = text(256u << 10, 23);
    OptimizerConfig cfg = cfg_for(builtin("Balanced"));
    cfg.min_recorded = 0;
    BlockHint h = lane("text");
    const auto searched = optimize_block(raw, h, cfg, {});
    ASSERT_TRUE(searched) << searched.error().message;
    const auto known = old_block(searched->block);
    h.origins = {{0, raw.size(), known}};
    const auto kept = pack_as_before(raw, h, cfg, {}, 1, 0);
    ASSERT_TRUE(kept) << kept.error().message;
    ASSERT_TRUE(*kept);
    EXPECT_EQ((*kept)->block.payload, searched->block.payload);

    const auto falls_back = [&](const char* what, const BlockHint& hint, const OptimizerConfig& c) {
        const auto r = pack_as_before(raw, hint, c, {}, 1, 0);
        ASSERT_TRUE(r) << what << ": " << r.error().message;
        EXPECT_FALSE(*r) << what;
        const auto full = optimize_block(raw, hint, c, {});
        ASSERT_TRUE(full) << what << ": " << full.error().message;
        expect_decodes(raw, *full);
    };
    // 1% and 64 bytes above the size at the old block's ratio is the most that is taken.
    OldBlock smaller = *known;
    smaller.stored_size = (searched->block.payload.size() - 64) * 100 / 101 - 2;
    BlockHint worse = h;
    worse.origins[0].block = std::make_shared<const OldBlock>(smaller);
    falls_back("larger than before", worse, cfg);
    smaller.stored_size += 4;
    worse.origins[0].block = std::make_shared<const OldBlock>(smaller);
    const auto within = pack_as_before(raw, worse, cfg, {}, 1, 0);
    ASSERT_TRUE(within) << within.error().message;
    EXPECT_TRUE(*within);

    BlockHint mostly_new = h;
    mostly_new.origins[0].length = raw.size() / 2 - 1;
    falls_back("more than half is new", mostly_new, cfg);
    OptimizerConfig usual = cfg;
    usual.min_recorded = kMinRecorded;
    falls_back("a small block", h, usual);
    BlockHint with_dictionary = h;
    with_dictionary.dictionary = BlockHint::Dictionary{0, std::make_shared<const Bytes>(raw), false};
    const auto dict = pack_as_before(raw, with_dictionary, cfg, {}, 1, 0);
    ASSERT_TRUE(dict) << dict.error().message;
    EXPECT_FALSE(*dict);
}

// Anybody can have made the archive that is updated: its blocks choose among the methods, levels and filters
// that the profile would try, and its parameters reach no encoder.
TEST(Optimizer, AnOldArchiveOnlyChoosesAmongTheMethodsOfTheProfile) {
    const Bytes raw = text(256u << 10, 24);
    config::Profile p = builtin("Balanced");
    for (auto& [key, method] : p.codecs)
        method.enabled = key == "zstd" || key == "store" || key == "delta";
    OptimizerConfig cfg = cfg_for(p);
    cfg.min_recorded = 0;
    BlockHint h = lane("text");
    const auto searched = optimize_block(raw, h, cfg, {});
    ASSERT_TRUE(searched) << searched.error().message;
    ASSERT_EQ(searched->block.stages.size(), 1u);
    const auto profiles_zstd = std::find_if(cfg.candidates.begin(), cfg.candidates.end(),
                                            [](const auto& c) { return c.method->info.key == "zstd"; });
    ASSERT_NE(profiles_zstd, cfg.candidates.end());
    const std::int64_t level = profiles_zstd->params.at(0);

    const auto packed_as = [&](std::vector<archive::Stage> stages, bool reads_dependency = false) {
        // A size that any result passes: only the method decides.
        h.origins = {{0, raw.size(),
                      std::make_shared<const OldBlock>(
                          OldBlock{std::move(stages), raw.size(), raw.size() * 2, reads_dependency})}};
        auto r = pack_as_before(raw, h, cfg, {}, 1, 0);
        EXPECT_TRUE(r) << r.error().message;
        return r ? std::move(*r) : std::nullopt;
    };
    const auto n = raw.size();
    // The largest window, which no block here needs, does not reach the encoder.
    const auto wide = packed_as({stage_of("zstd", {level, 31, 1}, n)});
    ASSERT_TRUE(wide);
    EXPECT_TRUE(same_stages(wide->block.stages, searched->block.stages));
    EXPECT_EQ(wide->block.decode_memory, searched->block.decode_memory);
    EXPECT_EQ(wide->block.payload, searched->block.payload);

    EXPECT_FALSE(packed_as({stage_of("zstd", {level + 1, 0, 0}, n)})) << "another level";
    EXPECT_FALSE(packed_as({stage_of("lzma2", default_params(Registry::instance().find("lzma2")->info), n)}))
        << "a method that the profile does not have";
    EXPECT_FALSE(packed_as({stage_of("zstd", {level, 0, 0}, n)}, true)) << "a block that reads a dictionary";
    EXPECT_FALSE(packed_as({})) << "no stage";
    auto broken = stage_of("zstd", {level, 0, 0}, n);
    broken.params.clear();
    EXPECT_FALSE(packed_as({broken})) << "no parameters";
    broken.params.assign(20, 0xFF);
    EXPECT_FALSE(packed_as({broken})) << "parameters out of range";
    auto newer = stage_of("zstd", {level, 0, 0}, n);
    ++newer.method.version;
    EXPECT_FALSE(packed_as({newer})) << "another version";
    EXPECT_FALSE(packed_as({archive::Stage{{0xFFFE, 1}, {}, n}})) << "an unknown method";

    const auto zstd = stage_of("zstd", {level, 0, 0}, n);
    const auto delta = stage_of("delta", {4}, n);
    const auto filtered = packed_as({delta, zstd});
    ASSERT_TRUE(filtered);
    EXPECT_EQ(filtered->block.stages.size(), 2u);
    expect_decodes(raw, *filtered);
    EXPECT_FALSE(packed_as({delta, delta, zstd})) << "a chain that the profile does not build";
    EXPECT_FALSE(packed_as({zstd, zstd})) << "a codec as a filter";
    EXPECT_FALSE(packed_as({delta})) << "a filter as a codec";
    EXPECT_FALSE(packed_as({stage_of("byte-shuffle", {4}, n), zstd})) << "a filter that is not enabled";
}

TEST(Optimizer, ABlockThatWasCutIsCutAgainWithTheMethodOfEachPart) {
    constexpr std::uint64_t cap = 128u << 10;
    Bytes raw = text(2 * cap, 25);
    const Bytes tail = noise(cap / 2, 26);
    raw.insert(raw.end(), tail.begin(), tail.end());
    config::Profile p = builtin("Maximum");
    p.dictionaries.enabled = false;
    for (auto& [key, method] : p.codecs)
        method.enabled = key == "bsc" || key == "zstd" || key == "store";
    OptimizerConfig cfg = cfg_for(p);
    cfg.min_recorded = 0;
    cfg.slow_decode_block_cap = 0;
    BlockHint part = lane("text");
    const Bytes first(raw.begin(), raw.begin() + cap);
    const auto old = optimize_block(first, part, cfg, {});
    ASSERT_TRUE(old) << old.error().message;

    cfg.slow_decode_block_cap = cap;
    BlockHint h = lane("text");
    h.allow_split = true;
    h.origins = {{0, 2 * cap, old_block(old->block)}};
    const auto r = pack_as_before(raw, h, cfg, {}, 1, 0);
    ASSERT_TRUE(r) << r.error().message;
    ASSERT_FALSE(*r) << "the noise at the end packs worse than the old block did";

    raw.resize(2 * cap + cap / 2);
    std::copy(first.begin(), first.begin() + cap / 2, raw.begin() + 2 * cap);
    h.origins = {{0, raw.size(), old_block(old->block)}};
    const auto one = pack_as_before(raw, h, cfg, {}, 1, 0);
    const auto four = pack_as_before(raw, h, cfg, {}, 4, 0);
    ASSERT_TRUE(one && four);
    ASSERT_TRUE(*one && *four);
    ASSERT_EQ((*one)->extra_blocks.size(), 2u);
    EXPECT_EQ((*one)->block.raw_size, cap);
    EXPECT_EQ((*one)->extra_blocks[1].raw_size, cap / 2);
    EXPECT_NE((*one)->decision.reason.find("cut into 3 blocks"), std::string::npos)
        << (*one)->decision.reason;
    Bytes back;
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& b = i == 0 ? (*one)->block : (*one)->extra_blocks[i - 1];
        const auto& c = i == 0 ? (*four)->block : (*four)->extra_blocks[i - 1];
        EXPECT_EQ(b.payload, c.payload) << i;
        EXPECT_EQ(b.stages.back().method, old->block.stages.back().method) << i;
        archive::BlockDesc d;
        d.raw_size = b.raw_size;
        d.stored_size = b.payload.size();
        d.stages = b.stages;
        d.decode_memory = b.decode_memory;
        Bytes piece(static_cast<std::size_t>(b.raw_size));
        ASSERT_TRUE(archive::decode_block(b.payload, d, piece, {}));
        back.insert(back.end(), piece.begin(), piece.end());
    }
    EXPECT_EQ(back, raw);
}

// Letters without meaning, and copies of them in which one of 200 is another.
Bytes versions(std::size_t part, std::size_t copies) {
    std::mt19937 g(11);
    Bytes b(part * copies);
    for (std::size_t i = 0; i < part; ++i)
        b[i] = static_cast<std::uint8_t>(i % 80 == 79 ? '\n' : ' ' + (g() >> 8) % 64);
    for (std::size_t i = part; i < b.size(); ++i)
        b[i] = b[i - part];
    for (std::size_t i = part; i < b.size(); i += 1 + g() % 400)
        b[i] = '~';
    return b;
}

// A block grows when an eighth of its second half was in its first.
TEST(GrownBlocks, RepeatsAreLookedForInTheFirstHalf) {
    EXPECT_TRUE(packer::engine::detail::repeats_far(versions(1u << 20, 2)));
    EXPECT_FALSE(packer::engine::detail::repeats_far(versions(2u << 20, 1)));
    EXPECT_FALSE(packer::engine::detail::repeats_far({}));
    EXPECT_FALSE(packer::engine::detail::repeats_far(
        Bytes(2u << 20, 7)));             // the codec sees that without a larger block
    Bytes little = versions(2u << 20, 1); // a sixteenth
    std::copy_n(little.begin(), 64u << 10, little.end() - (64u << 10));
    EXPECT_FALSE(packer::engine::detail::repeats_far(little));
    std::copy_n(little.begin(), 256u << 10, little.end() - (256u << 10)); // a quarter
    EXPECT_TRUE(packer::engine::detail::repeats_far(little));
    Bytes frames = versions(2u << 20, 1); // the same 64 KiB, which are never far
    for (std::size_t at = 64u << 10; at < frames.size(); at += 64u << 10)
        std::copy_n(frames.begin(), 64u << 10, frames.begin() + static_cast<std::ptrdiff_t>(at));
    EXPECT_FALSE(packer::engine::detail::repeats_far(frames));
}

// Its samples do not show the repeats it was grown for.
TEST(GrownBlocks, GetNoLz4AndLookFarBackWithZstd) {
    config::Profile p = builtin("Quick");
    p.codecs["lz4"].enabled = true;
    p.codecs["zstd"].params["long"] = 0;
    const Bytes raw = text(512u << 10);
    for (const std::uint64_t grown : {0u, 40u << 20, 64u << 20}) {
        BlockHint h = lane("text");
        h.grown = grown;
        const auto r = optimize_block(raw, h, cfg_for(p), {});
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(r->decision.chosen.starts_with("lz4"), grown == 0) << r->decision.chosen;
        if (grown == 0)
            continue;
        const auto& info = Registry::instance().find("zstd")->info;
        const auto params = parse_params(info, r->block.stages.back().params);
        ASSERT_TRUE(params) << r->decision.chosen;
        EXPECT_EQ(params->at(*param_index(info, "long")), grown > (48u << 20) ? 1 : 0);
    }
}

// Files that are versions of each other share a block that is larger than the
// profile's, with any number of threads and within the limits of the profile.
TEST(GrownBlocks, VersionsShareABlock) {
    packer::testsupport::TempDir t("grown-blocks");
    constexpr std::size_t kPart = 12u << 20, kCopies = 6;
    put(t / "in/programs.txt", versions(kPart, kCopies));
    config::Profile p = builtin("Balanced");
    p.codecs["lzma2"].enabled = false;
    p.codecs["lz4"].enabled = false;
    p.codecs["zstd"].params["level"] = 1;
    unsigned archives = 0;
    const auto blocks = [&](const config::Profile& profile, unsigned threads) {
        const auto x = t.path() / std::format("{}.pkra", archives++);
        const auto c = create(profile, {t / "in"}, x, threads, true);
        EXPECT_TRUE(c) << c.error().message;
        const auto r = archive::ArchiveReader::open(x);
        EXPECT_TRUE(r) << r.error().message;
        std::vector<std::uint64_t> sizes;
        for (const auto& b : r->index().blocks)
            sizes.push_back(b.raw_size);
        return std::pair{sizes, stdfs::file_size(x)};
    };
    const auto one = blocks(p, 1);
    EXPECT_EQ(one.first, std::vector<std::uint64_t>{kPart * kCopies});
    EXPECT_LT(one.second, kPart * 5 / 4);
    EXPECT_EQ(blocks(p, 4), one);
    p.resources.max_decode_memory_mib = 100;
    const auto limited = blocks(p, 4);
    EXPECT_GE(limited.first.size(), 3u);
    for (const auto size : limited.first)
        EXPECT_LE(size, 32u << 20);
    EXPECT_GT(limited.second, one.second * 2);
}
