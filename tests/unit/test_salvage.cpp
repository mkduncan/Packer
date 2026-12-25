// Tests of recovering files from damaged archives (`packer salvage`).
#include "archive/codec.hpp"
#include "archive/format.hpp"
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "engine/create.hpp"
#include "engine/salvage.hpp"
#include "registry/method_ids.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <random>
#include <set>
#include <string>

using namespace packer;
using namespace packer::engine;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

void put(const stdfs::path& p, std::string_view s) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(s.data(), static_cast<std::streamsize>(s.size()));
}

std::string get(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

Bytes read_bytes(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    const std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return Bytes(s.begin(), s.end());
}

void write_bytes(const stdfs::path& p, const Bytes& b) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

std::string make_payload(int seed, std::size_t len, std::string_view marker) {
    std::string s;
    s.reserve(len);
    s.append(marker);
    std::mt19937 rng(static_cast<std::uint32_t>(seed));
    while (s.size() < len) {
        const std::string chunk = std::format("rec-{:03}-{:08x}\n", seed, rng() & 0xFFFFu);
        const std::size_t take = std::min(chunk.size(), len - s.size());
        s.append(chunk, 0, take);
    }
    return s;
}

stdfs::path build_multi_block_archive(const TempDir& t, int nfiles, std::size_t file_size, bool redundant,
                                      std::map<std::string, std::string>& expected, bool encrypt = false) {
    for (int i = 0; i < nfiles; ++i) {
        const std::string rel = std::format("in/f{:02}.txt", i);
        const std::string body = make_payload(100 + i, file_size, std::format("MARKER-{:02}:", i));
        put(t.path() / rel, body);
        expected[rel] = body;
    }
    CreateOptions co;
    co.inputs = {t.path() / "in"};
    co.output = t.path() / "arc.pkra";
    co.profile = *config::find_builtin("Quick");
    co.profile.solid.enabled = false; // one block per file so partial-block damage is deterministic
    co.profile.deduplication.enabled = false;
    co.profile.verification.redundant_index = redundant;
    co.profile.verification.post_write_archive_verification = false;
    co.deterministic = !encrypt;
    if (encrypt) {
        archive::EncryptOptions eo;
        eo.password = "salvage-secret";
        co.encryption = eo;
    }
    Progress pr;
    auto res = create_archive(co, pr);
    EXPECT_TRUE(res) << res.error().message;
    return co.output;
}

// A stream of exactly this size fills a block of separate_blocks() alone.
constexpr std::size_t kFullBlock = std::size_t{1} << 20;

CreateOptions separate_blocks(const TempDir& t) {
    CreateOptions co;
    co.inputs = {t.path() / "in"};
    co.output = t.path() / "arc.pkra";
    co.profile = *config::find_builtin("Quick");
    co.profile.solid.enabled = false;
    co.profile.deduplication.enabled = false;
    co.profile.verification.post_write_archive_verification = false;
    return co;
}

// An archive of `nfiles` files, each in a block of its own.
stdfs::path build_separate_blocks(const TempDir& t, int nfiles, bool redundant,
                                  std::map<std::string, std::string>& expected) {
    for (int i = 0; i < nfiles; ++i) {
        const std::string rel = std::format("in/f{:02}.txt", i);
        expected[rel] = make_payload(100 + i, kFullBlock, std::format("MARKER-{:02}:", i));
        put(t.path() / rel, expected[rel]);
    }
    CreateOptions co = separate_blocks(t);
    co.profile.verification.redundant_index = redundant;
    Progress pr;
    const auto res = create_archive(co, pr);
    EXPECT_TRUE(res) << res.error().message;
    return co.output;
}

// Overwrites the payload of every block that `stream` is stored in with zeros.
void destroy_stream(Bytes& archive_bytes, const archive::Index& x, std::uint64_t stream) {
    for (const auto& r : x.streams[static_cast<std::size_t>(stream)].chunks)
        for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
            const auto& b = x.blocks[static_cast<std::size_t>(x.chunks[static_cast<std::size_t>(c)].block)];
            std::fill_n(archive_bytes.begin() +
                            static_cast<std::ptrdiff_t>(b.offset + archive::kBlockHeaderSize),
                        static_cast<std::ptrdiff_t>(b.stored_size), std::uint8_t{0});
        }
}

const archive::Entry& entry_named(const archive::Index& x, std::string_view name) {
    const auto it = std::ranges::find(x.entries, name, &archive::Entry::name);
    EXPECT_NE(it, x.entries.end()) << name;
    return *it;
}

Result<SalvageReport> run_salvage(const stdfs::path& arc, const stdfs::path& out) {
    SalvageOptions so;
    so.archive = arc;
    so.destination = out;
    Progress pr;
    return salvage_archive(so, pr);
}

} // namespace

