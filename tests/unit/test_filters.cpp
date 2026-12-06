// Block filters (Section 10, D-0026): round trips at boundary sizes and every
// parameter value, determinism, malformed input, known answers that pin each
// filter's output format, the pipeline with a codec, and agreement of the
// BCJ converters with xz's independent implementation.
#include "archive/pipeline.hpp"
#include "codecs/codecs.hpp"
#include "registry/registry.hpp"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <lzma.h>
#include <random>
#include <string>
#include <vector>

using namespace packer;

namespace {

Bytes random_bytes(std::size_t n, std::uint32_t seed) {
    Bytes b(n);
    std::mt19937 g(seed);
    for (auto& x : b)
        x = static_cast<std::uint8_t>(g());
    return b;
}

// Little-endian 32-bit counters with noise: data the numeric filters help.
Bytes series(std::size_t count, std::uint32_t seed) {
    std::mt19937 g(seed);
    Bytes b;
    std::uint32_t v = 1000;
    for (std::size_t i = 0; i < count; ++i) {
        v += static_cast<std::uint32_t>(7 + g() % 3);
        for (int k = 0; k < 4; ++k)
            b.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
    }
    return b;
}

Bytes runs(std::size_t n, std::uint32_t seed) {
    std::mt19937 g(seed);
    Bytes b;
    while (b.size() < n)
        b.insert(b.end(), 1 + g() % 200, static_cast<std::uint8_t>(g() % 4));
    b.resize(n);
    return b;
}

const BlockMethod& method(std::string_view key) {
    return *Registry::instance().find(key)->block;
}

std::vector<std::string> filter_keys() {
    std::vector<std::string> v;
    for (const auto& e : Registry::instance().methods())
        if (e.block && e.info.kind == MethodKind::filter && e.availability == Availability::available)
            v.emplace_back(e.info.key);
    return v;
}

// Every value of each parameter (they are small ranges), others at defaults.
std::vector<ParamValues> all_params(const BlockMethod& m) {
    const auto& info = m.info();
    std::vector<ParamValues> v{default_params(info)};
    for (std::size_t i = 0; i < info.params.size(); ++i)
        for (std::int64_t x = info.params[i].min; x <= info.params[i].max; ++x) {
            ParamValues p = default_params(info);
            p[i] = x;
            if (m.check_params(p) && std::find(v.begin(), v.end(), p) == v.end())
                v.push_back(p);
        }
    return v;
}

void expect_round_trip(const BlockMethod& m, const Bytes& in, const ParamValues& p) {
    auto enc = m.encode(in, p, {});
    ASSERT_TRUE(enc) << enc.error().message;
    Bytes out(in.size());
    auto dec = m.decode(*enc, out, p, {});
    ASSERT_TRUE(dec) << dec.error().message;
    EXPECT_EQ(out, in);
}

Bytes encode(std::string_view key, const Bytes& in, ParamValues p = {}) {
    const auto& m = method(key);
    if (p.empty())
        p = default_params(m.info());
    auto r = m.encode(in, p, {});
    EXPECT_TRUE(r) << r.error().message;
    return r ? *r : Bytes{};
}

class EveryFilter : public ::testing::TestWithParam<std::string> {
protected:
    const BlockMethod& m() const { return method(GetParam()); }
};

} // namespace

TEST(Filters, AllReservedFiltersAreRegistered) {
    EXPECT_EQ(filter_keys(), (std::vector<std::string>{
                                 "delta", "delta-of-delta", "byte-shuffle", "bit-shuffle", "rle", "bcj-x86",
                                 "bcj-arm", "bcj-armthumb", "bcj-arm64", "bcj-riscv", "xor-delta",
                                 "int-delta", "bcj-ppc", "bcj-sparc", "bcj-ia64", "endian-swap"}));
}

TEST_P(EveryFilter, DeclaresItsCapabilities) {
    const auto& i = m().info();
    EXPECT_EQ(i.kind, MethodKind::filter);
    EXPECT_EQ(i.key, GetParam());
    for (auto s : {i.display_name, i.family, i.library, i.library_version, i.license, i.speed_note,
                   i.memory_note, i.suitable_for, i.decoder_note})
        EXPECT_FALSE(s.empty());
    EXPECT_TRUE(i.has_encoder && i.has_decoder && i.safe_for_untrusted);
    for (const auto& ps : i.params) {
        EXPECT_FALSE(ps.label.empty());
        EXPECT_FALSE(ps.help.empty());
        EXPECT_TRUE(ps.stored) << ps.key << ": a filter's parameters are needed to decode";
        EXPECT_LE(ps.min, ps.def);
        EXPECT_LE(ps.def, ps.max);
    }
    EXPECT_TRUE(m().check_params(default_params(i)));
}

