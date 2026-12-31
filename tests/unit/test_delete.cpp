// Entries taken out of an archive (`packer delete`, `packer update --purge-deleted`). The promise is that
// none of their bytes stay, so each test looks for a marker in every place that can hold content: the decoded
// blocks, the streams that blocks read as dictionaries and bases, the parts and results of transformations,
// the index, and the file as it is. Each marker is first shown to be in the place in question.
#include "archive/codec.hpp"
#include "archive/crypto.hpp"
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "engine/content_map.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/update.hpp"
#include "engine/verify.hpp"
#include "fault_support.hpp"
#include "filesystem/file.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace packer;
using namespace packer::engine;
using packer::fault_support::FaultGuard;
using packer::fault_support::get;
using packer::fault_support::put;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

constexpr std::string_view kMarker = "Zq7-marker-of-the-deleted-file-Xw3";

ByteSpan span(std::string_view s) {
    return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

bool holds(ByteSpan data, std::string_view text) {
    const ByteSpan t = span(text);
    return std::search(data.begin(), data.end(), t.begin(), t.end()) != data.end();
}

archive::PasswordSource source(std::string_view password) {
    if (password.empty())
        return {};
    return [password] { return archive::SecretBytes::copy(password); };
}

// How many of each kind hold a text.
struct Places {
    std::size_t blocks = 0;    // decoded
    std::size_t read = 0;      // streams that blocks read as a dictionary or a base
    std::size_t parts = 0;     // of transformed streams
    std::size_t results = 0;   // transformed streams, rebuilt
    std::size_t index = 0;     // names, metadata, parameters
    std::size_t container = 0; // the archive's file
    [[nodiscard]] std::size_t all() const { return blocks + read + parts + results + index + container; }
};

Places places(const stdfs::path& archive, std::string_view text, std::string_view password = {}) {
    Places p;
    auto r = archive::ArchiveReader::open(archive, {}, source(password));
    EXPECT_TRUE(r) << r.error().message;
    if (!r)
        return p;
    const archive::Index& x = r->index();
    for (std::uint64_t b = 0; b < x.blocks.size(); ++b) {
        const auto raw = r->block(b);
        EXPECT_TRUE(raw) << raw.error().message;
        p.blocks += raw && holds(**raw, text);
    }
    const auto stream_holds = [&](std::uint64_t s) {
        const auto raw = r->stream_bytes(s);
        EXPECT_TRUE(raw) << raw.error().message;
        return raw && holds(*raw, text);
    };
    std::set<std::uint64_t> read, parts, results;
    for (const auto& b : x.blocks)
        read.insert(b.dependencies.begin(), b.dependencies.end());
    for (std::uint64_t s = 0; s < x.streams.size(); ++s)
        if (const auto& d = x.streams[static_cast<std::size_t>(s)]; d.kind == archive::StreamKind::derived) {
            results.insert(s);
            parts.insert(d.inputs.begin(), d.inputs.end());
        }
    p.read = static_cast<std::size_t>(std::count_if(read.begin(), read.end(), stream_holds));
    p.parts = static_cast<std::size_t>(std::count_if(parts.begin(), parts.end(), stream_holds));
    p.results = static_cast<std::size_t>(std::count_if(results.begin(), results.end(), stream_holds));
    p.index = holds(archive::encode_index_body(x), text);
    p.container = holds(span(get(archive)), text);
    return p;
}

config::Profile builtin(std::string_view name = "Balanced") {
    return *config::find_builtin(name);
}

void make(const stdfs::path& in, const stdfs::path& archive, const config::Profile& p,
          const std::function<void(CreateOptions&)>& change = {}) {
    CreateOptions o;
    o.inputs = {in};
    o.output = archive;
    o.profile = p;
    o.threads = 2;
    if (change)
        change(o);
    Progress pr;
    const auto r = create_archive(o, pr);
    ASSERT_TRUE(r) << r.error().message;
}

Result<UpdateReport> remove_entries(const stdfs::path& archive, Selection s, const config::Profile& p,
                                    const std::function<void(UpdateOptions&)>& change = {}) {
    UpdateOptions o;
    o.archive = archive;
    o.profile = p;
    o.threads = 2;
    o.remove = std::move(s);
    if (change)
        change(o);
    Progress pr;
    return update_archive(o, pr);
}

Selection named(std::vector<std::string> names) {
    return {std::move(names), {}, false};
}

using Files = std::map<std::string, std::string>;

Files files_below(const stdfs::path& dir) {
    Files out;
    for (const auto& e : stdfs::recursive_directory_iterator(dir))
        if (e.is_regular_file())
            out[e.path().lexically_relative(dir).generic_string()] = get(e.path());
    return out;
}

// The archive verifies, and what it restores is `in` without the files `gone`.
void expect_rest(const stdfs::path& archive, const stdfs::path& in, const std::vector<std::string>& gone,
                 std::string_view password = {}) {
    Progress pr;
    VerifyOptions vo;
    vo.password = source(password);
    const auto v = verify_archive(archive, vo, pr);
    ASSERT_TRUE(v) << v.error().message;
    ASSERT_TRUE(v->ok());
    TempDir out;
    ExtractOptions eo;
    eo.archive = archive;
    eo.destination = out.path();
    eo.links = LinkPolicy::restore;
    eo.password = source(password);
    const auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    ASSERT_TRUE(x->ok());
    Files want = files_below(in);
    for (const auto& name : gone)
        ASSERT_EQ(want.erase(name), 1u) << name;
    const Files got = files_below(out.path() / in.filename());
    ASSERT_EQ(got.size(), want.size());
    for (const auto& [name, content] : want) {
        const auto it = got.find(name);
        ASSERT_NE(it, got.end()) << name;
        EXPECT_TRUE(it->second == content) << name;
    }
}

// Lines that compress, each with words of its own.
std::string text(std::size_t bytes, unsigned seed, std::string_view every_line = {}) {
    static constexpr char kLetters[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::mt19937 g(seed);
    std::string s;
    for (std::size_t n = 0; s.size() < bytes; ++n) {
        s += "line " + std::to_string(n) + " id=";
        for (int i = 0; i < 16; ++i)
            s += kLetters[g() % 36];
        s += every_line;
        s += "\n";
    }
    return s;
}

// The marker in the middle of `s`.
std::string marked(const std::string& s) {
    return s.substr(0, s.size() / 2) + std::string(kMarker) + s.substr(s.size() / 2);
}

} // namespace

TEST(Delete, ASolidBlockIsPackedAnewWithoutTheFile) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    put(in / "a.txt", text(60000, 1));
    put(in / "b.txt", marked(text(3000, 2))); // 2% of the block: an ordinary update would keep them
    put(in / "c.txt", text(90000, 3));
    put(in / "other" / "d.bin", fault_support::noise(50000, 4));
    make(in, archive, builtin());
    ASSERT_GT(places(archive, kMarker).blocks, 0u);
    ASSERT_GT(places(archive, "b.txt").index, 0u);

    const auto before = get(archive);
    const auto dry = remove_entries(archive, named({"*.txt"}), builtin(), [](UpdateOptions& o) {
        o.remove->exclude = {"a.txt", "c.txt"};
        o.dry_run = true;
    });
    ASSERT_TRUE(dry) << dry.error().message;
    ASSERT_EQ(dry->changes.size(), 1u);
    EXPECT_EQ(dry->changes[0].path, "in/b.txt");
    EXPECT_EQ(dry->changes[0].action, UpdateAction::deleted);
    EXPECT_FALSE(dry->written);
    EXPECT_TRUE(get(archive) == before);

    const auto r = remove_entries(archive, named({"in/b.txt"}), builtin());
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->deleted, 1u);
    EXPECT_EQ(r->untouched_files, 3u);
    EXPECT_EQ(r->dead_bytes_kept, 0u);
    EXPECT_GT(r->blocks_copied, 0u); // the block of d.bin holds nothing of it
    EXPECT_TRUE(r->post_write_verified);
    EXPECT_EQ(places(archive, kMarker).all(), 0u);
    EXPECT_EQ(places(archive, "b.txt").all(), 0u);
    expect_rest(archive, in, {"b.txt"});
}