TEST(Salvage, IntactArchiveRestoresEverythingWithZeroWarnings) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 6, 32768, true, expected);

    SalvageOptions so;
    so.archive = arc;
    so.destination = t.path() / "out";
    Progress pr;
    auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->fully_intact());
    EXPECT_EQ(r->index_source, "primary");
    EXPECT_EQ(r->restored_files.size(), expected.size());
    EXPECT_TRUE(r->lost_files.empty());
    EXPECT_TRUE(r->damaged_blocks.empty());
    for (const auto& [rel, body] : expected)
        EXPECT_EQ(get(t.path() / "out" / rel), body) << rel;
}

TEST(Salvage, PrimaryIndexAndTrailerZeroedRecoversViaSecondaryAndScan) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 6, 32768, true, expected);

    archive::Trailer trl{};
    {
        auto orig_reader = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(orig_reader);
        trl = orig_reader->trailer();
    }
    ASSERT_NE(trl.secondary_index_offset, 0u);

    // (a) Zero primary index -> recovers from secondary.
    Bytes b1 = read_bytes(arc);
    std::fill_n(b1.begin() + static_cast<std::ptrdiff_t>(trl.primary_index_offset),
                static_cast<std::ptrdiff_t>(trl.index_record_size), std::uint8_t{0});
    write_bytes(t.path() / "no_prim.pkra", b1);

    SalvageOptions so;
    so.archive = t.path() / "no_prim.pkra";
    so.destination = t.path() / "out1";
    Progress pr;
    auto r1 = salvage_archive(so, pr);
    ASSERT_TRUE(r1) << r1.error().message;
    EXPECT_EQ(r1->index_source, "secondary");
    EXPECT_EQ(r1->restored_files.size(), expected.size());
    for (const auto& [rel, body] : expected)
        EXPECT_EQ(get(t.path() / "out1" / rel), body);

    // (b) Also zero trailer (and truncate tail) -> recovers secondary via PKIX scan.
    std::fill(b1.end() - 64, b1.end(), std::uint8_t{0});
    write_bytes(t.path() / "no_prim_trl.pkra", b1);
    so.archive = t.path() / "no_prim_trl.pkra";
    so.destination = t.path() / "out2";
    auto r2 = salvage_archive(so, pr);
    ASSERT_TRUE(r2) << r2.error().message;
    EXPECT_EQ(r2->index_source, "scanned");
    EXPECT_EQ(r2->restored_files.size(), expected.size());
    for (const auto& [rel, body] : expected)
        EXPECT_EQ(get(t.path() / "out2" / rel), body);
}

TEST(Salvage, DamageToOnlyTheSecondIndexCopyIsReported) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 3, 32768, true, expected);
    archive::Trailer trl{};
    {
        const auto reader = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(reader);
        trl = reader->trailer();
    }
    ASSERT_NE(trl.secondary_index_offset, 0u);
    Bytes b = read_bytes(arc);
    b[static_cast<std::size_t>(trl.secondary_index_offset + trl.index_record_size / 2)] ^= 0xFF;
    write_bytes(t.path() / "copy.pkra", b);

    const auto r = run_salvage(t.path() / "copy.pkra", t.path() / "out");
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->index_source, "primary");
    EXPECT_FALSE(r->fully_intact());
    EXPECT_TRUE(std::ranges::any_of(
        r->warnings, [](const std::string& w) { return w.contains("second copy of the index"); }));
    for (const auto& [rel, body] : expected)
        EXPECT_EQ(get(t.path() / "out" / rel), body);
}

TEST(Salvage, HolesInBothIndexCopiesAreFilledFromTheOther) {
    TempDir t;
    // Create enough files so the compressed index exceeds 2 * 4096 bytes.
    std::map<std::string, std::string> expected;
    for (int i = 0; i < 600; ++i) {
        const std::string rel = std::format("in/sub_{:03}/item_{:04}_with_longer_name.dat", i / 20, i);
        const std::string body = std::format("payload-{:04}", i);
        put(t.path() / rel, body);
        expected[rel] = body;
    }
    CreateOptions co;
    co.inputs = {t.path() / "in"};
    co.output = t.path() / "bigidx.pkra";
    co.profile = *config::find_builtin("Quick");
    co.profile.verification.redundant_index = true;
    co.profile.verification.post_write_archive_verification = false;
    co.deterministic = true;
    Progress cp;
    ASSERT_TRUE(create_archive(co, cp));

    archive::Trailer trl{};
    {
        auto r0 = archive::ArchiveReader::open(co.output);
        ASSERT_TRUE(r0);
        trl = r0->trailer();
    }
    ASSERT_GT(trl.index_record_size, 8192u);

    Bytes b = read_bytes(co.output);
    // Lost sectors: aligned in the file, not to the start of either copy.
    const auto zero_sector_at_or_after = [&](std::uint64_t offset) {
        const std::uint64_t sector = (offset + 4095) / 4096 * 4096;
        std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(sector), 4096, std::uint8_t{0});
        return sector;
    };
    const std::uint64_t hole1 = zero_sector_at_or_after(trl.primary_index_offset) - trl.primary_index_offset;
    std::uint64_t hole2 =
        zero_sector_at_or_after(trl.secondary_index_offset + hole1 + 4096) - trl.secondary_index_offset;
    ASSERT_GE(hole2, hole1 + 4096);
    ASSERT_LE(hole2 + 4096, trl.index_record_size);
    write_bytes(t.path() / "holes.pkra", b);

    SalvageOptions so;
    so.archive = t.path() / "holes.pkra";
    so.destination = t.path() / "out";
    auto r = salvage_archive(so, cp);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->index_source, "merged");
    EXPECT_EQ(r->restored_files.size(), expected.size());
    EXPECT_TRUE(r->lost_files.empty());
}

