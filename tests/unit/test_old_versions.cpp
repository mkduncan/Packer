// What an update makes of the old version of a changed file: the new one refers to the pieces that it still
// holds, and the lost ones are the dictionary for what is new.
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/old_version.hpp"
#include "engine/update.hpp"
#include "engine/verify.hpp"
#include "fault_support.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace packer;
using namespace packer::engine;
using packer::fault_support::get;
using packer::fault_support::put;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

config::Profile builtin(std::string_view name = "Balanced") {
    return *config::find_builtin(name);
}

void make(const stdfs::path& in, const stdfs::path& archive, const config::Profile& p = builtin()) {
    CreateOptions o;
    o.inputs = {in};
    o.output = archive;
    o.profile = p;
    o.threads = 2;
    Progress pr;
    const auto r = create_archive(o, pr);
    ASSERT_TRUE(r) << r.error().message;
}

UpdateReport update(const stdfs::path& in, const stdfs::path& archive, const config::Profile& p = builtin(),
                    const std::function<void(UpdateOptions&)>& change = {}) {
    UpdateOptions o;
    o.archive = archive;
    o.inputs = {in};
    o.profile = p;
    o.threads = 2;
    if (change)
        change(o);
    Progress pr;
    auto r = update_archive(o, pr);
    EXPECT_TRUE(r) << r.error().message;
    return r ? std::move(*r) : UpdateReport{};
}

std::map<std::string, std::string> files_below(const stdfs::path& dir) {
    std::map<std::string, std::string> out;
    for (const auto& e : stdfs::recursive_directory_iterator(dir))
        if (e.is_regular_file())
            out[e.path().lexically_relative(dir).generic_string()] = get(e.path());
    return out;
}

void expect_holds(const stdfs::path& archive, const stdfs::path& in) {
    TempDir out;
    ExtractOptions eo;
    eo.archive = archive;
    eo.destination = out.path();
    Progress pr;
    const auto x = extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    ASSERT_TRUE(x->ok());
    EXPECT_TRUE(files_below(out.path() / in.filename()) == files_below(in));
}

archive::Index index_of(const stdfs::path& archive) {
    auto r = archive::ArchiveReader::open(archive);
    EXPECT_TRUE(r) << r.error().message;
    return r ? r->index() : archive::Index{};
}

// Lines that compress to about half, each with words of its own.
std::string text(std::size_t bytes, unsigned seed) {
    static constexpr char kLetters[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::mt19937 g(seed);
    std::string s;
    for (std::size_t n = 0; s.size() < bytes; ++n) {
        s += "line " + std::to_string(n) + " id=";
        for (int i = 0; i < 16; ++i)
            s += kLetters[g() % 36];
        s += "\n";
    }
    return s;
}

// How many blocks are read one after the other to decode each.
std::vector<unsigned> depths(const archive::Index& x) {
    std::vector<unsigned> depth(x.blocks.size());
    for (std::size_t b = 0; b < depth.size(); ++b)
        for (const auto dep : x.blocks[b].dependencies)
            for (const auto& r : x.streams[static_cast<std::size_t>(dep)].chunks)
                for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                    depth[b] = std::max(
                        depth[b],
                        depth[static_cast<std::size_t>(x.chunks[static_cast<std::size_t>(c)].block)] + 1);
    return depth;
}

std::ptrdiff_t derived(const archive::Index& x) {
    return std::count_if(x.streams.begin(), x.streams.end(),
                         [](const auto& s) { return s.kind == archive::StreamKind::derived; });
}

// Every stream and chunk of the index is read by something in it.
void expect_all_read(const archive::Index& x) {
    std::vector<bool> streams(x.streams.size()), chunks(x.chunks.size());
    for (const auto& e : x.entries) {
        if (e.type == archive::EntryType::file)
            streams[static_cast<std::size_t>(e.stream)] = true;
        for (const auto& a : e.meta.alt_streams)
            streams[static_cast<std::size_t>(a.stream)] = true;
    }
    for (const auto& b : x.blocks)
        for (const auto dep : b.dependencies)
            streams[static_cast<std::size_t>(dep)] = true;
    for (std::size_t s = streams.size(); s-- > 0;) {
        EXPECT_TRUE(streams[s]) << "stream " << s;
        for (const auto in : x.streams[s].inputs)
            streams[static_cast<std::size_t>(in)] = true;
        for (const auto& r : x.streams[s].chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c)
                chunks[static_cast<std::size_t>(c)] = true;
    }
    EXPECT_EQ(std::count(chunks.begin(), chunks.end(), false), 0);
}

} // namespace

