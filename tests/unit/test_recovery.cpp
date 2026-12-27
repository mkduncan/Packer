// The recovery record (format 1.2): what it adds to an archive, which damage
// `packer repair` undoes to the byte, and how it stops when there is too much.
#include "archive/codec.hpp"
#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "archive/reader.hpp"
#include "archive/recovery.hpp"
#include "config/profile.hpp"
#include "core/erasure_code.hpp"
#include "engine/create.hpp"
#include "engine/inspect.hpp"
#include "engine/repair.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <numeric>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace packer;
using namespace packer::engine;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

constexpr std::size_t kSector = archive::kSectorSize;

Bytes read_bytes(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    const std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return {s.begin(), s.end()};
}

void write_bytes(const stdfs::path& p, const Bytes& b) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes random_bytes(std::size_t n, std::uint32_t seed) {
    std::mt19937 g(seed);
    Bytes b(n);
    for (auto& c : b)
        c = static_cast<std::uint8_t>(g());
    return b;
}

// An archive of data that cannot be compressed.
Bytes make_archive(const TempDir& t, std::size_t content, unsigned percent, unsigned threads = 2,
                   std::string_view password = {}) {
    stdfs::create_directories(t / "in");
    write_bytes(t / "in/data.bin", random_bytes(content, 7));
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "whole.pkra";
    o.profile = *config::find_builtin("Quick");
    o.overwrite = true;
    o.deterministic = password.empty();
    if (!password.empty())
        o.encryption = archive::EncryptOptions{password, 1, 8192};
    o.threads = threads;
    o.recovery_percent = percent;
    Progress pr;
    const auto r = create_archive(o, pr);
    EXPECT_TRUE(r) << r.error().message;
    EXPECT_TRUE(r && r->post_write_verified);
    EXPECT_EQ(r && r->recovery_bytes != 0, percent != 0);
    return read_bytes(o.output);
}

struct Repaired {
    Result<RepairReport> report;
    Bytes bytes; // empty when nothing was written
};

Repaired repair(const TempDir& t, const Bytes& damaged, unsigned threads = 2) {
    write_bytes(t / "bad.pkra", damaged);
    RepairOptions o;
    o.archive = t / "bad.pkra";
    o.output = t / "good.pkra";
    o.threads = threads;
    stdfs::remove(o.output);
    Progress pr;
    Repaired r{repair_archive(o, pr), {}};
    if (stdfs::exists(o.output))
        r.bytes = read_bytes(o.output);
    EXPECT_EQ(read_bytes(o.archive), damaged) << "the damaged file was changed";
    return r;
}

void damage_sector(Bytes& b, std::uint64_t sector, std::mt19937& g) {
    const auto at = static_cast<std::size_t>(sector) * kSector;
    for (std::size_t i = at; i < std::min(b.size(), at + kSector); ++i)
        b[i] = static_cast<std::uint8_t>(b[i] ^ (1 + g() % 255));
}

archive::RecoveryLayout layout_of(const TempDir& t) {
    const auto f = fs::InputFile::open(t / "whole.pkra");
    const auto r = archive::find_recovery_record(*f, stdfs::file_size(t / "whole.pkra"),
                                                 [](std::uint64_t) { return Status{}; });
    EXPECT_TRUE(r && *r);
    return (*r)->layout;
}

struct FaultHook {
    explicit FaultHook(fs::testing::FaultHook h) { fs::testing::set_fault_hook(std::move(h)); }
    ~FaultHook() { fs::testing::set_fault_hook({}); }
    FaultHook(const FaultHook&) = delete;
    FaultHook& operator=(const FaultHook&) = delete;
};

} // namespace

TEST(Recovery, LayoutFollowsFromSizeAndParity) {
    using archive::recovery_layout;
    for (const std::uint64_t sectors : {1ull, 2ull, 25ull, 256ull, 13979ull, 262145ull, 5'000'000ull})
        for (const unsigned percent : {1u, 3u, 10u, 50u}) {
            const std::uint64_t offset = sectors * kSector,
                                parity = archive::recovery_parity(offset, percent);
            EXPECT_EQ(parity, (sectors * percent + 99) / 100);
            const auto l = recovery_layout(offset, parity);
            ASSERT_TRUE(l) << l.error().message;
            std::uint64_t data = 0, all_parity = 0, at = offset;
            for (const auto& s : l->segments) {
                EXPECT_EQ(s.first, data);
                EXPECT_EQ(s.offset, at);
                EXPECT_LE(s.parity, 16384u);
                EXPECT_GE(s.parity, 1u);
                EXPECT_GE(s.control * 496, s.data + s.parity);
                EXPECT_GE(s.control_parity, std::max(2 * s.control, std::min<std::uint64_t>(s.parity, 8)));
                EXPECT_EQ(s.parity_offset(), s.offset + s.controls_before() * kSector);
                EXPECT_EQ(s.control_offset(s.controls() - 1),
                          s.offset + (s.controls() + s.parity - 1) * kSector);
                data += s.data;
                all_parity += s.parity;
                at += (s.controls() + s.parity) * kSector;
            }
            EXPECT_EQ(data, sectors);
            EXPECT_EQ(all_parity, parity);
            EXPECT_EQ(l->archive_size, at + archive::kTrailerSize);
        }
    EXPECT_FALSE(recovery_layout(0, 1));
    EXPECT_FALSE(recovery_layout(4097, 1));
    EXPECT_FALSE(recovery_layout(100 * kSector, 0));
    EXPECT_FALSE(recovery_layout(201 * kSector, 2)); // less than 1%
    EXPECT_FALSE(recovery_layout(100 * kSector, 51));
    EXPECT_FALSE(recovery_layout(~std::uint64_t{0} << 12, 1ull << 51));
}