TEST(Salvage, Random4KiBHolesRestoreIntactFilesAndListLost) {
    TempDir t;
    std::map<std::string, std::string> expected;
    // Each file is > 1 MiB so non-solid mode (1 MiB block size) emits separate blocks.
    const stdfs::path arc = build_multi_block_archive(t, 10, 1200000, true, expected);

    std::vector<archive::BlockDesc> blocks;
    std::set<std::string> expect_lost;
    {
        auto r0 = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(r0);
        const auto& idx = r0->index();
        blocks = idx.blocks;
        for (const auto& e : idx.entries) {
            if (e.type != archive::EntryType::file)
                continue;
            const auto& sd = idx.streams[static_cast<std::size_t>(e.stream)];
            for (const auto& cr : sd.chunks) {
                for (std::uint64_t k = 0; k < cr.count; ++k) {
                    const std::uint64_t bid = idx.chunks[static_cast<std::size_t>(cr.first + k)].block;
                    if (bid == 2u || bid == 6u)
                        expect_lost.insert("in/" + e.name);
                }
            }
        }
    }
    ASSERT_GE(blocks.size(), 10u);
    ASSERT_GE(expect_lost.size(), 2u);

    // Punch a 4 KiB zero hole in block 2's header and block 6's payload.
    Bytes b = read_bytes(arc);
    std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(blocks[2].offset), 4096, std::uint8_t{0});
    const std::uint64_t p6 = blocks[6].offset + archive::kBlockHeaderSize;
    std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(p6),
                static_cast<std::ptrdiff_t>(std::min<std::uint64_t>(4096, blocks[6].stored_size)),
                std::uint8_t{0});
    write_bytes(t.path() / "holes.pkra", b);

    SalvageOptions so;
    so.archive = t.path() / "holes.pkra";
    so.destination = t.path() / "out";
    Progress pr;
    auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->index_recovered);
    EXPECT_FALSE(r->fully_intact());
    EXPECT_EQ(r->lost_files.size(), expect_lost.size());
    EXPECT_EQ(r->restored_files.size() + r->lost_files.size(), expected.size());
    std::set<std::uint64_t> lost_blks;
    for (const auto& lf : r->lost_files)
        lost_blks.insert(lf.missing_blocks.begin(), lf.missing_blocks.end());
    EXPECT_EQ(lost_blks, (std::set<std::uint64_t>{2u, 6u}));
    for (const auto& rf : r->restored_files) {
        const std::string got = get(t.path() / "out" / rf.path);
        EXPECT_EQ(got, expected.at(rf.path)) << rf.path;
        EXPECT_EQ(Blake3::hash(ByteSpan(reinterpret_cast<const std::uint8_t*>(got.data()), got.size())),
                  Blake3::hash(ByteSpan(reinterpret_cast<const std::uint8_t*>(expected.at(rf.path).data()),
                                        expected.at(rf.path).size())));
    }
}

TEST(Salvage, BothIndexCopiesZeroedVerifiesAndExtractsIntactBlocks) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 4, 32768, true, expected);

    archive::Trailer trl{};
    std::size_t nblocks = 0;
    {
        auto r0 = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(r0);
        trl = r0->trailer();
        nblocks = r0->index().blocks.size();
    }

    Bytes b = read_bytes(arc);
    std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(trl.primary_index_offset),
                static_cast<std::ptrdiff_t>(trl.index_record_size), std::uint8_t{0});
    std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(trl.secondary_index_offset),
                static_cast<std::ptrdiff_t>(trl.index_record_size), std::uint8_t{0});
    write_bytes(t.path() / "noindex.pkra", b);

    SalvageOptions so;
    so.archive = t.path() / "noindex.pkra";
    so.destination = t.path() / "out";
    Progress pr;
    auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_FALSE(r->index_recovered);
    EXPECT_EQ(r->index_source, "none");
    EXPECT_EQ(r->intact_blocks.size(), nblocks);
    EXPECT_TRUE(r->damaged_blocks.empty());
    EXPECT_EQ(r->raw_blocks_written, nblocks);
    for (const auto& sb : r->intact_blocks) {
        EXPECT_TRUE(stdfs::is_regular_file(t.path() / "out" / sb.output_name)) << sb.output_name;
    }
}

