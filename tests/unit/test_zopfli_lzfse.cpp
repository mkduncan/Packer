// Zopfli and LZFSE codecs (D-0059). Zopfli's output is raw DEFLATE: zlib
// inflates it, across Zopfli's 1,000,000-byte master blocks, and it is
// smaller than libdeflate's level 9. LZFSE picks its block kind by input
// (LZVN under 4 KiB, LZFSE above, raw when nothing is gained), and the
// decoder takes streams of several blocks but nothing after the end marker.
#include "codecs/codecs.hpp"
#include "codecs/zopfli_oom.h"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"

#include <cstdlib>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <zlib.h>

using namespace packer;

namespace {

Bytes random_bytes(std::size_t n, std::uint32_t seed) {
    std::mt19937 g(seed);
    Bytes b(n);
    for (auto& x : b)
        x = static_cast<std::uint8_t>(g());
    return b;
}

Bytes text_bytes(std::size_t n, std::uint32_t seed) {
    static const char* words[] = {"archive ", "packer ",   "zopfli ", "window ", "entropy ", "block ",
                                  "stream ",  "lossless ", "codec ",  "match ",  "\n"};
    std::mt19937 g(seed);
    Bytes b;
    while (b.size() < n) {
        const std::string w = words[g() % 11];
        b.insert(b.end(), w.begin(), w.end());
    }
    b.resize(n);
    return b;
}

// zlib's raw inflater; the whole stream must be used.
std::optional<Bytes> zlib_inflate(ByteSpan in, std::size_t size) {
    z_stream z{};
    if (inflateInit2(&z, -15) != Z_OK)
        return std::nullopt;
    Bytes out(size + 1);
    z.next_in = const_cast<Bytef*>(in.data());
    z.avail_in = static_cast<uInt>(in.size());
    z.next_out = out.data();
    z.avail_out = static_cast<uInt>(out.size());
    const int r = inflate(&z, Z_FINISH);
    const bool ok = r == Z_STREAM_END && z.avail_in == 0;
    out.resize(z.total_out);
    inflateEnd(&z);
    if (!ok)
        return std::nullopt;
    return out;
}

const BlockMethod& zopfli() {
    return codecs::zopfli();
}
const BlockMethod& lzfse() {
    return codecs::lzfse();
}

std::string magic(ByteSpan b, std::size_t at) {
    return std::string(b.begin() + at, b.begin() + at + 4);
}

void le32(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

} // namespace

TEST(Zopfli, IsRegisteredAsAStablePublicCodec) {
    const auto* e = Registry::instance().find("zopfli");
    ASSERT_TRUE(e && e->block);
    EXPECT_EQ(e->info.id, method_id::zopfli);
    EXPECT_EQ(e->info.kind, MethodKind::codec);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_TRUE(e->info.stable_public_format);
    EXPECT_EQ(e->info.license, "Apache-2.0");
}

TEST(Zopfli, ZlibInflatesItsOutputWhichIsSmallerThanLibdeflateLevel9) {
    const Bytes in = text_bytes(300000, 1);
    auto z = zopfli().encode(in, {15}, {});
    ASSERT_TRUE(z) << z.error().message;
    const auto inflated = zlib_inflate(*z, in.size());
    ASSERT_TRUE(inflated);
    EXPECT_EQ(*inflated, in);
    // Through the registry: zlib.h's Z_PREFIX macros rename `deflate`.
    auto d = Registry::instance().find("deflate")->block->encode(in, {9}, {});
    ASSERT_TRUE(d);
    EXPECT_LT(z->size(), d->size());
    // The iteration count changes the encoder's search, not the format.
    auto quick = zopfli().encode(in, {1}, {});
    ASSERT_TRUE(quick);
    EXPECT_EQ(zlib_inflate(*quick, in.size()), in);
}

TEST(Zopfli, InputsSpanningSeveralMasterBlocksAreOneStream) {
    Bytes in = text_bytes(1500000, 2);
    const Bytes noise = random_bytes(700000, 3);
    in.insert(in.end(), noise.begin(), noise.end());
    auto z = zopfli().encode(in, {1}, {});
    ASSERT_TRUE(z) << z.error().message;
    EXPECT_EQ(zlib_inflate(*z, in.size()), in);
    Bytes out(in.size());
    ASSERT_TRUE(zopfli().decode(*z, out, {1}, {}));
    EXPECT_EQ(out, in);
}

// Zopfli's block-boundary search is skipped up to 16 KiB (D-0059): the
// first block's BFINAL bit shows whether the stream is one block.
TEST(Zopfli, InputsUpTo16KiBAreOneDeflateBlock) {
    auto mixed = [](std::size_t n) {
        Bytes in = text_bytes(n / 2, 4);
        const Bytes noise = random_bytes(n - in.size(), 5);
        in.insert(in.end(), noise.begin(), noise.end());
        return in;
    };
    for (const std::size_t n : {std::size_t{16} << 10, std::size_t{64} << 10}) {
        const Bytes in = mixed(n);
        auto z = zopfli().encode(in, {15}, {});
        ASSERT_TRUE(z) << z.error().message;
        ASSERT_FALSE(z->empty());
        EXPECT_EQ(((*z)[0] & 1) != 0, n <= (16u << 10)) << n << " bytes";
        EXPECT_EQ(zlib_inflate(*z, in.size()), in);
    }
}

// The encoder has no time limit of its own. Its caller is asked several times
// per iteration whether to go on, and can stop it at any of them.
TEST(Zopfli, CanBeStoppedWhileItEncodes) {
    struct Asked {
        int count = 0;
        int stop_at = 0;
    };
    struct Run {
        int made = 0;
        Bytes out;
    };
    const Bytes in = text_bytes(20000, 6);
    ZopfliOptions o;
    ZopfliInitOptions(&o);
    o.numiterations = 15;
    o.blocksplitting = 0;
    auto run = [&](Asked* asked) {
        unsigned char bp = 0;
        unsigned char* out = nullptr;
        std::size_t size = 0;
        const int made = packer_zopfli_deflate(
            &o, 2, 1, in.data(), in.size(), &bp, &out, &size,
            asked ? +[](void* p) {
                auto& a = *static_cast<Asked*>(p);
                return ++a.count == a.stop_at ? 1 : 0;
            } : nullptr,
            asked);
        const std::unique_ptr<unsigned char, decltype(&std::free)> owned(out, &std::free);
        EXPECT_EQ(out != nullptr, made == 1);
        return Run{made, out ? Bytes(out, out + size) : Bytes()};
    };
    const Run plain = run(nullptr);
    ASSERT_EQ(plain.made, 1);
    Asked never;
    const Run asked = run(&never);
    EXPECT_EQ(asked.made, 1);
    EXPECT_EQ(asked.out, plain.out);
    EXPECT_GE(never.count, 2 * o.numiterations);
    for (const int at : {1, 2, never.count / 3, never.count / 2, never.count}) {
        Asked once{0, at};
        EXPECT_EQ(run(&once).made, -1) << at;
        EXPECT_EQ(once.count, at);
    }
    EXPECT_EQ(run(nullptr).out, plain.out);
}

TEST(Lzfse, IsRegisteredWithoutAStablePublicFormat) {
    const auto* e = Registry::instance().find("lzfse");
    ASSERT_TRUE(e && e->block);
    EXPECT_EQ(e->info.id, method_id::lzfse);
    EXPECT_EQ(e->info.kind, MethodKind::codec);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_FALSE(e->info.stable_public_format);
    EXPECT_EQ(e->info.license, "BSD-3-Clause");
}

TEST(Lzfse, BlockKindFollowsTheInput) {
    struct Case {
        Bytes in;
        const char* first;
    };
    const Case cases[] = {{text_bytes(3000, 4), "bvxn"},     // LZVN under 4 KiB
                          {text_bytes(200000, 5), "bvx2"},   // LZFSE
                          {random_bytes(200000, 6), "bvx-"}, // raw
                          {Bytes{}, "bvx-"}};
    for (const auto& c : cases) {
        SCOPED_TRACE(std::to_string(c.in.size()) + " " + c.first);
        auto enc = lzfse().encode(c.in, {}, {});
        ASSERT_TRUE(enc) << enc.error().message;
        ASSERT_GE(enc->size(), 8u);
        EXPECT_EQ(magic(*enc, 0), c.first);
        EXPECT_EQ(magic(*enc, enc->size() - 4), "bvx$");
        Bytes out(c.in.size());
        ASSERT_TRUE(lzfse().decode(*enc, out, {}, {}));
        EXPECT_EQ(out, c.in);
    }
}

TEST(Lzfse, StreamsOfSeveralBlocksDecodeAndNothingMayFollowTheEnd) {
    const Bytes a = text_bytes(3000, 7), b = random_bytes(500, 8);
    auto lzvn = lzfse().encode(a, {}, {});
    ASSERT_TRUE(lzvn);
    ASSERT_EQ(magic(*lzvn, 0), "bvxn");
    // An LZVN block from the encoder, a raw block, and the end marker.
    Bytes stream(lzvn->begin(), lzvn->end() - 4);
    stream.insert(stream.end(), {'b', 'v', 'x', '-'});
    le32(stream, static_cast<std::uint32_t>(b.size()));
    stream.insert(stream.end(), b.begin(), b.end());
    stream.insert(stream.end(), {'b', 'v', 'x', '$'});
    Bytes want = a;
    want.insert(want.end(), b.begin(), b.end());
    Bytes out(want.size());
    ASSERT_TRUE(lzfse().decode(stream, out, {}, {}));
    EXPECT_EQ(out, want);
    // Without the end marker, followed by another stream, or decoding to
    // more or fewer bytes than recorded.
    Bytes o(want.size());
    EXPECT_FALSE(lzfse().decode(ByteSpan(stream).first(stream.size() - 4), o, {}, {}));
    Bytes twice = stream;
    twice.insert(twice.end(), lzvn->begin(), lzvn->end());
    EXPECT_FALSE(lzfse().decode(twice, o, {}, {}));
    Bytes shorter(want.size() - 1), longer(want.size() + 1);
    EXPECT_FALSE(lzfse().decode(stream, shorter, {}, {}));
    EXPECT_FALSE(lzfse().decode(stream, longer, {}, {}));
    // An unknown block magic.
    Bytes unknown = stream;
    unknown[3] = '9';
    EXPECT_FALSE(lzfse().decode(unknown, o, {}, {}));
}