TEST(Recovery, OnlyAnArchiveWithARecordIsFormat12) {
    const TempDir t;
    const Bytes plain = make_archive(t, 300'000, 0), with = make_archive(t, 300'000, 3);
    const auto h0 = archive::decode_header(plain), h1 = archive::decode_header(with);
    ASSERT_TRUE(h0 && h1);
    EXPECT_EQ(h0->format_minor, 1);
    EXPECT_EQ(h0->optional_features & archive::optional_feature::recovery_record, 0u);
    EXPECT_EQ(h1->format_minor, 2);
    EXPECT_NE(h1->optional_features & archive::optional_feature::recovery_record, 0u);
    EXPECT_EQ(h1->min_reader_minor, 1) << "earlier versions could not read it";
    // The blocks are the same bytes in both.
    const auto blocks = archive::ArchiveReader::open(t / "whole.pkra");
    ASSERT_TRUE(blocks);
    const auto& last = blocks->index().blocks.back();
    const auto end = static_cast<std::ptrdiff_t>(last.offset + archive::kBlockHeaderSize + last.stored_size);
    EXPECT_TRUE(std::equal(plain.begin() + archive::kHeaderSize, plain.begin() + end,
                           with.begin() + archive::kHeaderSize));
    const auto s = summarize(*blocks, false);
    EXPECT_EQ(s.recovery_data_sectors, layout_of(t).record_offset / kSector);
    EXPECT_EQ(s.recovery_parity_sectors, layout_of(t).parity);
}