TEST_P(EveryFilter, BoundarySizesAndEveryParameterRoundTrip) {
    for (const auto& p : all_params(m()))
        for (std::size_t n :
             {0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 63, 64, 65, 127, 128, 129, 131, 4095, 4097, 65543}) {
            SCOPED_TRACE("size " + std::to_string(n) + " param " + (p.empty() ? "-" : std::to_string(p[0])));
            expect_round_trip(m(), random_bytes(n, static_cast<std::uint32_t>(n)), p);
            expect_round_trip(m(), Bytes(n, 0x5A), p);
            expect_round_trip(m(), runs(n, static_cast<std::uint32_t>(n) + 1), p);
            expect_round_trip(m(), series((n + 3) / 4, static_cast<std::uint32_t>(n) + 2), p);
        }
}

TEST_P(EveryFilter, OutputIsDeterministicAndSameSizeUnlessRle) {
    const Bytes in = series(50000, 3);
    for (const auto& p : all_params(m())) {
        auto a = m().encode(in, p, {});
        auto b = m().encode(in, p, {});
        ASSERT_TRUE(a && b);
        EXPECT_EQ(*a, *b);
        if (GetParam() != "rle") {
            EXPECT_EQ(a->size(), in.size());
        }
    }
}

TEST_P(EveryFilter, MalformedInputIsRejectedOrBounded) {
    const ParamValues p = default_params(m().info());
    const Bytes in = runs(10000, 4);
    auto enc = m().encode(in, p, {});
    ASSERT_TRUE(enc);
    Bytes big(in.size() + 1), small(in.size() - 1);
    EXPECT_FALSE(m().decode(*enc, big, p, {}));
    EXPECT_FALSE(m().decode(*enc, small, p, {}));
    std::mt19937 g(5);
    for (int i = 0; i < 300; ++i) { // never a crash or an out-of-bounds write
        const Bytes junk = random_bytes(g() % 3000, static_cast<std::uint32_t>(g()));
        Bytes o(g() % 5000);
        (void)m().decode(junk, o, p, {});
    }
    // Dependencies are refused in both directions.
    const ByteSpan dep(in);
    BlockContext ctx;
    ctx.dependencies = std::span(&dep, 1);
    EXPECT_FALSE(m().encode(in, p, ctx));
}

TEST_P(EveryFilter, ThroughThePipelineBeforeACodec) {
    const Bytes raw = series(100000, 6);
    const archive::StageSpec stages[] = {{&m(), default_params(m().info())},
                                         {&method("zstd"), default_params(method("zstd").info())}};
    auto enc = archive::encode_block(raw, stages, {});
    ASSERT_TRUE(enc) << enc.error().message;
    archive::BlockDesc d;
    d.raw_size = enc->raw_size;
    d.stored_size = enc->payload.size();
    d.stages = enc->stages;
    ASSERT_EQ(d.stages.size(), 2u);
    Bytes out(raw.size());
    ASSERT_TRUE(archive::decode_block(enc->payload, d, out, {}));
    EXPECT_EQ(out, raw);
}

INSTANTIATE_TEST_SUITE_P(Filters, EveryFilter, ::testing::ValuesIn(filter_keys()), [](const auto& i) {
    std::string s = i.param;
    std::replace(s.begin(), s.end(), '-', '_');
    return s;
});

// Known answers: these outputs are part of the archive format.
TEST(Filters, KnownAnswers) {
    EXPECT_EQ(encode("delta", {5, 7, 10, 9}, {1}), (Bytes{5, 2, 3, 0xFF}));
    EXPECT_EQ(encode("delta", {1, 2, 4, 6, 9}, {2}), (Bytes{1, 2, 3, 4, 5}));
    EXPECT_EQ(encode("delta-of-delta", {1, 2, 4, 7, 11, 0xEE}, {1}), (Bytes{1, 0, 1, 1, 1, 0xEE - 11 - 4}));
    EXPECT_EQ(encode("delta-of-delta", {0x10, 0, 0x20, 0, 0x31}, {2}), (Bytes{0x10, 0, 0, 0, 0x31}));
    EXPECT_EQ(encode("byte-shuffle", {'a', 'A', 'b', 'B', 'c', 'C', 'x'}, {2}),
              (Bytes{'a', 'b', 'c', 'A', 'B', 'C', 'x'}));
    EXPECT_EQ(encode("bit-shuffle", {0x03, 0, 0, 0, 0, 0, 0, 0x80, 0x77}, {1}),
              (Bytes{1, 1, 0, 0, 0, 0, 0, 0x80, 0x77}));
    EXPECT_EQ(encode("rle", {'A', 'A', 'A', 'A', 'B'}), (Bytes{0x81, 'A', 0x00, 'B'}));
    EXPECT_EQ(encode("rle", {'A', 'B', 'B'}), (Bytes{0x02, 'A', 'B', 'B'}));
    EXPECT_EQ(encode("rle", Bytes(131, 7)).size(), 4u); // 130-byte run + 1 literal
    EXPECT_EQ(encode("xor-delta", {0x12, 0x34, 0x52, 0x30, 0x99}, {2}),
              (Bytes{0x12, 0x34, 0x40, 0x04, 0xCB}));
    // int-delta width 2: [10, 9, 12] -> diffs [+10, -1, +3] -> ZigZag [20, 1, 6]
    EXPECT_EQ(encode("int-delta", {10, 0, 9, 0, 12, 0, 0xAA}, {2}), (Bytes{20, 0, 1, 0, 6, 0, 0xAA}));
    EXPECT_EQ(encode("endian-swap", {0x01, 0x02, 0x03, 0x04, 0x05}, {4}),
              (Bytes{0x04, 0x03, 0x02, 0x01, 0x05}));
}