TEST(Salvage, EncryptedArchiveWithPrimaryIndexZeroedRecoversWithPassword) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 3, 16384, true, expected, /*encrypt=*/true);

    archive::Trailer trl{};
    {
        auto r0 = archive::ArchiveReader::open(arc, {},
                                               [] { return archive::SecretBytes::copy("salvage-secret"); });
        ASSERT_TRUE(r0);
        trl = r0->trailer();
    }

    Bytes b = read_bytes(arc);
    std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(trl.primary_index_offset),
                static_cast<std::ptrdiff_t>(trl.index_record_size), std::uint8_t{0});
    write_bytes(t.path() / "enc.pkra", b);

    SalvageOptions so;
    so.archive = t.path() / "enc.pkra";
    so.destination = t.path() / "out";
    so.password = [] { return archive::SecretBytes::copy("salvage-secret"); };
    Progress pr;
    auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->encrypted);
    EXPECT_TRUE(r->index_recovered);
    EXPECT_EQ(r->index_source, "secondary");
    EXPECT_EQ(r->restored_files.size(), expected.size());
    for (const auto& [rel, body] : expected)
        EXPECT_EQ(get(t.path() / "out" / rel), body);
}

// Without the header, only the encryption record says that the archive is
// encrypted. The record moves when the first bytes are cut out.
TEST(Salvage, EncryptedArchiveWithoutItsHeaderRecoversWithPassword) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 3, 16384, true, expected, /*encrypt=*/true);
    const Bytes whole = read_bytes(arc);
    Bytes zeroed = whole;
    std::fill_n(zeroed.begin(), archive::kHeaderSize, std::uint8_t{0});
    const Bytes cut(whole.begin() + archive::kHeaderSize, whole.end());

    for (const auto& [name, bytes] : std::map<std::string, Bytes>{{"zeroed", zeroed}, {"cut", cut}}) {
        SCOPED_TRACE(name);
        const auto damaged = t.path() / (name + ".pkra");
        write_bytes(damaged, bytes);
        SalvageOptions so;
        so.archive = damaged;
        so.destination = t.path() / name;
        so.password = [] { return archive::SecretBytes::copy("salvage-secret"); };
        Progress pr;
        const auto r = salvage_archive(so, pr);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_TRUE(r->encrypted);
        EXPECT_TRUE(r->index_recovered);
        EXPECT_EQ(r->restored_files.size(), expected.size());
        for (const auto& [rel, body] : expected)
            EXPECT_EQ(get(so.destination / rel), body);

        so.destination = t.path() / (name + "-locked");
        so.password = nullptr;
        const auto locked = salvage_archive(so, pr);
        ASSERT_TRUE(locked) << locked.error().message;
        EXPECT_TRUE(locked->encrypted);
        EXPECT_FALSE(locked->index_recovered);
    }
}

// The checksum of an index can be right and its references wrong, in an archive
// made to do harm.
TEST(Salvage, IndexWithReferencesOutOfRangeIsRefused) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 2, 4096, false, expected);
    archive::Trailer trl{};
    archive::Index good;
    std::uint64_t seed = 0;
    {
        auto r0 = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(r0);
        trl = r0->trailer();
        good = r0->index();
        seed = archive::uuid_seed(trl.uuid);
    }
    Bytes blocks = read_bytes(arc);
    blocks.resize(static_cast<std::size_t>(trl.primary_index_offset));

    constexpr std::uint64_t kNowhere = std::uint64_t{1} << 40;
    archive::Index input = good;
    archive::StreamDesc derived;
    derived.kind = archive::StreamKind::derived;
    derived.size = 1;
    derived.method = {method_id::deflate_rebuild, 1};
    derived.inputs = {kNowhere};
    input.streams.push_back(derived);
    archive::Index content = good;
    content.entries.back().stream = kNowhere;
    archive::Index dependency = good;
    dependency.blocks.back().dependencies = {kNowhere};

    for (const auto& [name, bad] : std::map<std::string, archive::Index>{
             {"input", input}, {"content", content}, {"dependency", dependency}}) {
        SCOPED_TRACE(name);
        const auto record = archive::encode_index_record(bad, seed);
        ASSERT_TRUE(record) << record.error().message;
        Bytes forged = blocks;
        forged.insert(forged.end(), record->begin(), record->end());
        const auto path = t.path() / (name + ".pkra");
        write_bytes(path, forged);
        const auto r = run_salvage(path, t.path() / name);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_FALSE(r->index_recovered);
        EXPECT_EQ(r->intact_blocks.size(), good.blocks.size());
    }
}