TEST(Recovery, TheRecordDoesNotDependOnThreadsOrProcessor) {
    const TempDir t;
    const Bytes one = make_archive(t, 900'000, 20, 1);
    EXPECT_EQ(make_archive(t, 900'000, 20, 2), one);
    EXPECT_EQ(make_archive(t, 900'000, 20, 8), one);
    for (const auto most : {erasure::Products::tables, erasure::Products::narrow}) {
        erasure::testing::limit_products(most);
        const Bytes other = make_archive(t, 900'000, 20, 2);
        erasure::testing::limit_products(erasure::Products::wide);
        EXPECT_EQ(other, one) << static_cast<int>(most);
    }
}

// Sectors hit at random, also those of the record itself: as many as there is parity
// are repaired to the byte.
TEST(Recovery, DamageUpToTheParityIsRepaired) {
    const TempDir t;
    std::mt19937 g(11);
    for (const auto& [content, percent] :
         {std::pair<std::size_t, unsigned>{20'000, 3}, {700'000, 3}, {1'100'000, 10}, {3'000'000, 7}}) {
        const Bytes whole = make_archive(t, content, percent);
        const auto l = layout_of(t);
        ASSERT_EQ(l.archive_size, whole.size());
        std::vector<std::uint64_t> sectors((whole.size() + kSector - 1) / kSector);
        for (int pattern = 0; pattern < 20; ++pattern) {
            std::iota(sectors.begin(), sectors.end(), std::uint64_t{0});
            std::ranges::shuffle(sectors, g);
            Bytes bad = whole;
            const std::uint64_t n = pattern % 2 ? l.parity : 1 + g() % l.parity;
            for (std::uint64_t i = 0; i < n; ++i)
                damage_sector(bad, sectors[static_cast<std::size_t>(i)], g);
            const auto r = repair(t, bad, 1 + pattern % 4);
            ASSERT_TRUE(r.report) << r.report.error().message;
            ASSERT_TRUE(r.report->written) << content << " " << pattern << ": " << r.report->unrepairable;
            ASSERT_EQ(r.bytes, whole) << content << " " << pattern;
        }
    }
}

TEST(Recovery, OneSectorMoreFailsAndWritesNothing) {
    const TempDir t;
    std::mt19937 g(12);
    const Bytes whole = make_archive(t, 1'100'000, 5);
    const auto l = layout_of(t);
    Bytes bad = whole;
    for (std::uint64_t i = 0; i < l.parity; ++i)
        damage_sector(bad, 3 * i, g);
    EXPECT_EQ(repair(t, bad).bytes, whole);
    damage_sector(bad, 1, g);
    const auto r = repair(t, bad);
    ASSERT_TRUE(r.report);
    EXPECT_FALSE(r.report->written);
    EXPECT_EQ(r.report->damaged_data, l.parity + 1);
    EXPECT_EQ(r.report->unrepairable, std::to_string(l.parity + 1) + " sectors are damaged, and " +
                                          std::to_string(l.parity) + " can be repaired");
    EXPECT_TRUE(r.bytes.empty());
    // Lost parity counts as well: here the data alone would be within the budget.
    bad = whole;
    for (std::uint64_t i = 1; i < l.parity; ++i)
        damage_sector(bad, 3 * i, g);
    const std::uint64_t parity = l.segments[0].parity_offset() / kSector;
    damage_sector(bad, parity, g);
    EXPECT_EQ(repair(t, bad).bytes, whole);
    damage_sector(bad, parity + 1, g);
    const auto r2 = repair(t, bad);
    ASSERT_TRUE(r2.report);
    EXPECT_FALSE(r2.report->unrepairable.empty());
    EXPECT_TRUE(r2.bytes.empty());
    // Nor is a temporary file left behind.
    for (const auto& e : stdfs::directory_iterator(t.path()))
        EXPECT_EQ(e.path().string().find(fs::kTempMarker), std::string::npos) << e.path();
}

// The sectors with checksums have parity of their own. Lost ones do not count against
// the rest, but when too few are left, nothing can be repaired.
TEST(Recovery, AThirdOfTheChecksumsMustBeLeft) {
    const TempDir t;
    std::mt19937 g(13);
    const Bytes whole = make_archive(t, 3'000'000, 7);
    const auto l = layout_of(t);
    ASSERT_EQ(l.segments.size(), 1U);
    const auto& s = l.segments[0];
    ASSERT_GT(s.parity, s.control_parity + 1);
    ASSERT_LE(3 * s.control, s.controls());
    Bytes bad = whole;
    for (std::uint64_t i = 0; i < s.control_parity; ++i)
        damage_sector(bad, s.control_offset(i) / kSector, g);
    Bytes both = bad;
    for (std::uint64_t i = 0; i < s.parity; ++i)
        damage_sector(both, 3 * i, g);
    EXPECT_EQ(repair(t, both).bytes, whole);
    damage_sector(bad, s.control_offset(s.control_parity) / kSector, g);
    const auto r = repair(t, bad);
    ASSERT_TRUE(r.report);
    EXPECT_EQ(r.report->unrepairable,
              std::to_string(s.control_parity + 1) + " of the " + std::to_string(s.controls()) +
                  " sectors with checksums are damaged, and " + std::to_string(s.control_parity) + " can be");
    EXPECT_TRUE(r.bytes.empty());
}

TEST(Recovery, RunsOfDamageAndMissingEndsAreRepaired) {
    const TempDir t;
    std::mt19937 g(13);
    const Bytes whole = make_archive(t, 2'000'000, 10);
    const auto l = layout_of(t);
    const auto parity = static_cast<std::size_t>(l.parity);
    const std::size_t sectors = whole.size() / kSector;
    // A run of the full length, everywhere it can lie.
    for (std::size_t first = 0; first <= sectors + 1 - parity; first += 23) {
        Bytes bad = whole;
        for (std::size_t i = 0; i < parity; ++i)
            damage_sector(bad, first + i, g);
        const auto r = repair(t, bad);
        ASSERT_TRUE(r.report && r.report->written) << first;
        ASSERT_EQ(r.bytes, whole) << first;
    }
    // A file that lost its end, and one that something was added to.
    for (const std::size_t lost : {std::size_t{1}, std::size_t{64}, std::size_t{65}, parity * kSector}) {
        const auto r = repair(t, Bytes(whole.begin(), whole.end() - static_cast<std::ptrdiff_t>(lost)));
        ASSERT_TRUE(r.report) << lost << r.report.error().message;
        EXPECT_TRUE(r.report->end_damaged);
        ASSERT_EQ(r.bytes, whole) << lost;
    }
    Bytes longer = whole;
    longer.insert(longer.end(), 10'000, 0x55);
    EXPECT_EQ(repair(t, longer).bytes, whole);
    // Nothing is left of the record.
    const auto none =
        repair(t, Bytes(whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(l.record_offset)));
    ASSERT_FALSE(none.report);
    EXPECT_EQ(none.report.error().code, ErrorCode::not_found);
}

TEST(Recovery, AnIntactArchiveIsLeftAlone) {
    const TempDir t;
    const Bytes whole = make_archive(t, 200'000, 3);
    const auto r = repair(t, whole);
    ASSERT_TRUE(r.report);
    EXPECT_FALSE(r.report->damaged());
    EXPECT_TRUE(r.bytes.empty());
    const auto plain = repair(t, make_archive(t, 200'000, 0));
    ASSERT_FALSE(plain.report);
    EXPECT_EQ(plain.report.error().code, ErrorCode::not_found);

    RepairOptions o;
    o.archive = o.output = t / "whole.pkra";
    o.overwrite = true;
    Progress pr;
    const auto same = repair_archive(o, pr);
    ASSERT_FALSE(same);
    EXPECT_EQ(same.error().code, ErrorCode::invalid_argument);
}

// A disk that reports an error for a sector loses that sector, not the whole read.
TEST(Recovery, SectorsThatCannotBeReadAreRepaired) {
    const TempDir t;
    const Bytes whole = make_archive(t, 900'000, 5);
    const auto l = layout_of(t);
    const std::vector<std::uint64_t> bad = {0, 17, 18, l.record_offset / kSector + 5};
    ASSERT_LE(bad.size(), l.parity);
    const FaultHook hook(
        [&](fs::testing::IoOp op, const stdfs::path& p, std::uint64_t offset, std::size_t size) {
            const bool hit = op == fs::testing::IoOp::read && p.filename() == "bad.pkra" &&
                             std::ranges::any_of(bad, [&](std::uint64_t s) {
                                 return s * kSector < offset + size && offset < (s + 1) * kSector;
                             });
            return hit ? EIO : 0;
        });
    write_bytes(t / "bad.pkra", whole);
    RepairOptions o;
    o.archive = t / "bad.pkra";
    o.output = t / "good.pkra";
    Progress pr;
    const auto r = repair_archive(o, pr);
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_EQ(r->damaged_data + r->damaged_parity + r->damaged_controls, bad.size());
    EXPECT_EQ(read_bytes(o.output), whole);
}

TEST(Recovery, AnEncryptedArchiveIsRepairedWithoutThePassword) {
    const TempDir t;
    std::mt19937 g(14);
    const Bytes whole = make_archive(t, 600'000, 5, 2, "secret");
    Bytes bad = whole;
    damage_sector(bad, 0, g); // the header and the key record
    damage_sector(bad, 40, g);
    EXPECT_EQ(repair(t, bad).bytes, whole);
}

// An archive can hold another one that has a record, at an offset where its
// sectors look like those of the outer file.
TEST(Recovery, TheRecordOfAnInnerArchiveIsNotUsed) {
    const TempDir t;
    const Bytes inner = make_archive(t, 200'000, 5);
    Bytes outer(kSector, 0);
    outer.insert(outer.end(), inner.begin(), inner.end());
    const auto r = repair(t, outer);
    ASSERT_FALSE(r.report);
    EXPECT_EQ(r.report.error().code, ErrorCode::not_found);
}

TEST(Recovery, VerificationReportsADamagedRecord) {
    const TempDir t;
    std::mt19937 g(15);
    Bytes b = make_archive(t, 400'000, 5);
    const auto l = layout_of(t);
    Progress pr;
    auto v = verify_archive(t / "whole.pkra", {}, pr);
    ASSERT_TRUE(v);
    EXPECT_EQ(v->recovery_warning, "");
    damage_sector(b, l.segments[0].parity_offset() / kSector, g);
    damage_sector(b, l.record_offset / kSector, g);
    write_bytes(t / "whole.pkra", b);
    v = verify_archive(t / "whole.pkra", {}, pr);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->ok()) << "the content is intact";
    EXPECT_EQ(v->recovery_warning,
              "2 sectors of the recovery record are damaged; 'repair' writes a whole one");
}

// Control sectors count only at their own offset, and a record alone brings nothing back.
TEST(Recovery, ARecordWithoutItsArchiveIsRefused) {
    const TempDir t;
    const Bytes whole = make_archive(t, 2'000'000, 50);
    const auto l = layout_of(t);
    Bytes tail(whole.begin() + static_cast<std::ptrdiff_t>(l.record_offset), whole.end());
    const auto r = repair(t, tail);
    ASSERT_FALSE(r.report);
    EXPECT_EQ(r.report.error().code, ErrorCode::not_found);
    Bytes hole = whole;
    std::fill_n(hole.begin(), static_cast<std::ptrdiff_t>(l.record_offset), std::uint8_t{0});
    const auto lost = repair(t, hole);
    ASSERT_TRUE(lost.report);
    EXPECT_FALSE(lost.report->unrepairable.empty());
    EXPECT_TRUE(lost.bytes.empty());
}