TEST(Delete, AFolderStaysWithWhatIsLeftInIt) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    put(in / "docs" / "old" / "a.txt", marked(text(3000, 1)));
    put(in / "docs" / "old" / "keep.txt", text(3000, 2));
    put(in / "docs" / "gone" / "b.txt", marked(text(3000, 3)));
    put(in / "keep.txt", text(3000, 4)); // the same name at the top
    make(in, archive, builtin());

    const auto r = remove_entries(archive, {{"in/docs"}, {"keep.txt"}, false}, builtin());
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->deleted, 3u); // two files and the folder `gone`
    EXPECT_EQ(places(archive, kMarker).all(), 0u);
    EXPECT_EQ(places(archive, "gone").index, 0u);
    expect_rest(archive, in, {"docs/old/a.txt", "docs/gone/b.txt"});

    const auto all_but_one = remove_entries(archive, {{"*"}, {"old"}, false}, builtin());
    ASSERT_TRUE(all_but_one) << all_but_one.error().message;
    EXPECT_EQ(all_but_one->deleted, 1u);
    expect_rest(archive, in, {"docs/old/a.txt", "docs/gone/b.txt", "keep.txt"});
}

TEST(Delete, OnlyWhatAKeptFileSharesStays) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    const std::string shared = text(400000, 1);
    put(in / "gone.txt", shared + marked(text(200000, 2)));
    put(in / "kept.txt", text(200000, 3) + shared);
    make(in, archive, builtin());
    {
        const auto r = archive::ArchiveReader::open(archive);
        ASSERT_TRUE(r);
        std::uint64_t raw = 0;
        for (const auto& b : r->index().blocks)
            raw += b.raw_size;
        ASSERT_LT(raw, 900000u); // of 1,000,000: chunks are shared
    }
    ASSERT_GT(places(archive, kMarker).blocks, 0u);
    const std::string in_shared = shared.substr(200000, 60);
    const auto r = remove_entries(archive, named({"in/gone.txt"}), builtin());
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(places(archive, kMarker).all(), 0u);
    EXPECT_EQ(places(archive, in_shared).blocks, 1u); // it is the kept file's
    std::uint64_t raw = 0;
    const auto now = archive::ArchiveReader::open(archive);
    ASSERT_TRUE(now);
    for (const auto& b : now->index().blocks)
        raw += b.raw_size;
    EXPECT_EQ(raw, stdfs::file_size(in / "kept.txt"));
    expect_rest(archive, in, {"gone.txt"});
}

