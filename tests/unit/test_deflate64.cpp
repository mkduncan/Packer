// Deflate64 (D-0057): the native encoder's output is read by an independent
// decoder (zlib's contributed infback9) at every level; matches longer than
// 258 bytes (length symbol 285) and distances beyond 32 KiB (distance codes
// 30 and 31) are used; a hand-built stream with those codes decodes to the
// expected bytes in both decoders; malformed streams are rejected.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"

#include <gtest/gtest.h>
#include <zlib.h>
// infback9.h uses zlib.h's types.
#include <infback9.h>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace packer;

namespace {

const BlockMethod& codec() {
    return codecs::deflate64();
}
// Through the registry: zlib.h's Z_PREFIX macros rename `deflate`.
const BlockMethod& deflate_codec() {
    return *Registry::instance().find("deflate")->block;
}

Bytes random_bytes(std::size_t n, std::uint32_t seed) {
    std::mt19937 g(seed);
    Bytes b(n);
    for (auto& x : b)
        x = static_cast<std::uint8_t>(g());
    return b;
}

Bytes text_bytes(std::size_t n, std::uint32_t seed) {
    static const char* words[] = {"archive ", "packer ", "deflate ",  "window ", "entropy ",
                                  "block ",   "stream ", "lossless ", "codec ",  "match "};
    std::mt19937 g(seed);
    Bytes b;
    while (b.size() < n) {
        const std::string w = words[g() % 10];
        b.insert(b.end(), w.begin(), w.end());
    }
    b.resize(n);
    return b;
}

ParamValues level(std::int64_t l) {
    return {l};
}

Result<Bytes> encode(ByteSpan in, std::int64_t l = 6) {
    return codec().encode(in, level(l), {});
}

Status decode(ByteSpan enc, Bytes& out) {
    return codec().decode(enc, out, level(6), {});
}

unsigned no_input(void*, unsigned char**) {
    return 0;
}
int append(void* d, unsigned char* b, unsigned n) {
    static_cast<Bytes*>(d)->insert(static_cast<Bytes*>(d)->end(), b, b + n);
    return 0;
}

// zlib's contributed Deflate64 decoder; the whole stream must be used.
std::optional<Bytes> infback9_inflate(ByteSpan in) {
    z_stream s{};
    std::vector<unsigned char> window(65536);
    if (inflateBack9Init(&s, window.data()) != Z_OK)
        return std::nullopt;
    s.next_in = const_cast<unsigned char*>(in.data());
    s.avail_in = static_cast<unsigned>(in.size());
    Bytes out;
    const int r = inflateBack9(&s, no_input, nullptr, append, &out);
    const unsigned left = s.next_in ? s.avail_in : 0;
    inflateBack9End(&s);
    if (r != Z_STREAM_END || left != 0)
        return std::nullopt;
    return out;
}

// LSB-first bit writer for hand-built streams; Huffman codes go MSB-first.
struct Bits {
    Bytes b;
    std::uint64_t acc = 0;
    unsigned n = 0;
    void put(std::uint32_t v, unsigned k) {
        acc |= std::uint64_t{v} << n;
        n += k;
        while (n >= 8) {
            b.push_back(static_cast<std::uint8_t>(acc));
            acc >>= 8;
            n -= 8;
        }
    }
    void code(std::uint32_t c, unsigned k) {
        std::uint32_t r = 0;
        for (unsigned i = 0; i < k; ++i)
            r |= ((c >> i) & 1u) << (k - 1 - i);
        put(r, k);
    }
    void fixed_symbol(unsigned s) {
        if (s < 144)
            code(0x30 + s, 8);
        else if (s < 256)
            code(0x190 + (s - 144), 9);
        else if (s < 280)
            code(s - 256, 7);
        else
            code(0xC0 + (s - 280), 8);
    }
    Bytes done() {
        if (n)
            put(0, 8 - n);
        return b;
    }
};

} // namespace

