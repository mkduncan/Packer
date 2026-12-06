// Shared dictionaries (Section 12, D-0035): trained from a lane's first
// block, stored only when the measured savings pay for the dictionary,
// read by zstd in the lane's later blocks, restored bit-exactly, and
// deterministic. Solid compression: files share blocks, larger blocks find
// redundancy across more files, and content groups fill separate blocks.
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/dictionary.hpp"
#include "engine/extract.hpp"
#include "engine/inspect.hpp"
#include "engine/verify.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <set>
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
        path_ = stdfs::temp_directory_path() / ("packer-dict-" + std::to_string(rd()) + std::to_string(rd()));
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

// Log-like text: every line names random entries of a vocabulary of
// random 32-character identifiers. Each 1 MiB block uses most of the
// vocabulary, so a codec without a dictionary pays for the first use of
// every identifier in every block.
std::vector<std::string> vocabulary(std::size_t n, std::uint64_t seed) {
    static constexpr char kAlnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::mt19937_64 g(seed);
    std::vector<std::string> v(n);
    for (auto& w : v)
        for (int i = 0; i < 32; ++i)
            w += kAlnum[g() % 36];
    return v;
}

std::string log_text(const std::vector<std::string>& vocab, std::size_t bytes, std::uint64_t seed) {
    std::mt19937_64 g(seed);
    std::string s;
    std::uint64_t line = 0;
    while (s.size() < bytes) {
        s += "event=" + std::to_string(line++) + " host=" + vocab[g() % vocab.size()] +
             " user=" + vocab[g() % vocab.size()] + " path=/" + vocab[g() % vocab.size()] + "\n";
    }
    return s;
}

// 12 files of 640 KiB of log text sharing one vocabulary.
void make_logs(const stdfs::path& dir, std::uint64_t vocab_seed, bool shared_vocabulary) {
    const auto shared = vocabulary(3000, vocab_seed);
    for (int i = 0; i < 12; ++i) {
        const auto vocab = shared_vocabulary ? shared : vocabulary(3000, vocab_seed + 100 + i);
        put(dir / ("log" + std::to_string(i) + ".txt"), log_text(vocab, 640u << 10, 1000 + i));
    }
}

// zstd alone in 1 MiB blocks (solid compression off).
config::Profile zstd_profile(bool dictionaries) {
    config::Profile p = *config::find_builtin("Balanced");
    EXPECT_TRUE(config::select_single_codec(p, "zstd"));
    p.solid.enabled = false;
    p.dictionaries.enabled = dictionaries;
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

ArchiveSummary summary(const stdfs::path& archive) {
    auto r = archive::ArchiveReader::open(archive);
    EXPECT_TRUE(r) << r.error().message;
    return r ? summarize(*r) : ArchiveSummary{};
}

std::string all_notes(const CreateReport& r) {
    std::string s;
    for (const auto& n : r.dictionaries.notes)
        s += n + "\n";
    return s;
}

} // namespace

TEST(Dictionary, TrainingIsDeterministicAndReturnsRawContent) {
    const auto vocab = vocabulary(3000, 1);
    const std::string text = log_text(vocab, 2u << 20, 2);
    const ByteSpan data(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    std::vector<std::size_t> samples(text.size() / 4096, 4096);
    samples.back() += text.size() % 4096;
    for (std::uint32_t effort : {1u, 2u, 3u}) {
        auto a = train_dictionary(data, samples, 64u << 10, effort, true);
        auto b = train_dictionary(data, samples, 64u << 10, effort, true);
        ASSERT_TRUE(a) << a.error().message;
        ASSERT_TRUE(b);
        EXPECT_EQ(*a, *b) << "effort " << effort;
        EXPECT_GT(a->size(), 1024u);
        EXPECT_LE(a->size(), 64u << 10);
        // Raw content: ZDICT's magic number and entropy tables are dropped.
        EXPECT_NE(std::string(a->begin(), a->begin() + 4), std::string("\x37\xA4\x30\xEC", 4));
    }
    const std::size_t tiny[] = {16};
    EXPECT_FALSE(train_dictionary(data.first(16), tiny, 64u << 10, 2, true));
}

TEST(Dictionary, StoredWhenItPaysAndReadByTheLanesLaterBlocks) {
    TempDir t;
    make_logs(t / "in", 7, true);
    auto with = create(zstd_profile(true), t / "in", t / "with.pkra");
    ASSERT_TRUE(with) << with.error().message;
    auto without = create(zstd_profile(false), t / "in", t / "without.pkra");
    ASSERT_TRUE(without) << without.error().message;
    EXPECT_EQ(with->dictionaries.trained, 1u);
    EXPECT_EQ(with->dictionaries.stored, 1u) << all_notes(*with);
    EXPECT_GE(with->dictionaries.blocks_using, 4u) << all_notes(*with);
    EXPECT_NE(all_notes(*with).find("stored after"), std::string::npos) << all_notes(*with);
    EXPECT_EQ(without->dictionaries.trained, 0u);
    // The archive is smaller by more than the dictionary costs.
    EXPECT_LT(with->archive_bytes + 64 * 1024, without->archive_bytes)
        << with->archive_bytes << " vs " << without->archive_bytes;
    bool dict_decision = false;
    for (const auto& d : with->decisions)
        dict_decision |= d.chosen.find("+ dictionary") != std::string::npos;
    EXPECT_TRUE(dict_decision);
    const auto s = summary(t / "with.pkra");
    EXPECT_EQ(s.dependency_streams, 1u);
    EXPECT_EQ(s.dependent_blocks, with->dictionaries.blocks_using);
    EXPECT_EQ(s.dependency_bytes, with->dictionaries.stored_bytes);
    EXPECT_NE(std::find(s.mandatory_features.begin(), s.mandatory_features.end(), "block_dependencies"),
              s.mandatory_features.end());
    // Verified and restored bit-exactly, and every file extracted alone.
    Progress pr;
    auto v = verify_archive(t / "with.pkra", {}, pr);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->problems.empty());
    ExtractOptions eo;
    eo.archive = t / "with.pkra";
    eo.destination = t / "out";
    auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (int i = 0; i < 12; ++i) {
        const std::string name = "log" + std::to_string(i) + ".txt";
        EXPECT_EQ(read_file(t / "out" / "in" / name), read_file(t / "in" / name)) << name;
    }
    ExtractOptions one = eo;
    one.destination = t / "one";
    one.select = {"in/log11.txt"};
    auto x1 = extract_archive(one, pr);
    ASSERT_TRUE(x1) << x1.error().message;
    EXPECT_EQ(read_file(t / "one" / "in" / "log11.txt"), read_file(t / "in" / "log11.txt"));
}