TEST(Delete, ADictionaryWithItsSamplesGoes) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    config::Profile p = builtin();
    ASSERT_TRUE(config::select_single_codec(p, "zstd"));
    p.solid.enabled = false; // blocks of 1 MiB that share a dictionary
    std::vector<std::string> words;
    std::mt19937 g(7);
    for (int i = 0; i < 3000; ++i) {
        std::string w;
        for (int k = 0; k < 12; ++k)
            w += static_cast<char>('a' + g() % 26);
        words.push_back(w);
    }
    for (int f = 0; f < 12; ++f) {
        std::string s;
        for (int n = 0; s.size() < (640u << 10); ++n) {
            s += "event=" + std::to_string(n) + " host=" + words[g() % 3000] + " user=" + words[g() % 3000];
            if (f < 2 && n % 4 == 0)
                s += " note=" + std::string(kMarker);
            s += " path=/" + words[g() % 3000] + "\n";
        }
        put(in / ("log" + std::to_string(10 + f) + ".txt"), s);
    }
    make(in, archive, p);
    ASSERT_GT(places(archive, kMarker).read, 0u) << "no dictionary holds the marker";
    const auto r = remove_entries(archive, named({"in/log10.txt", "in/log11.txt"}), p);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->deleted, 2u);
    EXPECT_EQ(places(archive, kMarker).all(), 0u);
    expect_rest(archive, in, {"log10.txt", "log11.txt"});
}

TEST(Delete, AFilePackedAsADifferenceIsPackedWithoutItsBase) {
    config::Profile p = builtin();
    p.solid.enabled = false;
    p.deduplication.similarity_detection = true;
    const std::string first = text(3u << 20, 1);
    std::string second = first;
    std::mt19937 g(5);
    for (std::size_t at = 0; at + 2000 <= second.size(); at += 2000)
        second[at + g() % 2000] = static_cast<char>('#' + g() % 8);
    // The marker is in the base, and in the file that reads it.
    for (const bool base_goes : {true, false}) {
        SCOPED_TRACE(base_goes);
        TempDir t;
        const stdfs::path in = t / "in", archive = t / "a.pkra";
        put(in / "v1.txt", base_goes ? marked(first) : first);
        put(in / "v2.txt", base_goes ? second : marked(second));
        make(in, archive, p);
        const Places before = places(archive, kMarker);
        ASSERT_GT(base_goes ? before.read : before.blocks, 0u);
        const std::string gone = base_goes ? "v1.txt" : "v2.txt";
        const auto r = remove_entries(archive, named({"in/" + gone}), p);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(places(archive, kMarker).all(), 0u);
        expect_rest(archive, in, {gone});
    }
}

