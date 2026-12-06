// Deduplication (Section 12, D-0034): chunk boundaries are content-defined
// and independent of how a stream is fed; identical files share one stream;
// repeated chunks are stored once within the configured scope, also after
// shifts; archives restore bit-exactly and stay deterministic.
#include "archive/format.hpp"
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "engine/analyze.hpp"
#include "engine/create.hpp"
#include "engine/dedup.hpp"
#include "engine/extract.hpp"
#include "engine/inspect.hpp"
#include "engine/verify.hpp"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <set>
#include <string>

using namespace packer;
using namespace packer::engine;
using namespace packer::testdata;
namespace stdfs = std::filesystem;

namespace {

Bytes random_bytes(std::size_t n, std::uint64_t seed) {
    std::mt19937_64 g(seed);
    Bytes b(n);
    for (auto& c : b)
        c = static_cast<std::uint8_t>(g());
    return b;
}

Bytes concat(std::initializer_list<ByteSpan> parts) {
    Bytes out;
    for (const auto p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

Bytes jpeg() {
    return read_file(stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg/baseline-444.jpg");
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-dd-" + std::to_string(rd()) + std::to_string(rd()));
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

config::Profile builtin(std::string_view name) {
    return *config::find_builtin(name);
}

// Balanced without compression, so archive sizes show what deduplication stores.
config::Profile stored(std::string chunking, std::uint32_t avg_kib = 16, std::string scope = "archive") {
    config::Profile p = builtin("Balanced");
    EXPECT_TRUE(config::select_single_codec(p, "store"));
    p.deduplication.chunking = std::move(chunking);
    p.deduplication.average_chunk_kib = avg_kib;
    p.deduplication.scope = std::move(scope);
    return p;
}

Result<CreateReport> create(const config::Profile& p, const stdfs::path& in, const stdfs::path& out,
                            unsigned threads = 0, bool deterministic = true) {
    CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = p;
    o.threads = threads;
    o.deterministic = deterministic;
    Progress pr;
    return create_archive(o, pr);
}

void restores(const stdfs::path& archive, const stdfs::path& in, const stdfs::path& out) {
    Progress pr;
    auto v = verify_archive(archive, {}, pr);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->problems.empty());
    ExtractOptions eo;
    eo.archive = archive;
    eo.destination = out;
    auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const auto& e : stdfs::recursive_directory_iterator(in)) {
        if (!e.is_regular_file())
            continue;
        const auto rel = stdfs::relative(e.path(), in.parent_path());
        EXPECT_EQ(read_file(out / rel), read_file(e.path())) << rel.string();
    }
}

ArchiveSummary summary(const stdfs::path& archive) {
    auto r = archive::ArchiveReader::open(archive);
    EXPECT_TRUE(r) << r.error().message;
    return r ? summarize(*r) : ArchiveSummary{};
}

std::set<Digest256> chunk_digests(ByteSpan data, Chunking kind, ChunkSizes sizes) {
    std::set<Digest256> out;
    std::size_t at = 0;
    for (const std::size_t end : chunk_boundaries(data, kind, sizes)) {
        out.insert(Blake3::hash(data.subspan(at, end - at)));
        at = end;
    }
    return out;
}

constexpr ChunkSizes kCdc16{4096, 16384, 65536};

} // namespace

TEST(Chunking, BoundariesDoNotDependOnHowTheStreamIsFed) {
    const Bytes data = random_bytes(3u << 20, 1);
    for (const Chunking kind : {Chunking::fastcdc, Chunking::fixed}) {
        const ChunkSizes sizes = kind == Chunking::fixed ? ChunkSizes{20000, 20000, 20000} : kCdc16;
        const auto whole = chunk_boundaries(data, kind, sizes);
        std::mt19937 g(7);
        Chunker c(kind, sizes);
        std::vector<std::size_t> fed;
        std::size_t at = 0;
        while (at < data.size()) {
            ByteSpan piece =
                ByteSpan(data).subspan(at, std::min<std::size_t>(data.size() - at, 1 + g() % 70000));
            while (!piece.empty()) {
                const auto s = c.scan(piece);
                at += s.consumed;
                piece = piece.subspan(s.consumed);
                if (s.cut)
                    fed.push_back(at);
            }
        }
        if (fed.empty() || fed.back() != data.size())
            fed.push_back(data.size());
        EXPECT_EQ(fed, whole) << chunking_name(kind);
    }
}

TEST(Chunking, FastCdcSizesStayWithinBoundsNearTheAverage) {
    const Bytes data = random_bytes(16u << 20, 2);
    const auto ends = chunk_boundaries(data, Chunking::fastcdc, kCdc16);
    std::size_t at = 0;
    for (std::size_t i = 0; i < ends.size(); ++i) {
        const std::size_t len = ends[i] - at;
        EXPECT_LE(len, kCdc16.max);
        if (i + 1 < ends.size()) {
            EXPECT_GE(len, kCdc16.min);
        }
        at = ends[i];
    }
    const double mean = static_cast<double>(data.size()) / static_cast<double>(ends.size());
    // Normalized chunking with a quarter-average minimum: about 1.14 x avg.
    EXPECT_GT(mean, 1.0 * kCdc16.avg);
    EXPECT_LT(mean, 1.3 * kCdc16.avg);
}

TEST(Chunking, FastCdcResynchronizesAfterAnInsertionFixedDoesNot) {
    const Bytes a = random_bytes(4u << 20, 3);
    const Bytes ins = random_bytes(100, 4);
    const ByteSpan as(a);
    const Bytes b = concat({as.first(1u << 20), ins, as.subspan(1u << 20)});
    auto shared_fraction = [&](Chunking kind, ChunkSizes sizes) {
        const auto x = chunk_digests(a, kind, sizes), y = chunk_digests(b, kind, sizes);
        std::size_t common = 0;
        for (const auto& d : y)
            common += x.contains(d) ? 1 : 0;
        return static_cast<double>(common) / static_cast<double>(y.size());
    };
    EXPECT_GT(shared_fraction(Chunking::fastcdc, kCdc16), 0.95);
    EXPECT_LT(shared_fraction(Chunking::fixed, {16384, 16384, 16384}), 0.3);
}

TEST(Dedup, IdenticalFilesShareOneStream) {
    TempDir t;
    const Bytes x = random_bytes(300000, 5);
    put(t / "in/a.bin", x);
    put(t / "in/sub/b.bin", x);
    put(t / "in/sub/c.bin", x);
    put(t / "in/d.bin", random_bytes(300000, 6)); // same size, different content
    for (const char* chunking : {"whole-file", "fastcdc", "fixed"}) {
        SCOPED_TRACE(chunking);
        const stdfs::path out = t / (std::string(chunking) + ".pkra").c_str();
        auto c = create(stored(chunking), t / "in", out);
        ASSERT_TRUE(c) << c.error().message;
        EXPECT_EQ(c->dedup.shared_streams, 2u);
        EXPECT_EQ(c->dedup.shared_stream_bytes, 600000u);
        EXPECT_LT(c->archive_bytes, 2 * 300000u + 20000u);
        auto r = archive::ArchiveReader::open(out);
        ASSERT_TRUE(r);
        std::set<std::uint64_t> streams;
        for (const auto& e : r->index().entries)
            if (e.type == archive::EntryType::file)
                streams.insert(e.stream);
        EXPECT_EQ(streams.size(), 2u);
        EXPECT_EQ(summary(out).shared_stream_refs, 2u);
        restores(out, t / "in", t / (std::string("out-") + chunking).c_str());
    }
}

TEST(Dedup, ShiftedContentIsStoredOnceWithContentDefinedChunks) {
    TempDir t;
    const Bytes a = random_bytes(2u << 20, 7);
    const ByteSpan as(a);
    put(t / "in/a.bin", a);
    put(t / "in/b.bin",
        concat({random_bytes(1000, 8), as.first(1u << 20), random_bytes(333, 9), as.subspan(1u << 20)}));
    auto cdc = create(stored("fastcdc"), t / "in", t / "cdc.pkra");
    auto fixed = create(stored("fixed"), t / "in", t / "fixed.pkra");
    config::Profile off = stored("fastcdc");
    off.deduplication.enabled = false;
    auto none = create(off, t / "in", t / "none.pkra");
    ASSERT_TRUE(cdc && fixed && none);
    EXPECT_GT(cdc->dedup.duplicate_chunk_bytes, (2u << 20) * 9 / 10);
    EXPECT_LT(fixed->dedup.duplicate_chunk_bytes, cdc->dedup.duplicate_chunk_bytes / 4);
    EXPECT_EQ(none->dedup.duplicate_chunks, 0u);
    EXPECT_TRUE(none->dedup.strategy.empty());
    EXPECT_LT(cdc->archive_bytes, (2u << 20) + 200000u);
    EXPECT_GT(none->archive_bytes, 2u * (2u << 20));
    // Repeats are chunk descriptors over the earlier copy's block bytes.
    const auto s = summary(t / "cdc.pkra");
    EXPECT_GT(s.duplicate_chunk_refs, 0u);
    EXPECT_EQ(s.duplicate_chunk_bytes, cdc->dedup.duplicate_chunk_bytes);
    EXPECT_EQ(summary(t / "none.pkra").duplicate_chunk_bytes, 0u);
    restores(t / "cdc.pkra", t / "in", t / "out-cdc");
    restores(t / "fixed.pkra", t / "in", t / "out-fixed");
}

TEST(Dedup, AnalyzeEstimatesRepeatedChunks) {
    // analyze removes repeated chunks from its samples as create stores
    // them, also against earlier samples (here: a text lane and a binary
    // lane sharing content, so the repeat is between blocks).
    TempDir t;
    Bytes a = random_bytes(1u << 20, 31);
    for (auto& c : a)
        c = static_cast<std::uint8_t>('a' + (c & 15));
    const ByteSpan as(a);
    put(t / "in/a.txt", a);
    put(t / "in/b.txt",
        concat({random_bytes(700, 32), as.first(600000), random_bytes(900, 33), as.subspan(600000)}));
    put(t / "in/c.bin", concat({Bytes{0x7f, 'E', 'L', 'F', 2, 1, 1, 0}, as.first(300000)}));
    config::Profile p = builtin("Balanced");
    p.deduplication.average_chunk_kib = 16;
    engine::AnalyzeOptions o;
    o.inputs = {t / "in"};
    o.profiles = {p};
    o.sample_budget = 32ull << 20;
    Progress pr;
    auto e = engine::analyze_inputs(o, pr);
    ASSERT_TRUE(e) << e.error().message;
    // analyze_inputs models standard (non-deterministic) creation with timestamps preserved (D-0088).
    auto c = create(p, t / "in", t / "x.pkra", 0, false);
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_GT(c->dedup.duplicate_chunk_bytes, (1u << 20) * 8 / 10 + 250000u);
    const auto& est = e->estimates[0];
    EXPECT_NE(est.basis.find("repeated chunks removed"), std::string::npos) << est.basis;
    EXPECT_LE(est.size_low, c->archive_bytes);
    EXPECT_GE(est.size_high, c->archive_bytes);
    EXPECT_LT(std::abs(static_cast<double>(est.size_expected) - static_cast<double>(c->archive_bytes)),
              0.03 * static_cast<double>(c->archive_bytes))
        << est.size_expected << " vs " << c->archive_bytes;
}

TEST(Dedup, FileScopeFindsRepeatsInsideOneFileOnly) {
    TempDir t;
    const Bytes x = random_bytes(1u << 20, 10);
    put(t / "in/twice.bin", concat({x, x}));
    put(t / "in/copy.bin", x);
    auto c = create(stored("fastcdc", 16, "file"), t / "in", t / "f.pkra");
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_GT(c->dedup.duplicate_chunk_bytes, (1u << 20) * 9 / 10);
    EXPECT_LT(c->dedup.duplicate_chunk_bytes, (1u << 20) + 100000u);
    EXPECT_EQ(c->dedup.shared_streams, 0u);
    EXPECT_GT(c->archive_bytes, 2u * (1u << 20));
    restores(t / "f.pkra", t / "in", t / "out");
}

TEST(Dedup, GroupScopeKeepsEachContentGroupSelfContained) {
    TempDir t;
    const Bytes x = random_bytes(500000, 11);
    put(t / "in/a.bin", x);
    put(t / "in/b.dat", x); // routed to a lane of its own by the format rule
    for (const char* scope : {"archive", "group"}) {
        SCOPED_TRACE(scope);
        config::Profile p = stored("fastcdc", 16, scope);
        p.format_rules.push_back({"*.dat", "store"});
        const stdfs::path out = t / (std::string(scope) + ".pkra").c_str();
        auto c = create(p, t / "in", out);
        ASSERT_TRUE(c) << c.error().message;
        const bool group = std::string_view(scope) == "group";
        EXPECT_EQ(c->dedup.shared_streams, group ? 0u : 1u);
        if (group) {
            EXPECT_GT(c->archive_bytes, 2u * 500000u);
            // Every stream's chunks lie in blocks of one lane only.
            auto r = archive::ArchiveReader::open(out);
            ASSERT_TRUE(r);
            EXPECT_GE(r->index().blocks.size(), 2u);
            for (const auto& s : r->index().streams) {
                std::set<std::uint64_t> blocks;
                for (const auto& rg : s.chunks)
                    for (std::uint64_t k = rg.first; k < rg.first + rg.count; ++k)
                        blocks.insert(r->index().chunks[static_cast<std::size_t>(k)].block);
                EXPECT_EQ(blocks.size(), 1u);
            }
        } else {
            EXPECT_LT(c->archive_bytes, 500000u + 20000u);
        }
        restores(out, t / "in", t / (std::string("out-") + scope).c_str());
    }
}

TEST(Dedup, DuplicateDocumentsAndEmbeddedResourcesAreStoredOnce) {
    // Two copies of one document share its derived stream (the transform is
    // not run again); a different document embedding the same image shares
    // the image's part.
    TempDir t;
    const Bytes doc =
        zip_file({{"word/document.xml", random_bytes(3000, 12), true}, {"media/a.jpeg", jpeg(), true}});
    put(t / "in/one.docx", doc);
    put(t / "in/copy.docx", doc);
    put(t / "in/other.docx",
        zip_file({{"word/document.xml", random_bytes(4000, 13), true}, {"img.jpeg", jpeg(), true}}));
    const config::Profile p = builtin("Balanced");
    auto c = create(p, t / "in", t / "d.pkra");
    ASSERT_TRUE(c) << c.error().message;
    config::Profile off = p;
    off.deduplication.enabled = false;
    auto n = create(off, t / "in", t / "n.pkra");
    ASSERT_TRUE(n) << n.error().message;
    EXPECT_GE(c->dedup.shared_streams, 2u); // the copy, and the image inside the other document
    std::size_t applied_with = 0, applied_without = 0;
    for (const auto& r : c->transforms)
        applied_with += r.applied ? 1 : 0;
    for (const auto& r : n->transforms)
        applied_without += r.applied ? 1 : 0;
    EXPECT_LT(applied_with, applied_without);
    EXPECT_LT(c->archive_bytes, n->archive_bytes);
    restores(t / "d.pkra", t / "in", t / "out");
}

TEST(Dedup, InBlockRepeatsTheCodecReachesAreLeftToIt) {
    TempDir t;
    // 4 bits per byte: compressible, so the block is given to the codec.
    Bytes a = random_bytes(1u << 20, 21);
    for (auto& c : a)
        c = static_cast<std::uint8_t>('a' + (c & 15));
    put(t / "in/a.txt", concat({a, random_bytes(1000, 22), a}));
    // Incompressible bytes are referenced whatever the reach: the optimizer
    // stores such blocks without trying a codec.
    const Bytes r = random_bytes(256u << 10, 23);
    put(t / "in/r.bin", concat({r, r}));
    auto lzma2 = [](std::int64_t dict_log) {
        config::Profile p = builtin("Balanced");
        EXPECT_TRUE(config::select_single_codec(p, "lzma2"));
        p.codecs["lzma2"].params["preset"] = 1;
        p.codecs["lzma2"].params["dict_log"] = dict_log;
        p.deduplication.average_chunk_kib = 16;
        p.solid.group_by_type = false; // one block for both files
        return p;
    };
    // A 2 MiB dictionary reaches the text's copy 1 MiB back, so LZMA2
    // matches it; a 512 KiB dictionary does not, so that repeat becomes
    // chunk descriptors too.
    auto near = create(lzma2(21), t / "in", t / "near.pkra");
    auto far = create(lzma2(19), t / "in", t / "far.pkra");
    ASSERT_TRUE(near && far);
    EXPECT_NE(near->dedup.strategy.find("2048 KiB of a block left to its codec"), std::string::npos)
        << near->dedup.strategy;
    EXPECT_GT(near->dedup.duplicate_chunk_bytes, 100u << 10); // the random repeat only
    EXPECT_LT(near->dedup.duplicate_chunk_bytes, 256u << 10);
    EXPECT_GT(far->dedup.duplicate_chunk_bytes, near->dedup.duplicate_chunk_bytes + (512u << 10));
    // Either way each repeat costs almost nothing.
    EXPECT_LT(near->archive_bytes, (256u << 10) + (1u << 20) * 6 / 10);
    EXPECT_LT(far->archive_bytes, (256u << 10) + (1u << 20) * 6 / 10);
    restores(t / "near.pkra", t / "in", t / "out-near");
    restores(t / "far.pkra", t / "in", t / "out-far");
}

TEST(Dedup, OutputIsIndependentOfThreads) {
    TempDir t;
    const Bytes a = random_bytes(3u << 20, 14);
    const ByteSpan as(a);
    put(t / "in/a.bin", a);
    put(t / "in/b.bin", concat({as.subspan(5000), as.first(5000)}));
    put(t / "in/c.txt", Bytes(200000, 'z'));
    config::Profile p = builtin("Balanced");
    p.deduplication.average_chunk_kib = 8;
    p.solid.block_mib = 1; // chunks cross block boundaries
    auto one = create(p, t / "in", t / "one.pkra", 1);
    auto many = create(p, t / "in", t / "many.pkra", 4);
    ASSERT_TRUE(one && many);
    EXPECT_GT(one->dedup.duplicate_chunks, 0u);
    EXPECT_EQ(read_file(t / "one.pkra"), read_file(t / "many.pkra"));
    restores(t / "one.pkra", t / "in", t / "out");
}

TEST(DedupProfile, SchemaThreeDocumentsGetTheDefaults) {
    auto r = config::parse_profile(
        R"({"schema_version":3,"profile_name":"v3","deduplication":{"enabled":true,"chunking":"fixed","average_chunk_kib":32,"similarity_detection":false}})");
    ASSERT_TRUE(r) << r.error().message;
    ASSERT_EQ(r->migrations.size(), 4u); // 3 -> 4 -> 5 -> 6 -> 7
    EXPECT_TRUE(r->issues.empty());
    const auto& d = r->profile.deduplication;
    EXPECT_EQ(d.chunking, "fixed");
    EXPECT_EQ(d.average_chunk_kib, 32u);
    EXPECT_EQ(d.scope, "archive");
    EXPECT_EQ(d.similarity_threshold, 50u);
    EXPECT_EQ(d.max_delta_depth, 2u);
    EXPECT_TRUE(r->profile.dictionaries.enabled);
    EXPECT_EQ(r->profile.dictionaries.size_kib, 112u);
    EXPECT_EQ(r->profile.dictionaries.training_effort, 2u);
}

TEST(DedupProfile, EveryKeyRoundTripsAndInvalidValuesAreRejected) {
    config::Profile p = builtin("Custom");
    p.deduplication = {true, "whole-file", 128, "group", true, 70, 3};
    p.dictionaries = {false, 64, 3};
    auto back = config::parse_profile(config::profile_to_json(p));
    ASSERT_TRUE(back);
    back->profile.builtin = p.builtin;
    EXPECT_EQ(back->profile, p);
    EXPECT_FALSE(config::has_errors(config::validate_profile(p)));
    auto rejected = [&](auto change, const char* key) {
        config::Profile q = builtin("Custom");
        change(q);
        const auto issues = config::validate_profile(q);
        return std::any_of(issues.begin(), issues.end(), [&](const config::Issue& i) {
            return i.path == key && i.severity == config::Severity::error;
        });
    };
    EXPECT_TRUE(
        rejected([](config::Profile& q) { q.deduplication.chunking = "rabin"; }, "deduplication.chunking"));
    EXPECT_TRUE(
        rejected([](config::Profile& q) { q.deduplication.scope = "volume"; }, "deduplication.scope"));
    EXPECT_TRUE(rejected([](config::Profile& q) { q.deduplication.average_chunk_kib = 2; },
                         "deduplication.average_chunk_kib"));
    EXPECT_TRUE(rejected([](config::Profile& q) { q.deduplication.similarity_threshold = 0; },
                         "deduplication.similarity_threshold"));
    EXPECT_TRUE(rejected([](config::Profile& q) { q.deduplication.max_delta_depth = 9; },
                         "deduplication.max_delta_depth"));
    EXPECT_TRUE(
        rejected([](config::Profile& q) { q.dictionaries.size_kib = 2048; }, "dictionaries.size_kib"));
    EXPECT_TRUE(rejected([](config::Profile& q) { q.dictionaries.training_effort = 0; },
                         "dictionaries.training_effort"));
}