TEST(OldVersions, ALineMoreInALargeFileCostsFewBytes) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    put(in / "large.txt", text(3u << 20, 1));
    put(in / "other.txt", text(400000, 2));
    make(in, archive);
    const std::size_t blocks = index_of(archive).blocks.size();
    const auto before = stdfs::file_size(archive);

    put(in / "large.txt", get(in / "large.txt") + "one line more\n");
    const UpdateReport r = update(in, archive);
    EXPECT_EQ(r.changed, 1u);
    EXPECT_EQ(r.blocks_copied, blocks);
    EXPECT_EQ(r.blocks_reencoded, 0u);
    EXPECT_EQ(r.blocks_encoded, 1u);
    EXPECT_FALSE(r.rebuilt_fresh);
    EXPECT_GT(r.dedup.duplicate_chunk_bytes, 5u << 19);
    // The last piece is packed as a difference from what it was, and the index names the pieces.
    EXPECT_LT(stdfs::file_size(archive), before + 6000);
    const archive::Index x = index_of(archive);
    EXPECT_FALSE(x.blocks.back().dependencies.empty());
    EXPECT_LT(x.blocks.back().stored_size, 1000u);
    expect_all_read(x);
    expect_holds(archive, in);
}

TEST(OldVersions, ASmallFileIsPackedAsADifference) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    for (unsigned i = 0; i < 40; ++i)
        put(in / ("f" + std::to_string(i) + ".txt"), text(40000, 10 + i));
    make(in, archive);
    std::string changed = get(in / "f7.txt");
    changed.insert(20000, "a few words in the middle\n");
    put(in / "f7.txt", changed);
    const UpdateReport r = update(in, archive);
    EXPECT_EQ(r.blocks_reencoded, 0u);
    EXPECT_EQ(r.blocks_encoded, 1u);
    // The old version is read by the new block, so it is not dead.
    EXPECT_EQ(r.dead_bytes_kept, 0u);
    const archive::Index x = index_of(archive);
    ASSERT_EQ(x.blocks.back().dependencies.size(), 1u);
    EXPECT_EQ(x.blocks.back().raw_size, changed.size());
    EXPECT_LT(x.blocks.back().stored_size, 500u);
    expect_all_read(x);
    expect_holds(archive, in);

    // The next version reads the first one again: the difference in between is not kept.
    put(in / "f7.txt", changed + "and a last line\n");
    const UpdateReport again = update(in, archive);
    EXPECT_EQ(again.blocks_encoded, 1u);
    const archive::Index y = index_of(archive);
    EXPECT_EQ(y.blocks.size(), x.blocks.size());
    EXPECT_LT(y.blocks.back().stored_size, 500u);
    expect_all_read(y);
    expect_holds(archive, in);
}

TEST(OldVersions, ManyUpdatesStaySmallAndShallow) {
    for (const std::string_view profile : {"Balanced", "Maximum"}) {
        SCOPED_TRACE(profile);
        TempDir t;
        const stdfs::path in = t / "in", archive = t / "a.pkra";
        for (unsigned i = 0; i < 30; ++i)
            put(in / ("f" + std::to_string(i) + ".txt"), text(i % 3 == 0 ? 200000 : 30000, 100 + i));
        make(in, archive, builtin(profile));
        std::mt19937 g(3);
        for (int step = 0; step < 10; ++step) {
            for (int k = 0; k < 3; ++k) {
                const stdfs::path p = in / ("f" + std::to_string(g() % 30) + ".txt");
                std::string s = get(p);
                s.insert(g() % s.size(), "inserted in step " + std::to_string(step) + "\n");
                put(p, s);
            }
            const UpdateReport r = update(in, archive, builtin(profile));
            EXPECT_FALSE(r.rebuilt_fresh);
            EXPECT_LE(r.dead_bytes_kept * 100, r.raw_bytes_kept * 3);
            const archive::Index x = index_of(archive);
            expect_all_read(x);
            const auto depth = depths(x);
            EXPECT_LE(*std::max_element(depth.begin(), depth.end()), 3u);
        }
        expect_holds(archive, in);
        const stdfs::path fresh = t / "b.pkra";
        make(in, fresh, builtin(profile));
        EXPECT_LT(stdfs::file_size(archive), stdfs::file_size(fresh) * 104 / 100);
    }
}