TEST(Salvage, SeededRandom4KiBHolesRestoresEveryIntactFileAndListsLost) {
    TempDir t;
    std::map<std::string, std::string> expected;
    // 16 distinct files (each > 1 MiB) so non-solid mode gives each file its own blocks.
    const stdfs::path arc = build_multi_block_archive(t, 16, 1100000, true, expected);

    std::vector<archive::BlockDesc> blocks;
    std::map<std::string, std::set<std::uint64_t>> file_blocks;
    archive::Trailer trl{};
    {
        auto r0 = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(r0);
        trl = r0->trailer();
        const auto& idx = r0->index();
        blocks = idx.blocks;
        for (const auto& e : idx.entries) {
            if (e.type != archive::EntryType::file)
                continue;
            const auto& sd = idx.streams[static_cast<std::size_t>(e.stream)];
            auto& bs = file_blocks["in/" + e.name];
            for (const auto& cr : sd.chunks) {
                for (std::uint64_t k = 0; k < cr.count; ++k)
                    bs.insert(idx.chunks[static_cast<std::size_t>(cr.first + k)].block);
            }
        }
    }
    ASSERT_GE(blocks.size(), 16u);
    ASSERT_EQ(file_blocks.size(), expected.size());

    // Punch 5 seeded random 4 KiB zero holes strictly inside the block data region
    // (between archive header end and primary index start).
    Bytes b = read_bytes(arc);
    const std::uint64_t region_start = blocks.front().offset;
    const std::uint64_t region_end = trl.primary_index_offset;
    ASSERT_GT(region_end, region_start + 4096u);

    std::mt19937_64 rng(20261224u);
    std::uniform_int_distribution<std::uint64_t> dist(region_start, region_end - 4096u);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> holes;
    for (int h = 0; h < 5; ++h) {
        const std::uint64_t off = dist(rng);
        holes.push_back({off, off + 4096u});
        std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(off), 4096, std::uint8_t{0});
    }

    // Determine exact expected damaged blocks and intact/lost file sets from byte intervals.
    std::set<std::uint64_t> damaged_blks;
    for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
        const std::uint64_t b0 = blocks[bi].offset;
        const std::uint64_t b1 = b0 + archive::kBlockHeaderSize + blocks[bi].stored_size;
        for (const auto& [h0, h1] : holes) {
            if (h0 < b1 && b0 < h1) {
                damaged_blks.insert(static_cast<std::uint64_t>(bi));
                break;
            }
        }
    }
    ASSERT_FALSE(damaged_blks.empty());

    std::set<std::string> expect_intact, expect_lost;
    for (const auto& [rel, bs] : file_blocks) {
        bool hit = false;
        for (const auto bid : bs)
            if (damaged_blks.contains(bid))
                hit = true;
        if (hit)
            expect_lost.insert(rel);
        else
            expect_intact.insert(rel);
    }
    ASSERT_FALSE(expect_intact.empty());
    ASSERT_FALSE(expect_lost.empty());

    const stdfs::path dmg = t.path() / "seeded_holes.pkra";
    write_bytes(dmg, b);

    SalvageOptions so;
    so.archive = dmg;
    so.destination = t.path() / "out";
    Progress pr;
    auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->index_recovered);
    EXPECT_EQ(r->restored_files.size(), expect_intact.size());
    EXPECT_EQ(r->lost_files.size(), expect_lost.size());
    EXPECT_EQ(r->restored_files.size() + r->lost_files.size(), expected.size());

    std::set<std::string> got_intact, got_lost;
    for (const auto& rf : r->restored_files) {
        got_intact.insert(rf.path);
        const std::string got = get(t.path() / "out" / rf.path);
        ASSERT_EQ(got.size(), expected.at(rf.path).size()) << rf.path;
        EXPECT_EQ(Blake3::hash(ByteSpan(reinterpret_cast<const std::uint8_t*>(got.data()), got.size())),
                  Blake3::hash(ByteSpan(reinterpret_cast<const std::uint8_t*>(expected.at(rf.path).data()),
                                        expected.at(rf.path).size())))
            << rf.path;
    }
    for (const auto& lf : r->lost_files) {
        got_lost.insert(lf.path);
        EXPECT_FALSE(lf.missing_blocks.empty()) << lf.path;
    }
    EXPECT_EQ(got_intact, expect_intact);
    EXPECT_EQ(got_lost, expect_lost);
}

TEST(Salvage, RestoresTimesAndHardLinksLikeExtract) {
    TempDir t;
    put(t.path() / "in/a.txt", make_payload(1, 5000, "A:"));
    put(t.path() / "in/sub/b.txt", make_payload(2, 5000, "B:"));
    std::error_code ec;
    stdfs::create_hard_link(t.path() / "in/a.txt", t.path() / "in/z_link.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    const auto past = stdfs::file_time_type::clock::now() - std::chrono::hours(24 * 400);
    for (const char* p : {"in/a.txt", "in/sub/b.txt", "in/sub"})
        stdfs::last_write_time(t.path() / p, past);
    Progress pr;
    ASSERT_TRUE(create_archive(separate_blocks(t), pr));

    SalvageOptions so;
    so.archive = t.path() / "arc.pkra";
    so.destination = t.path() / "out";
    so.restore_links = true;
    const auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->fully_intact()) << (r->warnings.empty() ? "" : r->warnings.front());
    EXPECT_EQ(r->restored_files.size(), 3u);
    for (const char* p : {"in/a.txt", "in/sub/b.txt", "in/sub"}) {
        // As a number: gtest cannot print the 128-bit duration that macOS uses here.
        const auto off = std::chrono::abs(stdfs::last_write_time(t.path() / "out" / p) - past);
        EXPECT_LT(std::chrono::duration<double>(off).count(), 2.0) << p;
    }
    EXPECT_TRUE(stdfs::equivalent(t.path() / "out/in/a.txt", t.path() / "out/in/z_link.txt"));

    // By default a hard link becomes a copy, and the report says so.
    const auto copies = run_salvage(so.archive, t.path() / "copies");
    ASSERT_TRUE(copies) << copies.error().message;
    EXPECT_FALSE(copies->fully_intact());
    EXPECT_FALSE(copies->warnings.empty());
    EXPECT_FALSE(stdfs::equivalent(t.path() / "copies/in/a.txt", t.path() / "copies/in/z_link.txt"));
    EXPECT_EQ(get(t.path() / "copies/in/z_link.txt"), get(t.path() / "in/a.txt"));
}