TEST(Dictionary, NotStoredWhenItDoesNotPay) {
    TempDir t;
    make_logs(t / "in", 9, false); // every file has its own vocabulary
    auto r = create(zstd_profile(true), t / "in", t / "a.pkra");
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->dictionaries.trained, 1u);
    EXPECT_EQ(r->dictionaries.stored, 0u) << all_notes(*r);
    EXPECT_EQ(r->dictionaries.blocks_using, 0u);
    EXPECT_NE(all_notes(*r).find("not stored"), std::string::npos) << all_notes(*r);
    const auto s = summary(t / "a.pkra");
    EXPECT_EQ(s.dependent_blocks, 0u);
    EXPECT_EQ(std::find(s.mandatory_features.begin(), s.mandatory_features.end(), "block_dependencies"),
              s.mandatory_features.end());
}

TEST(Dictionary, NothingIsTrainedWhenDisabledOrUnmeasured) {
    TempDir t;
    make_logs(t / "in", 7, true);
    config::Profile depth0 = zstd_profile(true);
    depth0.optimization.analysis_depth = 0;
    config::Profile lzma = zstd_profile(true);
    ASSERT_TRUE(config::select_single_codec(lzma, "lzma2"));
    int i = 0;
    for (const auto& p : {zstd_profile(false), depth0, lzma}) {
        const stdfs::path out = t / "in";
        const stdfs::path arc = out.parent_path() / ("a" + std::to_string(i++) + ".pkra");
        auto r = create(p, out, arc);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(r->dictionaries.trained, 0u);
        EXPECT_EQ(summary(arc).dependent_blocks, 0u);
    }
}

TEST(Dictionary, OutputIsIndependentOfThreads) {
    TempDir t;
    make_logs(t / "in", 7, true);
    ASSERT_TRUE(create(zstd_profile(true), t / "in", t / "one.pkra", 1));
    ASSERT_TRUE(create(zstd_profile(true), t / "in", t / "four.pkra", 4));
    EXPECT_EQ(read_file(t / "one.pkra"), read_file(t / "four.pkra"));
}

TEST(Solid, LargerBlocksFindRedundancyAcrossMoreFiles) {
    TempDir t;
    const auto vocab = vocabulary(3000, 3);
    for (int i = 0; i < 6; ++i)
        put(t / "in" / ("f" + std::to_string(i) + ".txt"), log_text(vocab, 400u << 10, 50 + i));
    config::Profile small = zstd_profile(false); // 1 MiB blocks
    config::Profile large = zstd_profile(false);
    large.solid.enabled = true;
    large.solid.block_mib = 4; // every file in one block
    auto a = create(small, t / "in", t / "small.pkra");
    auto b = create(large, t / "in", t / "large.pkra");
    ASSERT_TRUE(a && b);
    EXPECT_EQ(a->blocks, 3u);
    EXPECT_EQ(b->blocks, 1u);
    EXPECT_LT(b->archive_bytes, a->archive_bytes);
}

TEST(Solid, ContentGroupsFillSeparateBlocks) {
    TempDir t;
    put(t / "in" / "notes.txt", log_text(vocabulary(500, 4), 200u << 10, 5));
    std::mt19937_64 g(6);
    std::string noise(200u << 10, 'x');
    for (auto& c : noise)
        c = static_cast<char>(g());
    put(t / "in" / "noise.bin", noise);
    config::Profile p = *config::find_builtin("Balanced");
    auto r = create(p, t / "in", t / "a.pkra");
    ASSERT_TRUE(r) << r.error().message;
    std::set<std::string> lanes;
    for (const auto& d : r->decisions)
        lanes.insert(d.lane);
    EXPECT_EQ(r->blocks, 2u);
    EXPECT_TRUE(lanes.contains("text"));
    EXPECT_EQ(lanes.size(), 2u);
    p.solid.group_by_type = false;
    auto one = create(p, t / "in", t / "b.pkra");
    ASSERT_TRUE(one) << one.error().message;
    EXPECT_EQ(one->blocks, 1u);
}