TEST(OldVersions, AFileThatIsTakenApartRefersToItsOldParts) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    const auto bytes = [](const std::string& s) { return Bytes(s.begin(), s.end()); };
    std::vector<testdata::ZipEntry> members;
    for (unsigned i = 0; i < 4; ++i)
        members.push_back({"m" + std::to_string(i) + ".txt", bytes(text(30000, 20 + i))});
    const auto put_zip = [&] {
        const Bytes z = testdata::zip_file(members);
        put(in / "a.zip", std::string(z.begin(), z.end()));
    };
    put_zip();
    put(in / "other.txt", text(6000000, 9));
    make(in, archive);
    ASSERT_GT(derived(index_of(archive)), 0) << "not taken apart";
    const auto before = stdfs::file_size(archive);

    members[2].data = bytes(text(30000, 22) + "a line more\n");
    put_zip();
    const UpdateReport r = update(in, archive);
    EXPECT_LE(r.blocks_reencoded, 1u); // that of the headers between the members
    EXPECT_GT(r.dedup.duplicate_chunk_bytes, 80000u);
    EXPECT_LT(stdfs::file_size(archive), before + 12000);
    const archive::Index x = index_of(archive);
    EXPECT_GT(derived(x), 0);
    expect_all_read(x);
    expect_holds(archive, in);
}

TEST(OldVersions, AnUnchangedFileKeepsItsPartsWhenTheBlockOfOneGoes) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    std::mt19937 g(5);
    std::string log;
    while (log.size() < 4000000)
        log += "2026-12-31 12:00:00 request " + std::to_string(g() % 1000) + " took " +
               std::to_string(g() % 50) + " ms\n";
    const Bytes gz = testdata::gzip_member(Bytes(log.begin(), log.end()));
    put(in / "log.gz", std::string(gz.begin(), gz.end()));
    const auto noise = [&](unsigned values) {
        std::string s(40000, '\0');
        for (auto& c : s)
            c = static_cast<char>(g() % values);
        return s;
    };
    put(in / "random.bin", noise(256));
    put(in / "codes.bin", noise(16));
    make(in, archive);
    const archive::Index old = index_of(archive);
    const auto first_block = [&](std::uint64_t stream) {
        const auto& s = old.streams[static_cast<std::size_t>(stream)];
        return s.chunks.empty() ? UINT64_MAX
                                : old.chunks[static_cast<std::size_t>(s.chunks.front().first)].block;
    };
    std::map<std::string, std::uint64_t> stream_of;
    for (const auto& e : old.entries)
        if (e.type == archive::EntryType::file)
            stream_of[e.name] = e.stream;
    const auto& parts = old.streams[static_cast<std::size_t>(stream_of["log.gz"])].inputs;
    ASSERT_EQ(parts.size(), 2u) << "not taken apart";
    const std::uint64_t rest = first_block(parts[0]);
    ASSERT_TRUE(rest == first_block(stream_of["random.bin"]) || rest == first_block(stream_of["codes.bin"]))
        << "what is left of the gzip file has a block of its own";
    ASSERT_NE(rest, first_block(parts[1]));

    const auto before = stdfs::file_size(archive);
    put(in / "random.bin", noise(256));
    put(in / "codes.bin", noise(16));
    const UpdateReport r = update(in, archive);
    EXPECT_GE(r.blocks_reencoded, 1u);
    EXPECT_GE(r.blocks_copied, 1u); // that of the log
    EXPECT_EQ(r.dead_bytes_kept, 0u);
    EXPECT_TRUE(r.transforms.empty()) << "taken apart again";
    EXPECT_LT(stdfs::file_size(archive), before + 2000);
    const archive::Index x = index_of(archive);
    EXPECT_EQ(derived(x), derived(old));
    expect_all_read(x);
    expect_holds(archive, in);
}

