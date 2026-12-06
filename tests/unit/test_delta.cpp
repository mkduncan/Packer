// Similarity detection and delta coding (Section 12, D-0036): sketches
// estimate resemblance, a stream similar to an earlier one is coded against
// it in a block of its own when the quick test shows savings, chains stay
// within max_delta_depth, a base the solid block's codec reaches is left to
// it, output is deterministic, and every file is restored bit-exactly.
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/dedup.hpp"
#include "engine/extract.hpp"
#include "engine/inspect.hpp"
#include "engine/verify.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <random>
#include <string>

using namespace packer;
using namespace packer::engine;
namespace stdfs = std::filesystem;

namespace {

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ =
            stdfs::temp_directory_path() / ("packer-delta-" + std::to_string(rd()) + std::to_string(rd()));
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

// Record-like text with random 16-character identifiers: compressible, but
// every identifier is new, so only an earlier copy of the same text helps.
std::string records(std::size_t bytes, std::uint64_t seed) {
    static constexpr char kAlnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::mt19937_64 g(seed);
    std::string s;
    for (std::uint64_t n = 0; s.size() < bytes; ++n) {
        s += "record " + std::to_string(n) + " id=";
        for (int i = 0; i < 16; ++i)
            s += kAlnum[g() % 36];
        s += " value=" + std::to_string(g() % 100000) + "\n";
    }
    s.resize(bytes);
    return s;
}

// `s` with one byte changed every `every` bytes (position varies), so every
// content-defined chunk of 8 KiB on average differs from the original.
std::string edited(std::string s, std::size_t every, std::uint64_t seed) {
    std::mt19937_64 g(seed);
    for (std::size_t at = 0; at + every <= s.size(); at += every)
        s[at + g() % every] = static_cast<char>('#' + g() % 8);
    return s;
}

ByteSpan span(const std::string& s) {
    return ByteSpan(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

// Balanced in 1 MiB blocks (solid compression off), similarity on or off.
config::Profile delta_profile(bool similarity) {
    config::Profile p = *config::find_builtin("Balanced");
    p.solid.enabled = false;
    p.deduplication.similarity_detection = similarity;
    return p;
}

Result<CreateReport> create(const config::Profile& p, const stdfs::path& in, const stdfs::path& out,
                            unsigned threads = 0) {
    CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = p;
    o.threads = threads;
    o.deterministic = true;
    Progress pr;
    return create_archive(o, pr);
}

std::string notes(const CreateReport& r) {
    std::string s;
    for (const auto& n : r.deltas.notes)
        s += n + "\n";
    return s;
}

// The longest chain of blocks that read a delta base or dictionary, from
// the archive's index.
std::uint32_t longest_chain(const stdfs::path& archive) {
    auto r = archive::ArchiveReader::open(archive);
    EXPECT_TRUE(r) << r.error().message;
    if (!r)
        return 0;
    const archive::Index& x = r->index();
    std::function<std::uint32_t(std::uint64_t)> block_depth = [&](std::uint64_t b) -> std::uint32_t {
        std::uint32_t d = 0;
        for (const auto s : x.blocks[static_cast<std::size_t>(b)].dependencies)
            for (const auto& c : x.streams[static_cast<std::size_t>(s)].chunks)
                for (std::uint64_t k = c.first; k < c.first + c.count; ++k)
                    d = std::max(d, 1 + block_depth(x.chunks[static_cast<std::size_t>(k)].block));
        return d;
    };
    std::uint32_t best = 0;
    for (std::uint64_t b = 0; b < x.blocks.size(); ++b)
        best = std::max(best, block_depth(b));
    return best;
}

void expect_restored(const stdfs::path& archive, const stdfs::path& in, const stdfs::path& out,
                     const std::vector<std::string>& names) {
    Progress pr;
    auto v = verify_archive(archive, {}, pr);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->problems.empty());
    ExtractOptions eo;
    eo.archive = archive;
    eo.destination = out;
    auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const auto& n : names)
        EXPECT_EQ(read_file(out / in.filename() / n), read_file(in / n)) << n;
}

} // namespace

TEST(Similarity, SketchEstimatesResemblance) {
    const std::string a = records(1u << 20, 1);
    const Sketch sa = similarity_sketch(span(a));
    EXPECT_EQ(sa.size(), kSketchSize);
    EXPECT_TRUE(std::is_sorted(sa.begin(), sa.end()));
    EXPECT_EQ(resemblance(sa, sa), 100u);
    // Scattered one-byte edits change only the features near them.
    const auto edits = resemblance(sa, similarity_sketch(span(edited(a, 4096, 2))));
    EXPECT_GE(edits, 75u);
    EXPECT_LT(edits, 100u);
    // An insertion at the front shifts every anchor and changes none.
    EXPECT_GE(resemblance(sa, similarity_sketch(span("inserted " + a))), 95u);
    // Unrelated content of the same kind shares (almost) nothing.
    EXPECT_LE(resemblance(sa, similarity_sketch(span(records(1u << 20, 3)))), 5u);
    EXPECT_TRUE(similarity_sketch({}).empty());
    EXPECT_EQ(resemblance({}, {}), 0u);
}