TEST(Salvage, HardLinkToALostFileIsListedAsLost) {
    TempDir t;
    put(t.path() / "in/a.txt", make_payload(1, kFullBlock, "A:"));
    put(t.path() / "in/keep.txt", make_payload(2, 5000, "K:"));
    std::error_code ec;
    stdfs::create_hard_link(t.path() / "in/a.txt", t.path() / "in/z_link.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    Progress pr;
    ASSERT_TRUE(create_archive(separate_blocks(t), pr));
    Bytes b = read_bytes(t.path() / "arc.pkra");
    {
        const auto reader = archive::ArchiveReader::open(t.path() / "arc.pkra");
        ASSERT_TRUE(reader);
        const auto& x = reader->index();
        ASSERT_NE(
            x
                .chunks[static_cast<std::size_t>(
                    x.streams[static_cast<std::size_t>(entry_named(x, "a.txt").stream)].chunks.front().first)]
                .block,
            x.chunks[static_cast<std::size_t>(
                         x.streams[static_cast<std::size_t>(entry_named(x, "keep.txt").stream)]
                             .chunks.front()
                             .first)]
                .block);
        destroy_stream(b, x, entry_named(x, "a.txt").stream);
    }
    write_bytes(t.path() / "bad.pkra", b);
    const auto r = run_salvage(t.path() / "bad.pkra", t.path() / "out");
    ASSERT_TRUE(r) << r.error().message;
    ASSERT_EQ(r->restored_files.size(), 1u);
    EXPECT_EQ(r->restored_files[0].path, "in/keep.txt");
    std::set<std::string> lost;
    for (const auto& f : r->lost_files) {
        lost.insert(f.path);
        EXPECT_EQ(f.missing_blocks.size(), 1u) << f.path;
    }
    EXPECT_EQ(lost, (std::set<std::string>{"in/a.txt", "in/z_link.txt"}));
    EXPECT_FALSE(stdfs::exists(t.path() / "out/in/a.txt"));
    EXPECT_FALSE(stdfs::exists(t.path() / "out/in/z_link.txt"));
}

#if defined(_WIN32)
TEST(Salvage, FileSurvivesTheLossOfItsAlternateStream) {
    TempDir t;
    const std::string body = make_payload(1, kFullBlock, "MAIN:");
    put(t.path() / "in/a.txt", body);
    {
        std::ofstream ads(t.path() / "in/a.txt:note", std::ios::binary);
        const std::string note = make_payload(2, kFullBlock, "NOTE:");
        ads.write(note.data(), static_cast<std::streamsize>(note.size()));
        ASSERT_TRUE(ads.good()) << "the test needs a file system with alternate data streams";
    }
    CreateOptions co = separate_blocks(t);
    co.scan.capture_alt_streams = true;
    Progress pr;
    ASSERT_TRUE(create_archive(co, pr));
    Bytes b = read_bytes(co.output);
    {
        const auto reader = archive::ArchiveReader::open(co.output);
        ASSERT_TRUE(reader);
        const auto& e = entry_named(reader->index(), "a.txt");
        ASSERT_EQ(e.meta.alt_streams.size(), 1u);
        destroy_stream(b, reader->index(), e.meta.alt_streams[0].stream);
    }
    write_bytes(t.path() / "bad.pkra", b);
    const auto r = run_salvage(t.path() / "bad.pkra", t.path() / "out");
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->lost_files.empty());
    EXPECT_EQ(get(t.path() / "out/in/a.txt"), body);
    ASSERT_FALSE(r->warnings.empty());
    EXPECT_NE(r->warnings.front().find("a.txt:note"), std::string::npos) << r->warnings.front();
}
#endif

TEST(Salvage, InsertedBytesMoveBlocksWithoutLosingThem) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 6, 32768, true, expected);
    Bytes b = read_bytes(arc);
    std::uint64_t first = 0;
    {
        const auto reader = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(reader);
        first = reader->index().blocks.front().offset;
    }
    b.insert(b.begin() + static_cast<std::ptrdiff_t>(first), 777, std::uint8_t{0x5A});
    write_bytes(t.path() / "shifted.pkra", b);
    const auto r = run_salvage(t.path() / "shifted.pkra", t.path() / "out");
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->index_source, "scanned");
    EXPECT_EQ(r->restored_files.size(), expected.size());
    EXPECT_TRUE(r->lost_files.empty());
    for (const auto& [rel, body] : expected)
        EXPECT_EQ(get(t.path() / "out" / rel), body) << rel;
    const std::string moved = std::format("found at offset {} instead of {}", first + 777, first);
    EXPECT_TRUE(std::ranges::any_of(r->warnings, [&](const std::string& w) { return w.contains(moved); }));
}