TEST(OldVersions, ALostVersionThatTakesMuchOfTheArchiveGoesAtOnce) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    std::mt19937 g(6);
    const auto codes = [&](std::size_t n) {
        std::string s(n, '\0');
        for (auto& c : s)
            c = static_cast<char>(g() % 16);
        return s;
    };
    put(in / "text.txt", text(4000000, 1));
    put(in / "a.bin", codes(60000));
    put(in / "b.bin", codes(300000));
    make(in, archive);
    const auto before = stdfs::file_size(archive);
    put(in / "a.bin", codes(60000));
    const UpdateReport r = update(in, archive);
    EXPECT_GE(r.blocks_copied, 1u); // that of the text
    EXPECT_EQ(r.dead_bytes_kept, 0u);
    EXPECT_LT(stdfs::file_size(archive), before + 2000); // a.bin takes 30,000
    expect_holds(archive, in);
}

TEST(OldVersions, AFileThatIsNotTakenApartAnyMoreLeavesNothingBehind) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra", fresh = t / "fresh.pkra";
    const std::string content = text(2000000, 3);
    const Bytes gz = testdata::gzip_member(Bytes(content.begin(), content.end()));
    std::string packed(gz.begin(), gz.end());
    put(in / "a.gz", packed);
    put(in / "other.txt", text(4000000, 9));
    make(in, archive);
    ASSERT_GT(derived(index_of(archive)), 0) << "not taken apart";
    for (std::size_t i = 0; i < 64; ++i)
        packed[packed.size() / 2 + i] = static_cast<char>(i * 37);
    put(in / "a.gz", packed);
    make(in, fresh);
    ASSERT_EQ(derived(index_of(fresh)), 0) << "still taken apart";
    update(in, archive);
    EXPECT_LT(stdfs::file_size(archive), stdfs::file_size(fresh) + stdfs::file_size(fresh) / 200);
    expect_holds(archive, in);
}

TEST(OldVersions, NothingRefersToThemWhenTheyAreToGo) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    const std::string marker = "Vb6-only-in-the-old-version-Tn2";
    std::string old = text(300000, 1);
    old.insert(150000, marker);
    put(in / "a.txt", old);
    put(in / "b.txt", text(300000, 2));
    make(in, archive);
    const auto marked_blocks = [&] {
        auto r = archive::ArchiveReader::open(archive);
        EXPECT_TRUE(r);
        std::size_t n = 0;
        for (std::uint64_t b = 0; r && b < r->index().blocks.size(); ++b) {
            const auto raw = r->block(b);
            EXPECT_TRUE(raw);
            n += raw &&
                 std::search((*raw)->begin(), (*raw)->end(), marker.begin(), marker.end()) != (*raw)->end();
        }
        return n;
    };
    put(in / "a.txt", text(300000, 1));
    update(in, archive);
    ASSERT_GT(marked_blocks(), 0u); // the old version is the new one's dictionary
    ASSERT_FALSE(index_of(archive).blocks.back().dependencies.empty());

    const UpdateReport r = update(in, archive, builtin(), [](UpdateOptions& o) { o.purge_deleted = true; });
    EXPECT_EQ(marked_blocks(), 0u);
    EXPECT_EQ(r.dead_bytes_kept, 0u);
    expect_all_read(index_of(archive));
    expect_holds(archive, in);
}

