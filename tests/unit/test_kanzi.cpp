// Kanzi codec (D-0059): every level round-trips; a stream of several Kanzi
// blocks is the same with one or four encoder threads; the decoder checks
// the stream header against the stored parameters and the recorded size
// before Kanzi allocates anything; the history is one Kanzi block; the decode
// memory grows with the models.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"

#include <gtest/gtest.h>
#include <random>
#include <string>

using namespace packer;

namespace {

const BlockMethod& codec() {
    return codecs::kanzi();
}

Bytes mixed(std::size_t n, std::uint32_t seed) {
    static const char* words[] = {"archive ", "kanzi ",  "transform ", "entropy ", "block ",
                                  "\n",       "stream ", "lossless ",  "codec ",   "context "};
    std::mt19937 g(seed);
    Bytes b;
    while (b.size() < n) {
        if (g() % 8 == 0) {
            for (int i = 0; i < 16; ++i)
                b.push_back(static_cast<std::uint8_t>(g()));
        } else {
            const std::string w = words[g() % 10];
            b.insert(b.end(), w.begin(), w.end());
        }
    }
    b.resize(n);
    return b;
}

ParamValues params(std::int64_t level, std::int64_t block_mib = 0) {
    return {level, block_mib};
}

bool rejected(ByteSpan enc, const ParamValues& p, std::size_t size) {
    Bytes out(size);
    const Status s = codec().decode(enc, out, p, {});
    return !s && s.error().code == ErrorCode::corrupt;
}

} // namespace

TEST(Kanzi, IsRegisteredWithoutAStablePublicFormat) {
    const auto* e = Registry::instance().find("kanzi");
    ASSERT_TRUE(e && e->block);
    EXPECT_EQ(e->info.id, method_id::kanzi);
    EXPECT_EQ(e->info.kind, MethodKind::codec);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_FALSE(e->info.stable_public_format);
    EXPECT_EQ(e->info.license, "Apache-2.0");
}

TEST(Kanzi, EveryLevelRoundTripsAndNeedsItsOwnParameters) {
    const Bytes in = mixed(300000, 1);
    for (std::int64_t level = 0; level <= 9; ++level) {
        SCOPED_TRACE("level " + std::to_string(level));
        auto enc = codec().encode(in, params(level), {});
        ASSERT_TRUE(enc) << enc.error().message;
        EXPECT_EQ(std::string(enc->begin(), enc->begin() + 4), "KANZ");
        Bytes out(in.size());
        ASSERT_TRUE(codec().decode(*enc, out, params(level), {}));
        EXPECT_EQ(out, in);
        if (level > 0) {
            EXPECT_LT(enc->size(), in.size());
        }
        // Another level's transforms or entropy coder (levels 8 and 9
        // share their transforms, not their entropy coder).
        EXPECT_TRUE(rejected(*enc, params((level + 1) % 10), in.size()));
    }
}

TEST(Kanzi, SeveralBlocksGiveTheSameStreamWithOneOrFourThreads) {
    const Bytes in = mixed(3u << 20, 2);
    BlockContext one, four;
    four.threads = 4;
    auto a = codec().encode(in, params(5, 1), one);
    auto b = codec().encode(in, params(5, 1), four);
    ASSERT_TRUE(a && b);
    EXPECT_EQ(*a, *b);
    Bytes out(in.size());
    ASSERT_TRUE(codec().decode(*a, out, params(5, 1), {}));
    EXPECT_EQ(out, in);
    // The stored block size must be the stream's.
    EXPECT_TRUE(rejected(*a, params(5, 2), in.size()));
}

TEST(Kanzi, TheHeaderIsCheckedBeforeDecoding) {
    const Bytes in = mixed(100000, 3);
    auto enc = codec().encode(in, params(6), {});
    ASSERT_TRUE(enc);
    // Header bits: type 0-31, version 32-35, checksum size 36-37.
    auto flip = [&](std::size_t bit) {
        Bytes b = *enc;
        b[bit / 8] ^= static_cast<std::uint8_t>(0x80u >> (bit % 8));
        return b;
    };
    EXPECT_TRUE(rejected(flip(0), params(6), in.size()));  // type
    EXPECT_TRUE(rejected(flip(35), params(6), in.size())); // version 7 -> 6, which Kanzi would still read
    EXPECT_TRUE(rejected(flip(32), params(6), in.size())); // version 7 -> 15
    EXPECT_TRUE(rejected(flip(37), params(6), in.size())); // block checksums
    // A declared size other than the recorded one, and a truncated header.
    EXPECT_TRUE(rejected(*enc, params(6), in.size() + 1));
    EXPECT_TRUE(rejected(ByteSpan(*enc).first(12), params(6), in.size()));
    // A payload of another level never reaches the library's allocations:
    // level 9's models are not built for a level 6 block.
    EXPECT_TRUE(rejected(*enc, params(9), in.size()));
}

TEST(Kanzi, TheKanziBlockIsTheHistoryAndCanBeLimited) {
    // Deduplication leaves repeats within this distance to the codec.
    EXPECT_EQ(codec().dictionary_size(params(9), 100u << 20), 32u << 20);
    EXPECT_EQ(codec().dictionary_size(params(3), 5000), 5008u);
    EXPECT_EQ(codec().dictionary_size(params(3, 2), 100u << 20), 2u << 20);
    const auto q = codec().limit_dictionary(params(9), 100u << 20, (8u << 20) + 5);
    ASSERT_TRUE(q);
    EXPECT_EQ(*q, params(9, 8));
    EXPECT_EQ(codec().limit_dictionary(params(9), 4000, 4096), params(9));
    EXPECT_FALSE(codec().limit_dictionary(params(9), 100u << 20, 512u << 10));
}

TEST(Kanzi, DecodeMemoryCoversTheContextMixingModels) {
    const std::uint64_t raw = 32u << 20;
    const std::uint64_t l3 = codec().decode_memory(params(3), raw);
    const std::uint64_t l8 = codec().decode_memory(params(8), raw);
    const std::uint64_t l9 = codec().decode_memory(params(9), raw);
    EXPECT_GE(l3, raw + 3 * (4u << 20));
    // Level 8 with a 16 MiB Kanzi block: TPAQ's 128 MiB state table and
    // 64 MiB of hashes at least; level 9 with 32 MiB: four times both.
    EXPECT_GE(l8, raw + (128u << 20) + (64u << 20));
    EXPECT_GE(l9, raw + (512u << 20) + (256u << 20));
    // Small blocks take small Kanzi blocks and models.
    EXPECT_LT(codec().decode_memory(params(9), 4096), 100u << 20);
}