TEST(Delete, ColumnsAndPartsOfRebuiltFilesGo) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    const auto table = [](unsigned seed, bool mark) {
        std::mt19937 g(seed);
        std::string s = "id,name,city,amount\n";
        for (int i = 0; i < 9000; ++i)
            s += std::to_string(100000 + i) + ",user" + std::to_string(g() % 5000) + "," +
                 (mark && i == 4000 ? std::string(kMarker) : "town" + std::to_string(g() % 40)) + "," +
                 std::to_string(g() % 100000) + "\n";
        return s;
    };
    put(in / "gone.csv", table(1, true));
    put(in / "kept.csv", table(2, false));
    const auto gz = [](const std::string& s) {
        const Bytes b = testdata::gzip_member(Bytes(s.begin(), s.end()));
        return std::string(b.begin(), b.end());
    };
    put(in / "gone.gz", gz(marked(text(200000, 3))));
    put(in / "kept.gz", gz(text(200000, 4)));
    make(in, archive, builtin());
    const Places before = places(archive, kMarker);
    ASSERT_GE(before.blocks, 1u);
    ASSERT_GE(before.parts, 2u) << "not taken apart"; // of the table, and of the gzip file
    ASSERT_GE(before.results, 1u);                    // the table; the gzip file is packed itself
    ASSERT_EQ(places(archive, std::string(kMarker) + ",").blocks, 0u) << "the table is not in columns";

    const auto r = remove_entries(archive, named({"gone.*"}), builtin());
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->deleted, 2u);
    EXPECT_EQ(places(archive, kMarker).all(), 0u);
    EXPECT_EQ(places(archive, "gone.").all(), 0u);
    expect_rest(archive, in, {"gone.csv", "gone.gz"});
    // The kept files are still taken apart, and were not taken apart again for it.
    EXPECT_TRUE(r->transforms.empty());
    EXPECT_TRUE(std::any_of(r->decisions.begin(), r->decisions.end(),
                            [](const auto& d) { return d.lane == "columns"; }));
    const auto x = archive::ArchiveReader::open(archive);
    ASSERT_TRUE(x);
    EXPECT_GE(std::count_if(x->index().streams.begin(), x->index().streams.end(),
                            [](const auto& s) { return s.kind == archive::StreamKind::derived; }),
              2);
}

TEST(Delete, AnEncryptedArchiveStaysSoAndKeepsItsRecoveryRecord) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    put(in / "a.txt", text(60000, 1));
    put(in / "d.bin", fault_support::noise(1500000, 4)); // the per cent of a smaller archive is not exact
    put(in / "private" / "b.txt", marked(text(30000, 2)));
    put(in / "private" / "c.txt", text(20000, 3));
    make(in, archive, builtin(), [](CreateOptions& o) {
        o.encryption = archive::EncryptOptions{"secret", 1, 8192};
        o.recovery_percent = 10;
    });
    ASSERT_GT(places(archive, kMarker, "secret").blocks, 0u);
    ASSERT_EQ(places(archive, kMarker, "secret").container, 0u);

    const auto before = get(archive);
    const auto refused = remove_entries(archive, named({"in/private"}), builtin());
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ErrorCode::authentication_failed);
    const auto wrong = remove_entries(archive, named({"in/private"}), builtin(),
                                      [](UpdateOptions& o) { o.password = source("other"); });
    ASSERT_FALSE(wrong);
    EXPECT_EQ(wrong.error().code, ErrorCode::authentication_failed);
    EXPECT_TRUE(get(archive) == before);

    const auto r = remove_entries(archive, named({"in/private"}), builtin(),
                                  [](UpdateOptions& o) { o.password = source("secret"); });
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->deleted, 3u); // the folder and what is in it
    EXPECT_EQ(r->recovery_percent, 10u);
    EXPECT_GT(r->recovery_bytes, 0u);
    EXPECT_EQ(places(archive, kMarker, "secret").all(), 0u);
    EXPECT_EQ(places(archive, "private", "secret").all(), 0u);
    const auto x = archive::ArchiveReader::open(archive, {}, source("secret"));
    ASSERT_TRUE(x);
    EXPECT_TRUE(x->encrypted());
    EXPECT_FALSE(archive::ArchiveReader::open(archive));
    expect_rest(archive, in, {"private/b.txt", "private/c.txt"}, "secret");
}