TEST(Similarity, ScatteredEditsAreDeltaCoded) {
    TempDir t;
    const std::string base = records(900u << 10, 11);
    std::vector<std::string> names;
    for (int i = 0; i < 4; ++i) {
        names.push_back("v" + std::to_string(i) + ".txt");
        put(t / "in" / names.back(), i == 0 ? base : edited(base, 4096, 20 + i));
    }
    auto on = create(delta_profile(true), t / "in", t / "on.pkra");
    ASSERT_TRUE(on) << on.error().message;
    auto off = create(delta_profile(false), t / "in", t / "off.pkra");
    ASSERT_TRUE(off) << off.error().message;
    EXPECT_EQ(on->deltas.similar, 3u) << notes(*on);
    EXPECT_EQ(on->deltas.stored, 3u) << notes(*on);
    EXPECT_EQ(on->deltas.blocks_using, 3u) << notes(*on);
    EXPECT_EQ(on->deltas.stored_bytes, 3u * base.size());
    EXPECT_EQ(off->deltas.similar, 0u);
    EXPECT_TRUE(off->deltas.notes.empty());
    // Chunk deduplication finds nothing to share (every chunk is edited);
    // the deltas store about one copy plus the edits.
    EXPECT_LT(on->archive_bytes * 2, off->archive_bytes) << on->archive_bytes << " vs " << off->archive_bytes;
    std::size_t delta_decisions = 0;
    for (const auto& d : on->decisions) {
        if (d.chosen.find("+ delta base") == std::string::npos)
            continue;
        ++delta_decisions;
        EXPECT_EQ(d.lane.rfind("delta (", 0), 0u) << d.lane;
    }
    EXPECT_EQ(delta_decisions, 3u);
    auto r = archive::ArchiveReader::open(t / "on.pkra");
    ASSERT_TRUE(r) << r.error().message;
    const auto s = summarize(*r);
    EXPECT_EQ(s.dependent_blocks, 3u);
    EXPECT_GE(s.dependency_streams, 1u);
    expect_restored(t / "on.pkra", t / "in", t / "out", names);
    // A delta-coded file extracted alone (its base is decoded first).
    Progress pr;
    ExtractOptions one;
    one.archive = t / "on.pkra";
    one.destination = t / "one";
    one.select = {"in/v3.txt"};
    auto x = extract_archive(one, pr);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_EQ(read_file(t / "one" / "in" / "v3.txt"), read_file(t / "in" / "v3.txt"));
}

TEST(Similarity, DeltaChainsStopAtTheConfiguredDepth) {
    TempDir t;
    std::vector<std::string> names;
    std::string v = records(600u << 10, 31);
    for (int i = 0; i < 6; ++i) {
        names.push_back("c" + std::to_string(i) + ".txt");
        put(t / "in" / names.back(), v);
        v = edited(v, 16384, 40 + i); // each version edits the previous one
    }
    for (std::uint32_t depth : {1u, 2u}) {
        config::Profile p = delta_profile(true);
        p.deduplication.max_delta_depth = depth;
        const stdfs::path arc = t / (depth == 1 ? "d1.pkra" : "d2.pkra");
        auto r = create(p, t / "in", arc);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(r->deltas.stored, 5u) << notes(*r);
        EXPECT_EQ(longest_chain(arc), depth);
        expect_restored(arc, t / "in", t / (depth == 1 ? "o1" : "o2"), names);
    }
}

TEST(Similarity, BaseInTheSameSolidBlockIsLeftToTheCodec) {
    TempDir t;
    const std::string base = records(300u << 10, 51);
    put(t / "in" / "a.txt", base);
    put(t / "in" / "b.txt", edited(base, 4096, 52));
    config::Profile p = delta_profile(true);
    p.solid.enabled = true; // one 32 MiB block; zstd 9 and lzma2 reach the whole of it
    auto r = create(p, t / "in", t / "a.pkra");
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->deltas.similar, 1u);
    EXPECT_EQ(r->deltas.stored, 0u);
    EXPECT_NE(notes(*r).find("left to the codec"), std::string::npos) << notes(*r);
    expect_restored(t / "a.pkra", t / "in", t / "out", {"a.txt", "b.txt"});
}

TEST(Similarity, NothingIsDeltaCodedWhenOffWithinTheFileScopeOrUnmeasured) {
    TempDir t;
    const std::string base = records(300u << 10, 61);
    put(t / "in" / "a.txt", base);
    put(t / "in" / "b.txt", edited(base, 4096, 62));
    config::Profile file_scope = delta_profile(true);
    file_scope.deduplication.scope = "file";
    config::Profile depth0 = delta_profile(true);
    depth0.optimization.analysis_depth = 0;
    config::Profile lzma = delta_profile(true);
    ASSERT_TRUE(config::select_single_codec(lzma, "lzma2"));
    int i = 0;
    for (const auto& p : {delta_profile(false), file_scope, depth0, lzma}) {
        const stdfs::path arc = t / "in";
        auto r = create(p, arc, arc.parent_path() / ("a" + std::to_string(i++) + ".pkra"));
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(r->deltas.similar, 0u) << i;
        EXPECT_EQ(r->deltas.stored, 0u) << i;
    }
}

TEST(Similarity, OutputIsIndependentOfThreads) {
    TempDir t;
    const std::string base = records(900u << 10, 71);
    for (int i = 0; i < 3; ++i)
        put(t / "in" / ("v" + std::to_string(i) + ".txt"), i == 0 ? base : edited(base, 4096, 72 + i));
    auto one = create(delta_profile(true), t / "in", t / "one.pkra", 1);
    ASSERT_TRUE(one) << one.error().message;
    EXPECT_EQ(one->deltas.stored, 2u) << notes(*one);
    ASSERT_TRUE(create(delta_profile(true), t / "in", t / "four.pkra", 4));
    EXPECT_EQ(read_file(t / "one.pkra"), read_file(t / "four.pkra"));
}