TEST(Salvage, RemovedBytesLoseOnlyTheFilesTheyBelongTo) {
    for (const bool redundant : {false, true}) {
        TempDir t;
        std::map<std::string, std::string> expected;
        const stdfs::path arc = build_separate_blocks(t, 4, redundant, expected);
        Bytes b = read_bytes(arc);
        std::uint64_t cut_at = 0;
        std::uint64_t cut = 0;
        {
            // More than one index record, so that the end of the last block lies
            // behind the index even where a second copy follows.
            const auto reader = archive::ArchiveReader::open(arc);
            ASSERT_TRUE(reader);
            const auto& blocks = reader->index().blocks;
            ASSERT_EQ(blocks.size(), 4u);
            cut_at = blocks[0].offset + archive::kBlockHeaderSize + 10;
            cut = blocks[1].offset + 10 - cut_at;
            ASSERT_GT(cut, reader->trailer().index_record_size);
        }
        const auto from = b.begin() + static_cast<std::ptrdiff_t>(cut_at);
        b.erase(from, from + static_cast<std::ptrdiff_t>(cut));
        write_bytes(t.path() / "cut.pkra", b);
        const auto r = run_salvage(t.path() / "cut.pkra", t.path() / "out");
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(r->index_source, "scanned");
        EXPECT_EQ(r->lost_files.size(), 2u);
        EXPECT_EQ(r->restored_files.size(), expected.size() - 2);
        for (const auto& f : r->restored_files)
            EXPECT_EQ(get(t.path() / "out" / f.path), expected.at(f.path)) << f.path;
    }
}

TEST(Salvage, NeverOverwritesTheArchiveItReads) {
    TempDir t;
    put(t.path() / "in/backup.pkra", make_payload(1, 5000, "not the archive"));
    put(t.path() / "in/other.txt", make_payload(2, 5000, "other"));
    CreateOptions co = separate_blocks(t);
    Progress pr;
    ASSERT_TRUE(create_archive(co, pr));
    const stdfs::path arc = t.path() / "out/in/backup.pkra";
    stdfs::create_directories(arc.parent_path());
    stdfs::copy_file(co.output, arc);
    const std::string before = get(arc);

    SalvageOptions so;
    so.archive = arc;
    so.destination = t.path() / "out";
    so.overwrite = true;
    const auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(get(arc), before);
    ASSERT_EQ(r->lost_files.size(), 1u);
    EXPECT_NE(r->lost_files.front().reason.find("the archive that is being read"), std::string::npos)
        << r->lost_files.front().reason;
    EXPECT_EQ(get(t.path() / "out/in/other.txt"), get(t.path() / "in/other.txt"));
}

TEST(Salvage, DryRunWithoutAnIndexReportsWhatARunWrites) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_separate_blocks(t, 4, false, expected);
    Bytes b = read_bytes(arc);
    {
        const auto reader = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(reader);
        std::fill_n(b.begin() + static_cast<std::ptrdiff_t>(reader->trailer().primary_index_offset),
                    static_cast<std::ptrdiff_t>(reader->trailer().index_record_size), std::uint8_t{0});
    }
    write_bytes(t.path() / "noindex.pkra", b);
    SalvageOptions so;
    so.archive = t.path() / "noindex.pkra";
    so.destination = t.path() / "out";
    so.dry_run = true;
    Progress pr;
    const auto all = salvage_archive(so, pr);
    ASSERT_TRUE(all) << all.error().message;
    EXPECT_EQ(all->raw_blocks_written, 4u);
    so.max_output_bytes = all->bytes_written * 5 / 8; // room for two of the four blocks
    const auto planned = salvage_archive(so, pr);
    ASSERT_TRUE(planned) << planned.error().message;
    EXPECT_FALSE(stdfs::exists(t.path() / "out"));
    so.dry_run = false;
    const auto done = salvage_archive(so, pr);
    ASSERT_TRUE(done) << done.error().message;
    EXPECT_EQ(done->intact_blocks.size(), 4u);
    EXPECT_EQ(done->raw_blocks_written, 2u);
    EXPECT_EQ(planned->raw_blocks_written, done->raw_blocks_written);
    EXPECT_EQ(planned->bytes_written, done->bytes_written);
    EXPECT_EQ(planned->warnings, done->warnings);
    ASSERT_EQ(planned->intact_blocks.size(), done->intact_blocks.size());
    for (std::size_t i = 0; i < done->intact_blocks.size(); ++i) {
        EXPECT_EQ(planned->intact_blocks[i].output_name, done->intact_blocks[i].output_name);
        EXPECT_EQ(planned->intact_blocks[i].form, done->intact_blocks[i].form);
    }
}