TEST(Delete, AHardLinkToADeletedFileBecomesTheFile) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    put(in / "1.txt", text(50000, 1));
    put(in / "z.txt", text(50000, 2));
    std::error_code ec;
    stdfs::create_hard_link(in / "1.txt", in / "2.txt", ec);
    if (ec)
        GTEST_SKIP() << "no hard links here: " << ec.message();
    stdfs::create_hard_link(in / "1.txt", in / "3.txt");
    make(in, archive, builtin());
    const auto kinds = [&] {
        const auto r = archive::ArchiveReader::open(archive);
        EXPECT_TRUE(r) << r.error().message;
        std::map<std::string, archive::EntryType> out;
        if (r)
            for (const auto& e : r->index().entries)
                out[e.name] = e.type;
        return out;
    };
    ASSERT_EQ(kinds()["1.txt"], archive::EntryType::file);
    ASSERT_EQ(kinds()["2.txt"], archive::EntryType::hardlink);
    const auto r = remove_entries(archive, named({"in/1.txt"}), builtin());
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->blocks_encoded, 0u); // its bytes are the link's
    EXPECT_EQ(kinds()["2.txt"], archive::EntryType::file);
    EXPECT_EQ(kinds()["3.txt"], archive::EntryType::hardlink);
    EXPECT_FALSE(kinds().contains("1.txt"));
    expect_rest(archive, in, {"1.txt"});
}

#if defined(_WIN32)
TEST(Delete, AlternateDataStreamsGoWithTheirFile) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    put(in / "a.txt", text(50000, 1));
    put(in / "b.txt", text(20000, 2));
    std::ofstream((in / "b.txt").native() + L":gone-note", std::ios::binary) << marked(text(3000, 3));
    make(in, archive, builtin());
    ASSERT_GT(places(archive, kMarker).blocks, 0u);
    ASSERT_GT(places(archive, "gone-note").index, 0u);
    const auto r = remove_entries(archive, named({"in/b.txt"}), builtin());
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(places(archive, kMarker).all(), 0u);
    EXPECT_EQ(places(archive, "gone-note").all(), 0u);
    expect_rest(archive, in, {"b.txt"});
}
#endif

TEST(Delete, WhatCannotBeDeletedLeavesTheArchive) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    put(in / "a.txt", "one");
    put(in / "b[1]*.txt", "two");
    make(in, archive, builtin());
    const auto before = get(archive);
    const auto code = [&](Selection s, const std::function<void(UpdateOptions&)>& change = {}) {
        const auto r = remove_entries(archive, std::move(s), builtin(), change);
        EXPECT_FALSE(r);
        EXPECT_TRUE(get(archive) == before);
        return r ? ErrorCode::ok : r.error().code;
    };
    EXPECT_EQ(code(named({"in/c.txt"})), ErrorCode::not_found);
    EXPECT_EQ(code(named({"in/a.txt", "*.jpg"})), ErrorCode::not_found);
    EXPECT_EQ(code({{"in/a.txt"}, {"a.txt"}, false}), ErrorCode::not_found);
    EXPECT_EQ(code(named({"in"})), ErrorCode::invalid_argument);
    EXPECT_EQ(code(named({"*"})), ErrorCode::invalid_argument);
    EXPECT_EQ(code(named({"in/a.txt"}), [](UpdateOptions& o) { o.keep_deleted = true; }),
              ErrorCode::invalid_argument);
    // Names that hold a star.
    EXPECT_EQ(code({{"*.txt"}, {}, true}), ErrorCode::not_found);
    const auto r = remove_entries(archive, {{"in/b[1]*.txt"}, {}, true}, builtin());
#if defined(_WIN32)
    ASSERT_FALSE(r); // no such file could be made