TEST(Deflate64, IsRegisteredAsAStablePublicCodec) {
    const MethodEntry* e = Registry::instance().find("deflate64");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->block, &codec());
    EXPECT_EQ(e->info.id, method_id::deflate64);
    EXPECT_EQ(e->info.id, 0x000C);
    EXPECT_EQ(e->info.kind, MethodKind::codec);
    EXPECT_TRUE(e->info.stable_public_format);
    EXPECT_TRUE(e->info.safe_for_untrusted);
}

TEST(Deflate64, AnIndependentDecoderReadsEveryLevel) {
    Bytes mixed = text_bytes(150000, 1);
    const Bytes r = random_bytes(30000, 2);
    mixed.insert(mixed.end(), r.begin(), r.end());
    const std::vector<std::pair<std::string, Bytes>> inputs = {
        {"empty", {}},
        {"one byte", {0x41}},
        {"text", text_bytes(300000, 3)},
        {"random", random_bytes(70000, 4)},
        {"zeros", Bytes(200000, 0)},
        {"mixed", mixed},
    };
    for (std::int64_t l = 1; l <= 9; ++l)
        for (const auto& [name, in] : inputs) {
            SCOPED_TRACE(name + " at level " + std::to_string(l));
            auto enc = encode(in, l);
            ASSERT_TRUE(enc) << enc.error().message;
            const auto ref = infback9_inflate(*enc);
            ASSERT_TRUE(ref);
            EXPECT_EQ(*ref, in);
            Bytes out(in.size());
            ASSERT_TRUE(decode(*enc, out));
            EXPECT_EQ(out, in);
        }
}

TEST(Deflate64, UsesMatchesBeyondDeflatesLimits) {
    // Runs: length symbol 285 codes up to 65538 bytes per match, so 1 MiB of
    // zeros needs about 16 matches (DEFLATE needs over 4000).
    const Bytes zeros(1u << 20, 0);
    auto z = encode(zeros);
    ASSERT_TRUE(z);
    EXPECT_LT(z->size(), 200u);
    auto zd = deflate_codec().encode(zeros, {6}, {});
    ASSERT_TRUE(zd);
    EXPECT_GT(zd->size(), 900u);
    // Repeats 40000 and 50000 bytes back: distance codes 30 and 31, which
    // DEFLATE's 32 KiB window cannot reach.
    for (const std::size_t span : {40000u, 50000u}) {
        SCOPED_TRACE(span);
        Bytes twice = random_bytes(span, 5);
        twice.insert(twice.end(), twice.begin(), twice.end());
        auto enc = encode(twice);
        ASSERT_TRUE(enc);
        EXPECT_LT(enc->size(), span + 200);
        auto plain = deflate_codec().encode(twice, {6}, {});
        ASSERT_TRUE(plain);
        EXPECT_GT(plain->size(), 2 * span);
        const auto ref = infback9_inflate(*enc);
        ASSERT_TRUE(ref);
        EXPECT_EQ(*ref, twice);
    }
    // A higher level is never larger here.
    const Bytes text = text_bytes(200000, 6);
    auto l1 = encode(text, 1), l9 = encode(text, 9);
    ASSERT_TRUE(l1 && l9);
    EXPECT_LE(l9->size(), l1->size());
}

TEST(Deflate64, HandBuiltStreamWithLongLengthsAndFarDistances) {
    // Fixed-code block: "0123456789", a 65000-byte match at distance 10
    // (symbol 285, extra 64997; distance code 6, extra 1), a 7-byte match at
    // distance 49158 (distance code 31, extra 5), and a 259-byte match at
    // distance 32769 (symbol 285, extra 256; distance code 30, extra 0).
    Bits w;
    w.put(1, 1);
    w.put(1, 2);
    for (char c = '0'; c <= '9'; ++c)
        w.fixed_symbol(static_cast<unsigned>(c));
    auto match = [&](unsigned sym, std::uint32_t extra, unsigned extra_bits, unsigned dcode,
                     std::uint32_t dextra, unsigned dextra_bits) {
        w.fixed_symbol(sym);
        if (extra_bits)
            w.put(extra, extra_bits);
        w.code(dcode, 5);
        if (dextra_bits)
            w.put(dextra, dextra_bits);
    };
    match(285, 64997, 16, 6, 1, 2);
    match(261, 0, 0, 31, 5, 14);
    match(285, 256, 16, 30, 0, 14);
    w.fixed_symbol(256);
    const Bytes stream = w.done();

    Bytes expected;
    for (char c = '0'; c <= '9'; ++c)
        expected.push_back(static_cast<std::uint8_t>(c));
    auto copy = [&](std::size_t len, std::size_t dist) {
        for (std::size_t i = 0; i < len; ++i)
            expected.push_back(expected[expected.size() - dist]);
    };
    copy(65000, 10);
    copy(7, 49158);
    copy(259, 32769);
    ASSERT_EQ(expected.size(), 65276u);

    const auto ref = infback9_inflate(stream);
    ASSERT_TRUE(ref);
    EXPECT_EQ(*ref, expected);
    Bytes out(expected.size());
    auto st = decode(stream, out);
    ASSERT_TRUE(st) << st.error().message;
    EXPECT_EQ(out, expected);
}