TEST(OldVersions, TheBlocksDoNotDependOnTheNumberOfThreads) {
    TempDir t;
    const stdfs::path in = t / "in";
    for (unsigned i = 0; i < 12; ++i)
        put(in / ("f" + std::to_string(i) + ".txt"), text(i < 3 ? 700000 : 50000, 40 + i));
    make(in, t / "1.pkra");
    stdfs::copy_file(t / "1.pkra", t / "2.pkra");
    for (unsigned i = 0; i < 12; i += 2) {
        std::string s = get(in / ("f" + std::to_string(i) + ".txt"));
        s.insert(s.size() / 2, "new\n");
        put(in / ("f" + std::to_string(i) + ".txt"), s);
    }
    update(in, t / "1.pkra", builtin(), [](UpdateOptions& o) { o.threads = 1; });
    update(in, t / "2.pkra", builtin(), [](UpdateOptions& o) { o.threads = 4; });
    auto a = archive::ArchiveReader::open(t / "1.pkra"), b = archive::ArchiveReader::open(t / "2.pkra");
    ASSERT_TRUE(a && b);
    ASSERT_EQ(a->index().blocks.size(), b->index().blocks.size());
    for (std::uint64_t i = 0; i < a->index().blocks.size(); ++i) {
        const auto x = a->read_block_payload(i), y = b->read_block_payload(i);
        ASSERT_TRUE(x && y);
        EXPECT_TRUE(*x == *y) << "block " << i;
    }
}

// The pieces of a version, whichever limits stop its reading.
TEST(OldVersions, TheirPiecesAreFoundInTheBlocks) {
    TempDir t;
    const stdfs::path in = t / "in", archive = t / "a.pkra";
    const std::string old = text(900000, 1);
    std::string now = old;
    now.insert(450000, "something new");
    put(in / "a.txt", old);
    make(in, archive);
    put(in / "a.txt", now);
    auto r = archive::ArchiveReader::open(archive);
    ASSERT_TRUE(r);
    const archive::Index& x = r->index();
    const auto file = std::find_if(x.entries.begin(), x.entries.end(),
                                   [](const auto& e) { return e.type == archive::EntryType::file; });
    ASSERT_NE(file, x.entries.end());
    const DedupSettings dedup = dedup_settings(builtin());
    const auto pieces = pieces_of_file(in / "a.txt", dedup, 1000, [] { return Status{}; });
    ASSERT_TRUE(pieces) << pieces.error().message;
    const auto v = read_old_version(*r, file->stream, dedup, &*pieces, 1u << 20, 1000, 1u << 20, {});
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->referred);
    std::uint64_t at = 0, lost = 0;
    for (const auto& p : v->pieces) {
        const archive::ChunkDesc& c = x.chunks[static_cast<std::size_t>(p.chunk)];
        ASSERT_LE(p.offset + p.length, c.length);
        const auto raw = r->block(c.block);
        ASSERT_TRUE(raw);
        const ByteSpan held = ByteSpan(**raw).subspan(static_cast<std::size_t>(c.offset + p.offset),
                                                      static_cast<std::size_t>(p.length));
        EXPECT_TRUE(std::equal(held.begin(), held.end(), old.begin() + static_cast<std::ptrdiff_t>(at),
                               [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); }));
        EXPECT_EQ(p.digest, Blake3::hash(held));
        if (p.kept) { // the first piece after the change may be cut differently
            EXPECT_NE(now.find(old.substr(static_cast<std::size_t>(at), static_cast<std::size_t>(p.length))),
                      std::string::npos);
        }
        lost += !p.kept;
        at += p.length;
    }
    EXPECT_EQ(at, old.size());
    EXPECT_GE(lost, 1u);
    EXPECT_LE(lost, 6u);

    std::uint64_t content = 0;
    const auto little = read_old_version(*r, file->stream, dedup, &*pieces, 1u << 20, 1000, 50000, {});
    ASSERT_TRUE(little);
    for (const auto& p : little->pieces)
        content += p.content.size();
    EXPECT_GT(content, 0u);
    EXPECT_LE(content, 50000u);

    const auto large = read_old_version(*r, file->stream, dedup, &*pieces, 800000, 1000, 1u << 20, {});
    ASSERT_FALSE(large);
    EXPECT_EQ(large.error().code, ErrorCode::limit_exceeded);
    const auto many = read_old_version(*r, file->stream, dedup, &*pieces, 1u << 20, 3, 1u << 20, {});
    ASSERT_FALSE(many);
    EXPECT_EQ(many.error().code, ErrorCode::limit_exceeded);
    EXPECT_FALSE(pieces_of_file(in / "a.txt", dedup, 3, [] { return Status{}; }));
}