TEST(Filters, InvalidParametersAreRejected) {
    EXPECT_FALSE(method("delta-of-delta").check_params({3}));
    EXPECT_FALSE(method("delta-of-delta").encode(Bytes(16, 1), {5}, {}));
    Bytes out(16);
    EXPECT_FALSE(method("delta-of-delta").decode(Bytes(16, 1), out, {7}, {}));
    EXPECT_FALSE(method("int-delta").check_params({3}));
    EXPECT_FALSE(method("endian-swap").check_params({6}));
}

// xz implements the x86, ARM64, and RISC-V converters independently of the
// LZMA SDK; with start offset 0 both must produce the same bytes.
TEST(Filters, BranchConvertersAgreeWithXz) {
    Bytes exe;
    std::ifstream f(std::filesystem::path(PACKER_TEST_EXE), std::ios::binary);
    exe.assign(std::istreambuf_iterator<char>(f), {});
    ASSERT_GT(exe.size(), 100000u);
    exe.resize(std::min<std::size_t>(exe.size(), 4u << 20));
    const Bytes noise = random_bytes(300001, 8);
    struct Case {
        const char* key;
        size_t (*xz)(uint32_t, uint8_t*, size_t);
    } cases[] = {{"bcj-x86", lzma_bcj_x86_encode},
                 {"bcj-arm64", lzma_bcj_arm64_encode},
                 {"bcj-riscv", lzma_bcj_riscv_encode}};
    for (const auto& c : cases)
        for (const Bytes* in : std::initializer_list<const Bytes*>{&exe, &noise}) {
            SCOPED_TRACE(c.key);
            Bytes ref = *in;
            c.xz(0, ref.data(), ref.size());
            EXPECT_EQ(encode(c.key, *in), ref);
        }
    // PowerPC, SPARC, and IA-64 BCJ filters agree byte-for-byte with liblzma's
    // .xz filter pipeline (encode with BCJ+LZMA2 in liblzma, decode LZMA2 alone).
    struct RawBcj {
        const char* key;
        lzma_vli id;
    } raw_cases[] = {
        {"bcj-ppc", LZMA_FILTER_POWERPC}, {"bcj-sparc", LZMA_FILTER_SPARC}, {"bcj-ia64", LZMA_FILTER_IA64}};
    const Bytes buf = random_bytes(65536, 42);
    lzma_options_lzma opt{};
    lzma_lzma_preset(&opt, 1);
    for (const auto& rc : raw_cases) {
        SCOPED_TRACE(rc.key);
        lzma_filter enc_f[] = {{rc.id, nullptr}, {LZMA_FILTER_LZMA2, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
        lzma_filter dec_f[] = {{LZMA_FILTER_LZMA2, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
        Bytes z(buf.size() + 4096), xz_filtered(buf.size());
        std::size_t zpos = 0, iz = 0, opos = 0;
        ASSERT_EQ(lzma_raw_buffer_encode(enc_f, nullptr, buf.data(), buf.size(), z.data(), &zpos, z.size()),
                  LZMA_OK);
        ASSERT_EQ(lzma_raw_buffer_decode(dec_f, nullptr, z.data(), &iz, zpos, xz_filtered.data(), &opos,
                                         xz_filtered.size()),
                  LZMA_OK);
        EXPECT_EQ(encode(rc.key, buf), xz_filtered);
    }
}

TEST(Filters, BcjX86MakesThisExecutableCompressBetter) {
    Bytes exe;
    std::ifstream f(std::filesystem::path(PACKER_TEST_EXE), std::ios::binary);
    exe.assign(std::istreambuf_iterator<char>(f), {});
    const auto& z = method("lzma2");
    auto plain = z.encode(exe, default_params(z.info()), {});
    auto filtered = z.encode(encode("bcj-x86", exe), default_params(z.info()), {});
    ASSERT_TRUE(plain && filtered);
    EXPECT_LT(filtered->size(), plain->size());
}

TEST(Filters, NumericFiltersHelpIntegerSeries) {
    const Bytes in = series(200000, 9);
    const auto& z = method("zstd");
    auto plain = z.encode(in, default_params(z.info()), {});
    ASSERT_TRUE(plain);
    for (auto [key, p] : {std::pair{"delta", ParamValues{4}}, std::pair{"delta-of-delta", ParamValues{4}},
                          std::pair{"byte-shuffle", ParamValues{4}}}) {
        auto filtered = z.encode(encode(key, in, p), default_params(z.info()), {});
        ASSERT_TRUE(filtered);
        EXPECT_LT(filtered->size(), plain->size()) << key;
    }
}