TEST(Deflate64, MalformedStreamsAreRejected) {
    auto rejected = [](const Bytes& stream, std::size_t size, std::string_view why) {
        Bytes out(size);
        auto st = codec().decode(stream, out, {6}, {});
        if (st)
            return ::testing::AssertionFailure() << "accepted";
        if (st.error().code != ErrorCode::corrupt)
            return ::testing::AssertionFailure() << st.error().message;
        if (st.error().message.find(why) == std::string::npos)
            return ::testing::AssertionFailure() << st.error().message;
        return ::testing::AssertionSuccess();
    };
    {
        Bits w;
        w.put(1, 1);
        w.put(3, 2);
        EXPECT_TRUE(rejected(w.done(), 1, "invalid block type"));
    }
    {
        Bits w;
        w.put(1, 1);
        w.put(0, 2);
        w.put(0, 5);
        w.put(5, 16);
        w.put(5, 16);
        Bytes s = w.done();
        s.insert(s.end(), 5, 'x');
        EXPECT_TRUE(rejected(s, 5, "stored block length check failed"));
    }
    {
        Bits w; // a match before any output
        w.put(1, 1);
        w.put(1, 2);
        w.fixed_symbol(257);
        w.code(0, 5);
        w.fixed_symbol(256);
        EXPECT_TRUE(rejected(w.done(), 3, "distance before the start"));
    }
    {
        Bits w; // HLIT 287
        w.put(1, 1);
        w.put(2, 2);
        w.put(30, 5);
        w.put(0, 5);
        w.put(0, 4);
        w.put(0, 32);
        EXPECT_TRUE(rejected(w.done(), 1, "too many length symbols"));
    }
    {
        Bits w; // fixed symbols 286 and 287 are not lengths
        w.put(1, 1);
        w.put(1, 2);
        w.fixed_symbol('a');
        w.fixed_symbol(286);
        w.code(0, 5);
        w.fixed_symbol(256);
        EXPECT_TRUE(rejected(w.done(), 4, "invalid length symbol"));
    }
    {
        // Dynamic block whose code-length code gives every symbol length 0
        // but the end-of-block code is required.
        Bits w;
        w.put(1, 1);
        w.put(2, 2);
        w.put(0, 5);  // HLIT 257
        w.put(0, 5);  // HDIST 1
        w.put(15, 4); // HCLEN 19
        // Code-length code: symbols 18 and 0 of length 1.
        for (unsigned i = 0; i < 19; ++i)
            w.put(i == 2 || i == 3 ? 1 : 0, 3);
        // 258 zero lengths: 18 (138 zeros) + 18 (120 zeros); symbol 0 = code 0, 18 = code 1.
        w.code(1, 1);
        w.put(127, 7);
        w.code(1, 1);
        w.put(109, 7);
        EXPECT_TRUE(rejected(w.done(), 1, "no end-of-block code"));
    }
    // An empty input is a truncated stream, and a stream after its final
    // block is trailing data.
    EXPECT_TRUE(rejected({}, 0, "stored block length check failed"));
    auto enc = encode(text_bytes(1000, 7));
    ASSERT_TRUE(enc);
    Bytes trailing = *enc;
    trailing.push_back(0);
    EXPECT_TRUE(rejected(trailing, 1000, "trailing data"));
}