#else
    ASSERT_TRUE(r) << r.error().message;
    expect_rest(archive, in, {"b[1]*.txt"});
#endif
}

TEST(Delete, AnArchiveMadeToBeReproducibleGetsAnIdentifierOfItsOwn) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    put(in / "a.txt", text(20000, 1));
    put(in / "b.txt", marked(text(20000, 2)));
    make(in, archive, builtin(), [](CreateOptions& o) { o.deterministic = true; });
    const auto r = remove_entries(archive, named({"in/b.txt"}), builtin());
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(std::any_of(r->notes.begin(), r->notes.end(), [](const std::string& n) {
        return n.find("--deterministic") != std::string::npos;
    }));
    const auto x = archive::ArchiveReader::open(archive);
    ASSERT_TRUE(x);
    EXPECT_EQ(x->header().optional_features & archive::optional_feature::deterministic, 0u);
    EXPECT_EQ(places(archive, kMarker).all(), 0u);
    expect_rest(archive, in, {"b.txt"});
}

TEST(Delete, AFullVolumeAtAnyWriteLeavesTheOldArchive) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "d" / "a.pkra";
    for (int i = 0; i < 6; ++i)
        put(in / (std::to_string(i) + ".bin"), fault_support::noise(200000, static_cast<unsigned>(i)));
    put(in / "b.txt", marked(text(200000, 9)));
    stdfs::create_directories(t / "d");
    make(in, archive, builtin(), [](CreateOptions& o) { o.recovery_percent = 5; });
    const auto before = get(archive);
    std::size_t failed = 0;
    for (std::size_t n = 0;; ++n) {
        ASSERT_LT(n, 1000u);
        std::size_t at = 0;
        bool hit = false;
        auto r = [&] {
            const FaultGuard guard([&](fs::testing::IoOp op, const stdfs::path&, std::uint64_t, std::size_t) {
                if ((op == fs::testing::IoOp::write || op == fs::testing::IoOp::create) && at++ == n) {
                    hit = true;
                    return fault_support::kDiskFull;
                }
                return 0;
            });
            return remove_entries(archive, named({"in/b.txt"}), builtin());
        }();
        if (!hit) {
            ASSERT_TRUE(r) << r.error().message;
            break;
        }
        ASSERT_FALSE(r) << n;
        ++failed;
        ASSERT_TRUE(get(archive) == before) << n;
        ASSERT_EQ(std::distance(stdfs::directory_iterator(t / "d"), stdfs::directory_iterator()), 1) << n;
    }
    EXPECT_GT(failed, 3u);
    EXPECT_EQ(places(archive, kMarker).all(), 0u);
    expect_rest(archive, in, {"b.txt"});
}

TEST(Delete, AnUpdateThatPurgesKeepsNothingOfDeletedAndChangedFiles) {
    const std::string old_marker = "Kp5-marker-of-the-old-version-Lm8";
    for (const bool purge : {false, true}) {
        SCOPED_TRACE(purge);
        TempDir t;
        const stdfs::path in = t / "in", archive = t / "a.pkra";
        put(in / "a.txt", text(400000, 1));
        put(in / "b.txt", marked(text(1500, 2)));
        put(in / "c.txt", text(1500, 3) + old_marker + "\n");
        put(in / "d.txt", text(400000, 4));
        make(in, archive, builtin());
        ASSERT_GT(places(archive, kMarker).blocks, 0u);
        ASSERT_GT(places(archive, old_marker).blocks, 0u);
        stdfs::remove(in / "b.txt");
        put(in / "c.txt", text(1600, 5));
        UpdateOptions o;
        o.archive = archive;
        o.inputs = {in};
        o.profile = builtin();
        o.threads = 2;
        o.purge_deleted = purge;
        Progress pr;
        const auto r = update_archive(o, pr);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(r->deleted, 1u);
        EXPECT_EQ(r->changed, 1u);
        EXPECT_EQ(places(archive, "b.txt").all(), 0u);
        // Without it the block stays as it was: too little of it is dead.
        EXPECT_EQ(places(archive, kMarker).all() == 0, purge);
        EXPECT_EQ(places(archive, old_marker).all() == 0, purge);
        EXPECT_EQ(r->dead_bytes_kept == 0, purge);
        expect_rest(archive, in, {});
    }
}
