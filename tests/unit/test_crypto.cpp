// Archive encryption primitives (D-0067).
#include "archive/crypto.hpp"

#include <gtest/gtest.h>
#include <random>

using namespace packer;
using namespace packer::archive;

namespace {

constexpr std::uint64_t kOps = 1, kMem = 8192; // Argon2id's minimum cost keeps the tests fast
constexpr std::array<std::uint8_t, 16> kUuid{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

Bytes random_bytes(std::size_t n, unsigned seed) {
    std::mt19937 g(seed);
    Bytes b(n);
    for (auto& c : b)
        c = static_cast<std::uint8_t>(g());
    return b;
}

ArchiveKeys make_keys(EncryptionRecord& record, std::string_view password = "correct horse") {
    auto k = ArchiveKeys::create(password, kOps, kMem, kUuid, record);
    EXPECT_TRUE(k) << k.error().message;
    return std::move(*k);
}

} // namespace

TEST(Crypto, BlocksRoundTripSegmentBySegment) {
    EncryptionRecord rec;
    const ArchiveKeys k = make_keys(rec);
    const std::size_t seg = std::size_t{1} << kSegmentLog;
    for (const std::size_t n : {std::size_t{0}, std::size_t{1}, seg - 1, seg, seg + 1, 3 * seg + 5}) {
        const Bytes plain = random_bytes(n, static_cast<unsigned>(n));
        const Bytes sealed = k.seal_block(7, plain);
        EXPECT_EQ(sealed.size(), ArchiveKeys::sealed_size(n, kSegmentLog)) << n;
        auto back = k.open_block(7, sealed);
        ASSERT_TRUE(back) << n << ": " << back.error().message;
        EXPECT_EQ(*back, plain) << n;
    }
    const Bytes plain = random_bytes(1000, 9);
    EXPECT_NE(k.seal_index(plain), k.seal_block(0, plain)); // separate subkeys and domains
    auto index = k.open_index(k.seal_index(plain));
    ASSERT_TRUE(index);
    EXPECT_EQ(*index, plain);
}

TEST(Crypto, TheSamePasswordOpensTheArchiveAndAWrongOneIsRefused) {
    EncryptionRecord rec;
    const ArchiveKeys k = make_keys(rec);
    const Bytes plain = random_bytes(5000, 1);
    const Bytes sealed = k.seal_block(3, plain);
    auto again = ArchiveKeys::open("correct horse", rec, kUuid, kMem);
    ASSERT_TRUE(again) << again.error().message;
    auto back = again->open_block(3, sealed);
    ASSERT_TRUE(back);
    EXPECT_EQ(*back, plain);
    auto wrong = ArchiveKeys::open("correct hors", rec, kUuid, kMem);
    ASSERT_FALSE(wrong);
    EXPECT_EQ(wrong.error().code, ErrorCode::authentication_failed);
    // The key record belongs to its archive and its parameters.
    std::array<std::uint8_t, 16> other = kUuid;
    other[0] ^= 1;
    auto moved = ArchiveKeys::open("correct horse", rec, other, kMem);
    ASSERT_FALSE(moved);
    EXPECT_EQ(moved.error().code, ErrorCode::authentication_failed);
    EncryptionRecord bigger = rec;
    bigger.segment_log = 21;
    EXPECT_EQ(ArchiveKeys::open("correct horse", bigger, kUuid, kMem).error().code,
              ErrorCode::authentication_failed);
}

TEST(Crypto, AlteredMovedReorderedOrTruncatedSegmentsFailAuthentication) {
    EncryptionRecord rec;
    const ArchiveKeys k = make_keys(rec);
    const std::size_t full = (std::size_t{1} << kSegmentLog) + kTagSize;
    const Bytes plain = random_bytes(3 * (std::size_t{1} << kSegmentLog) + 100, 4);
    const Bytes sealed = k.seal_block(5, plain);
    auto fails = [&](std::uint64_t id, const Bytes& s) {
        auto r = k.open_block(id, s);
        return !r && r.error().code == ErrorCode::corrupt;
    };
    Bytes flipped = sealed;
    flipped[full + 10] ^= 0x01;
    EXPECT_TRUE(fails(5, flipped));
    EXPECT_TRUE(fails(6, sealed)); // another block's position
    Bytes swapped = sealed;
    std::swap_ranges(swapped.begin(), swapped.begin() + static_cast<std::ptrdiff_t>(full),
                     swapped.begin() + static_cast<std::ptrdiff_t>(full));
    EXPECT_TRUE(fails(5, swapped));
    EXPECT_TRUE(fails(5, Bytes(sealed.begin(),
                               sealed.begin() + static_cast<std::ptrdiff_t>(2 * full)))); // cut at a boundary
    EXPECT_TRUE(fails(5, Bytes(sealed.begin(), sealed.end() - 1)));
    EXPECT_TRUE(fails(5, Bytes(kTagSize - 1)));
    EXPECT_TRUE(fails(5, Bytes(sealed.begin(), sealed.begin() + static_cast<std::ptrdiff_t>(full + 3))));
    EXPECT_FALSE(k.open_index(k.seal_block(0, plain))); // a block is not an index
}

TEST(Crypto, TheKeyRecordIsCheckedBeforeItIsUsed) {
    EncryptionRecord rec;
    (void)make_keys(rec);
    const Bytes b = encode_encryption_record(rec, 42);
    ASSERT_EQ(b.size(), kEncryptionRecordSize);
    auto back = decode_encryption_record(b, 42);
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(back->salt, rec.salt);
    EXPECT_EQ(back->wrapped_key, rec.wrapped_key);
    EXPECT_EQ(back->opslimit, kOps);
    EXPECT_EQ(back->memlimit, kMem);
    EXPECT_FALSE(decode_encryption_record(b, 43)); // another archive's seed
    Bytes damaged = b;
    damaged[40] ^= 1;
    EXPECT_EQ(decode_encryption_record(damaged, 42).error().code, ErrorCode::corrupt);
    EXPECT_FALSE(decode_encryption_record(ByteSpan(b).first(127), 42));
    // A record asking for more memory than allowed is refused before Argon2id runs.
    EncryptionRecord greedy = rec;
    greedy.memlimit = 1ull << 40;
    EXPECT_EQ(ArchiveKeys::open("correct horse", greedy, kUuid, 1ull << 30).error().code,
              ErrorCode::limit_exceeded);
    EncryptionRecord slow = rec;
    slow.opslimit = kMaxOpslimit + 1;
    EXPECT_EQ(ArchiveKeys::open("correct horse", slow, kUuid, 1ull << 30).error().code, ErrorCode::corrupt);
}

TEST(Crypto, EveryArchiveDrawsItsOwnSaltAndKey) {
    EncryptionRecord a, b;
    const ArchiveKeys ka = make_keys(a);
    const ArchiveKeys kb = make_keys(b);
    EXPECT_NE(a.salt, b.salt);
    EXPECT_NE(a.wrapped_key, b.wrapped_key);
    const Bytes plain = random_bytes(100, 2);
    EXPECT_NE(ka.seal_block(0, plain), kb.seal_block(0, plain));
}