TEST(Salvage, ForgedBlockHeadersCannotMakeTheScanQuadratic) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 2, 4096, true, expected);
    std::uint64_t seed = 0;
    {
        const auto reader = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(reader);
        seed = archive::uuid_seed(reader->header().uuid);
    }
    // Every header claims everything after it as its payload: without a limit
    // the scan would read about 1.4 TB.
    Bytes b = read_bytes(arc);
    b.resize(archive::kHeaderSize);
    constexpr std::size_t kForged = 240'000;
    const std::uint64_t end = b.size() + kForged * archive::kBlockHeaderSize;
    for (std::size_t i = 0; i < kForged; ++i) {
        archive::BlockHeader h;
        h.block_id = i;
        h.stored_size = end - b.size() - archive::kBlockHeaderSize;
        h.raw_size = 1;
        h.payload_checksum = 1;
        const Bytes enc = archive::encode_block_header(h, seed);
        b.insert(b.end(), enc.begin(), enc.end());
    }
    write_bytes(t.path() / "forged.pkra", b);
    const auto start = std::chrono::steady_clock::now();
    const auto r = run_salvage(t.path() / "forged.pkra", t.path() / "out");
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(60));
    EXPECT_FALSE(r->index_recovered);
    EXPECT_TRUE(std::ranges::any_of(r->warnings,
                                    [](const std::string& w) { return w.contains("false block headers"); }));
}

TEST(Salvage, ManySmallBlocksDoNotEachCostAReadOfTheWholeBuffer) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 2, 4096, true, expected);
    std::uint64_t seed = 0;
    {
        const auto reader = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(reader);
        seed = archive::uuid_seed(reader->header().uuid);
    }
    // 22 MB of intact blocks. A scan that reads 4 MiB again behind each of them
    // would read 800 GB.
    Bytes b = read_bytes(arc);
    b.resize(archive::kHeaderSize);
    constexpr std::size_t kBlocks = 200'000;
    const Bytes payload(64, std::uint8_t{'x'});
    for (std::size_t i = 0; i < kBlocks; ++i) {
        archive::BlockHeader h;
        h.block_id = i;
        h.stored_size = payload.size();
        h.raw_size = payload.size();
        h.payload_checksum = xxh3_64(payload, seed);
        const Bytes enc = archive::encode_block_header(h, seed);
        b.insert(b.end(), enc.begin(), enc.end());
        b.insert(b.end(), payload.begin(), payload.end());
    }
    write_bytes(t.path() / "small.pkra", b);
    SalvageOptions so;
    so.archive = t.path() / "small.pkra";
    so.destination = t.path() / "out";
    so.dry_run = true;
    Progress pr;
    const auto start = std::chrono::steady_clock::now();
    const auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(60));
    EXPECT_EQ(r->intact_blocks.size(), kBlocks);
    EXPECT_TRUE(r->damaged_blocks.empty());
}

TEST(Salvage, BlocksThatMayNotFitTheDiskAreRefusedBeforeWriting) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 2, 4096, true, expected);
    std::uint64_t seed = 0;
    {
        const auto reader = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(reader);
        seed = archive::uuid_seed(reader->header().uuid);
    }
    // Intact blocks without an index that claim to unpack to 64 TiB.
    Bytes b = read_bytes(arc);
    b.resize(archive::kHeaderSize);
    const Bytes payload(64, std::uint8_t{'x'});
    for (std::uint64_t id = 0; id < (std::uint64_t{64} << 40) / archive::limits::max_block_raw; ++id) {
        archive::BlockHeader h;
        h.block_id = id;
        h.stored_size = payload.size();
        h.raw_size = archive::limits::max_block_raw;
        h.payload_checksum = xxh3_64(payload, seed);
        const Bytes enc = archive::encode_block_header(h, seed);
        b.insert(b.end(), enc.begin(), enc.end());
        b.insert(b.end(), payload.begin(), payload.end());
    }
    write_bytes(t.path() / "claims.pkra", b);

    const auto refused = run_salvage(t.path() / "claims.pkra", t.path() / "out");
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ErrorCode::limit_exceeded);
    EXPECT_FALSE(stdfs::exists(t.path() / "out" / "_salvaged_blocks"));
}

TEST(Salvage, MemoryAndOutputLimitsAreReported) {
    TempDir t;
    std::map<std::string, std::string> expected;
    const stdfs::path arc = build_multi_block_archive(t, 3, 1200000, true, expected);
    SalvageOptions so;
    so.archive = arc;
    so.destination = t.path() / "out";
    so.max_output_bytes = 1000;
    Progress pr;
    const auto refused = salvage_archive(so, pr);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ErrorCode::limit_exceeded);
    EXPECT_FALSE(stdfs::exists(so.destination));

    so.max_output_bytes = 0;
    so.limits.max_block_memory = 1000;
    const auto r = salvage_archive(so, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r->restored_files.empty());
    ASSERT_EQ(r->lost_files.size(), expected.size());
    EXPECT_TRUE(r->lost_files[0].missing_blocks.empty());
    EXPECT_NE(r->lost_files[0].reason.find("memory"), std::string::npos) << r->lost_files[0].reason;
}
