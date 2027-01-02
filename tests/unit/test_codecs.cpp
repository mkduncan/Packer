// Codec tests: decode(encode(data)) == data for every level and
// a documented representative set of parameter combinations, boundary sizes,
// empty, single-byte, and incompressible input; corrupt and truncated input is
// rejected without crashing.
#include "archive/pipeline.hpp"
#include "codecs/codecs.hpp"
#include "core/oom_inject.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <array>
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <gtest/gtest.h>
#include <map>
#include <random>
#include <stop_token>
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

Bytes text_bytes(std::size_t n, std::uint32_t seed) {
    static const char* words[] = {"alpha ", "beta ", "gamma ", "delta\n", "epsilon ", "zeta, ", "eta. "};
    std::mt19937 g(seed);
    Bytes b;
    while (b.size() < n) {
        const char* w = words[g() % 7];
        b.insert(b.end(), w, w + std::strlen(w));
    }
    b.resize(n);
    return b;
}

ParamValues zparams(std::int64_t level, std::int64_t window_log = 0, std::int64_t lng = 0) {
    return {level, window_log, lng};
}

void expect_round_trip(const BlockMethod& m, const Bytes& in, const ParamValues& p,
                       const BlockContext& ctx = {}) {
    auto enc = m.encode(in, p, ctx);
    ASSERT_TRUE(enc) << enc.error().message;
    Bytes out(in.size());
    auto dec = m.decode(*enc, out, p, ctx);
    ASSERT_TRUE(dec) << dec.error().message;
    EXPECT_EQ(out, in);
}

} // namespace

TEST(Zstd, IsRegisteredAndAvailable) {
    const auto* e = Registry::instance().find("zstd");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->block, &codecs::zstd());
    EXPECT_EQ(Registry::instance().block_method(e->info.id), &codecs::zstd());
}

TEST(Zstd, EveryLevelRoundTrips) {
    const auto& z = codecs::zstd();
    const Bytes text = text_bytes(200000, 1), rnd = random_bytes(50000, 2);
    for (std::int64_t level = -7; level <= 22; ++level) {
        SCOPED_TRACE("level " + std::to_string(level));
        expect_round_trip(z, text, zparams(level));
        expect_round_trip(z, rnd, zparams(level));
    }
}

TEST(Zstd, EmptySingleByteAndBoundarySizes) {
    const auto& z = codecs::zstd();
    std::vector<std::size_t> sizes = {0, 1, 2, 127, 128, 129};
    for (int bits : {10, 12, 17, 20}) // block, window, and internal buffer boundaries
        for (int d : {-1, 0, 1})
            sizes.push_back((std::size_t{1} << bits) + static_cast<std::size_t>(d));
    sizes.push_back((std::size_t{128} << 10) + 3); // zstd's 128 KiB block size boundary
    for (auto n : sizes) {
        SCOPED_TRACE("size " + std::to_string(n));
        for (std::int64_t level : {-7, 1, 3, 19}) {
            expect_round_trip(z, text_bytes(n, 3), zparams(level));
            expect_round_trip(z, random_bytes(n, 4), zparams(level));
        }
    }
}

TEST(Zstd, RepresentativeParameterCombinations) {
    const auto& z = codecs::zstd();
    Bytes data = text_bytes(1u << 20, 5);
    const Bytes far = random_bytes(300000, 6); // repeated far apart: long-distance matching territory
    data.insert(data.end(), far.begin(), far.end());
    data.insert(data.end(), 700000, 'x');
    data.insert(data.end(), far.begin(), far.end());
    for (std::int64_t wl : {0, 10, 17, 20, 23, 27})
        for (std::int64_t lng : {0, 1})
            for (std::int64_t level : {1, 9, 19}) {
                SCOPED_TRACE(std::to_string(level) + "/" + std::to_string(wl) + "/" + std::to_string(lng));
                expect_round_trip(z, data, zparams(level, wl, lng));
            }
}

TEST(Zstd, IncompressibleInputStaysBounded) {
    const auto& z = codecs::zstd();
    const Bytes rnd = random_bytes(1u << 20, 7);
    auto enc = z.encode(rnd, zparams(19), {});
    ASSERT_TRUE(enc);
    EXPECT_LE(enc->size(), rnd.size() + rnd.size() / 128 + 64);
}

TEST(Zstd, PrefixDependencyRoundTripsAndIsRequired) {
    const auto& z = codecs::zstd();
    const Bytes base = text_bytes(100000, 8);
    Bytes in = base;
    in[500] ^= 1;
    const ByteSpan deps[] = {ByteSpan(base)};
    BlockContext ctx;
    ctx.dependencies = deps;
    auto enc = z.encode(in, zparams(19), ctx);
    ASSERT_TRUE(enc);
    EXPECT_LT(enc->size(), 1000u); // the prefix makes the near-duplicate almost free
    Bytes out(in.size());
    ASSERT_TRUE(z.decode(*enc, out, zparams(19), ctx));
    EXPECT_EQ(out, in);
    // Without the prefix the frame cannot be decoded.
    Bytes out2(in.size());
    EXPECT_FALSE(z.decode(*enc, out2, zparams(19), {}));
}

TEST(Pipeline, DependenciesReachOnlyALoneCodecThatReadsThem) {
    const Bytes base = text_bytes(100000, 8);
    Bytes in = base;
    in[700] ^= 1;
    const ByteSpan dep(base);
    BlockContext ctx;
    ctx.dependencies = std::span(&dep, 1);
    const auto& reg = Registry::instance();
    const archive::StageSpec zstd_only[] = {{reg.find("zstd")->block, zparams(9)}};
    auto enc = archive::encode_block(in, zstd_only, ctx);
    ASSERT_TRUE(enc) << enc.error().message;
    archive::BlockDesc d;
    d.raw_size = enc->raw_size;
    d.stages = enc->stages;
    d.dependencies = {0};
    Bytes out(in.size());
    ASSERT_TRUE(archive::decode_block(enc->payload, d, out, ctx));
    EXPECT_EQ(out, in);
    // Two dependencies, a codec that reads none, and a filter stage are
    // corrupt blocks (methods.md); the encoder refuses them too.
    const ByteSpan two[] = {dep, dep};
    BlockContext ctx2;
    ctx2.dependencies = two;
    archive::BlockDesc d2 = d;
    d2.dependencies = {0, 0};
    auto r2 = archive::decode_block(enc->payload, d2, out, ctx2);
    ASSERT_FALSE(r2);
    EXPECT_EQ(r2.error().code, ErrorCode::corrupt);
    EXPECT_FALSE(archive::encode_block(in, zstd_only, ctx2));
    const MethodEntry* lz = reg.find("lzma2");
    ASSERT_NE(lz, nullptr);
    const archive::StageSpec lzma_only[] = {{lz->block, default_params(lz->info)}};
    EXPECT_FALSE(archive::encode_block(in, lzma_only, ctx));
    auto plain = archive::encode_block(in, lzma_only, {});
    ASSERT_TRUE(plain);
    archive::BlockDesc d3;
    d3.raw_size = plain->raw_size;
    d3.stages = plain->stages;
    d3.dependencies = {0};
    auto r3 = archive::decode_block(plain->payload, d3, out, ctx);
    ASSERT_FALSE(r3);
    EXPECT_EQ(r3.error().code, ErrorCode::corrupt);
    const MethodEntry* delta = reg.find("delta");
    ASSERT_NE(delta, nullptr);
    const archive::StageSpec chain[] = {{delta->block, default_params(delta->info)}, zstd_only[0]};
    EXPECT_FALSE(archive::encode_block(in, chain, ctx));
    auto filtered = archive::encode_block(in, chain, {});
    ASSERT_TRUE(filtered);
    archive::BlockDesc d4;
    d4.raw_size = filtered->raw_size;
    d4.stages = filtered->stages;
    d4.dependencies = {0};
    auto r4 = archive::decode_block(filtered->payload, d4, out, ctx);
    ASSERT_FALSE(r4);
    EXPECT_EQ(r4.error().code, ErrorCode::corrupt);
}

TEST(Zstd, InvalidParametersAreErrorsNotCrashes) {
    const auto& z = codecs::zstd();
    const Bytes in = text_bytes(1000, 9);
    EXPECT_FALSE(z.encode(in, zparams(3, 5), {})); // below ZSTD_WINDOWLOG_MIN
}

TEST(Zstd, CorruptTruncatedAndMismatchedInputIsRejected) {
    const auto& z = codecs::zstd();
    const Bytes in = text_bytes(300000, 10);
    auto enc = z.encode(in, zparams(5), {});
    ASSERT_TRUE(enc);
    const Bytes& f = *enc;
    Bytes out(in.size());
    // Truncation at many points.
    for (std::size_t cut :
         {std::size_t{0}, std::size_t{1}, std::size_t{4}, std::size_t{9}, f.size() / 2, f.size() - 1}) {
        SCOPED_TRACE("cut " + std::to_string(cut));
        EXPECT_FALSE(z.decode(ByteSpan(f).first(cut), out, zparams(5), {}));
    }
    // Trailing garbage.
    Bytes trailing = f;
    trailing.push_back(0);
    EXPECT_FALSE(z.decode(trailing, out, zparams(5), {}));
    // Recorded size larger and smaller than the frame's content.
    Bytes big(in.size() + 1), small(in.size() - 1);
    EXPECT_FALSE(z.decode(f, big, zparams(5), {}));
    EXPECT_FALSE(z.decode(f, small, zparams(5), {}));
    // Bit flips: rejected or (if they hit a literal) decoded to different bytes;
    // never a crash, never out-of-bounds output.
    std::mt19937 g(11);
    for (int i = 0; i < 300; ++i) {
        Bytes bad = f;
        bad[g() % bad.size()] ^= static_cast<std::uint8_t>(1u << (g() % 8));
        Bytes o(in.size());
        (void)z.decode(bad, o, zparams(5), {});
    }
    // Decoder memory: frames carry their content size and are decoded straight
    // into the caller's buffer, whose size the archive records and the reader
    // checks against its limit before decoding; the recorded window bounds the
    // estimate used for that check.
    EXPECT_EQ(z.decode_memory(zparams(3, 20), 3u << 20), (1u << 20) + (256u << 10));
    EXPECT_EQ(z.decode_memory(zparams(3, 0), 3u << 20), (3u << 20) + (256u << 10));
    auto wide = z.encode(random_bytes(3u << 20, 12), zparams(3, 22), {});
    ASSERT_TRUE(wide);
    Bytes o(3u << 20);
    EXPECT_TRUE(z.decode(*wide, o, zparams(3, 22), {}));
}

TEST(Zstd, ThroughThePipelineWithVerifiedParameters) {
    const BlockMethod* m = &codecs::zstd();
    const Bytes raw = text_bytes(500000, 13);
    const archive::StageSpec stages[] = {{m, zparams(12)}};
    auto enc = archive::encode_block(raw, stages, {});
    ASSERT_TRUE(enc) << enc.error().message;
    archive::BlockDesc d;
    d.raw_size = enc->raw_size;
    d.stored_size = enc->payload.size();
    d.stages = enc->stages;
    Bytes out(raw.size());
    ASSERT_TRUE(archive::decode_block(enc->payload, d, out, {}));
    EXPECT_EQ(out, raw);
    auto mem = archive::block_decode_memory(d);
    ASSERT_TRUE(mem);
    EXPECT_GE(*mem, raw.size());
}

// ---- Every compiled codec (codec adapter contract) -------
// The same matrix runs for each available registry codec, so a new adapter is
// covered as soon as it is registered.
namespace {

std::vector<std::string> codec_keys() {
    std::vector<std::string> v;
    for (const auto& e : Registry::instance().methods())
        if (e.block && e.info.kind == MethodKind::codec && e.availability == Availability::available)
            v.emplace_back(e.info.key);
    return v;
}

// Defaults, then each parameter at its minimum and maximum with the others at
// their defaults (values the codec's own check_params rejects are skipped).
std::vector<ParamValues> param_sets(const BlockMethod& m) {
    const auto& info = m.info();
    std::vector<ParamValues> v{default_params(info)};
    for (std::size_t i = 0; i < info.params.size(); ++i)
        for (std::int64_t x : {info.params[i].min, info.params[i].max}) {
            ParamValues p = default_params(info);
            p[i] = x;
            if (m.check_params(p) && std::find(v.begin(), v.end(), p) == v.end())
                v.push_back(p);
        }
    return v;
}

std::string describe(const ParamValues& p) {
    std::string s;
    for (auto x : p)
        s += (s.empty() ? "" : ",") + std::to_string(x);
    return "params [" + s + "]";
}

Bytes mixed_bytes(std::size_t text, std::size_t random, std::uint32_t seed) {
    Bytes b = text_bytes(text, seed);
    const Bytes r = random_bytes(random, seed + 1);
    b.insert(b.end(), r.begin(), r.end());
    return b;
}

class EveryCodec : public ::testing::TestWithParam<std::string> {
protected:
    const BlockMethod& m() const { return *Registry::instance().find(GetParam())->block; }
};

} // namespace

TEST_P(EveryCodec, DeclaresItsCapabilities) {
    const auto& i = m().info();
    EXPECT_EQ(i.key, GetParam());
    EXPECT_FALSE(i.display_name.empty());
    EXPECT_FALSE(i.family.empty());
    EXPECT_FALSE(i.library.empty());
    EXPECT_FALSE(i.library_version.empty());
    EXPECT_FALSE(i.license.empty());
    EXPECT_FALSE(i.speed_note.empty());
    EXPECT_FALSE(i.memory_note.empty());
    EXPECT_FALSE(i.suitable_for.empty());
    EXPECT_FALSE(i.decoder_note.empty());
    EXPECT_TRUE(i.has_encoder && i.has_decoder);
    EXPECT_GT(i.max_input, 0u);
    for (const auto& ps : i.params) {
        SCOPED_TRACE(std::string(ps.key));
        EXPECT_FALSE(ps.label.empty());
        EXPECT_FALSE(ps.help.empty());
        EXPECT_LE(ps.min, ps.def);
        EXPECT_LE(ps.def, ps.max);
    }
    EXPECT_TRUE(m().check_params(default_params(i)));
    EXPECT_GE(m().decode_memory(default_params(i), 1u << 20), 1u << 20); // at least the output
}

TEST_P(EveryCodec, BoundarySizesRoundTrip) {
    const ParamValues p = default_params(m().info());
    for (std::size_t n : {0, 1, 2, 3, 15, 16, 255, 256, 4095, 4096, 65535, 65536, 65537}) {
        SCOPED_TRACE("size " + std::to_string(n));
        expect_round_trip(m(), text_bytes(n, static_cast<std::uint32_t>(n)), p);
        expect_round_trip(m(), random_bytes(n, static_cast<std::uint32_t>(n) + 7), p);
        expect_round_trip(m(), Bytes(n, 0), p);
    }
}

TEST_P(EveryCodec, EveryParameterExtremeRoundTrips) {
    const Bytes in = mixed_bytes(200000, 50000, 21);
    for (const auto& p : param_sets(m())) {
        SCOPED_TRACE(describe(p));
        expect_round_trip(m(), in, p);
    }
}

TEST_P(EveryCodec, OutputIsDeterministic) {
    const Bytes in = mixed_bytes(100000, 20000, 22);
    for (const auto& p : param_sets(m())) {
        SCOPED_TRACE(describe(p));
        auto a = m().encode(in, p, {});
        auto b = m().encode(in, p, {});
        ASSERT_TRUE(a && b);
        EXPECT_EQ(*a, *b);
    }
}

TEST_P(EveryCodec, CorruptTruncatedAndMismatchedInputIsRejected) {
    const ParamValues p = default_params(m().info());
    const Bytes in = text_bytes(100000, 23);
    auto enc = m().encode(in, p, {});
    ASSERT_TRUE(enc) << enc.error().message;
    const Bytes& f = *enc;
    Bytes out(in.size());
    for (std::size_t cut : {std::size_t{0}, std::size_t{1}, f.size() / 3, f.size() / 2, f.size() - 1}) {
        SCOPED_TRACE("cut " + std::to_string(cut));
        EXPECT_FALSE(m().decode(ByteSpan(f).first(cut), out, p, {}));
    }
    Bytes trailing = f;
    trailing.insert(trailing.end(), {0x5A, 0xA5, 0x00, 0xFF});
    EXPECT_FALSE(m().decode(trailing, out, p, {}));
    Bytes big(in.size() + 1), small(in.size() - 1);
    EXPECT_FALSE(m().decode(f, big, p, {}));
    EXPECT_FALSE(m().decode(f, small, p, {}));
    // Damaged payloads: an error, or (when the damage hits literal data) other
    // bytes, which the archive's block checksum and file digests catch; never
    // a crash or a write outside the output buffer.
    std::mt19937 g(24);
    for (int i = 0; i < 300; ++i) {
        Bytes bad = f;
        bad[g() % bad.size()] ^= static_cast<std::uint8_t>(1u << (g() % 8));
        Bytes o(in.size());
        (void)m().decode(bad, o, p, {});
    }
    for (int i = 0; i < 50; ++i) {
        const Bytes junk = random_bytes(1 + g() % 4000, static_cast<std::uint32_t>(g()));
        Bytes o(1 + g() % 100000);
        (void)m().decode(junk, o, p, {});
    }
}

TEST_P(EveryCodec, ThroughThePipeline) {
    const Bytes raw = mixed_bytes(300000, 30000, 25);
    const archive::StageSpec stages[] = {{&m(), default_params(m().info())}};
    auto enc = archive::encode_block(raw, stages, {});
    ASSERT_TRUE(enc) << enc.error().message;
    archive::BlockDesc d;
    d.raw_size = enc->raw_size;
    d.stored_size = enc->payload.size();
    d.stages = enc->stages;
    Bytes out(raw.size());
    ASSERT_TRUE(archive::decode_block(enc->payload, d, out, {}));
    EXPECT_EQ(out, raw);
    auto mem = archive::block_decode_memory(d);
    ASSERT_TRUE(mem);
    EXPECT_GE(*mem, raw.size());
}

// Each allocation that a decoder's library makes is refused once. The block is
// whole, so the error has to say that memory ran out: what is called corrupt
// makes `create` throw away a good archive, and `verify` call it damaged.
TEST_P(EveryCodec, ARefusedAllocationIsNotDamage) {
    using packer::testing::OomPoint;
    struct NoHook {
        ~NoHook() { packer::testing::set_oom_inject_hook({}); }
    } no_hook;
    const Bytes raw = mixed_bytes(40000, 4000, 27);
    const Bytes base = text_bytes(20000, 27);
    const ByteSpan deps[] = {ByteSpan(base)};
    const ParamValues p = default_params(m().info());
    for (const bool with_dictionary : {false, true}) {
        if (with_dictionary && !m().info().raw_dictionary)
            continue;
        BlockContext ctx;
        if (with_dictionary)
            ctx.dependencies = deps;
        const auto enc = m().encode(raw, p, ctx);
        ASSERT_TRUE(enc) << enc.error().message;
        for (std::size_t refused = 0;; ++refused) {
            ASSERT_LT(refused, 10000u);
            std::size_t n = 0;
            packer::testing::set_oom_inject_hook([&](OomPoint at, std::string_view, std::size_t) {
                return at == OomPoint::library_allocation && n++ == refused;
            });
            Bytes out(raw.size());
            const Status s = m().decode(*enc, out, p, ctx);
            packer::testing::set_oom_inject_hook({});
            if (s)
                EXPECT_EQ(out, raw) << "allocation " << refused;
            else
                EXPECT_EQ(s.error().code, ErrorCode::out_of_memory)
                    << "allocation " << refused << ", dictionary " << with_dictionary << ": "
                    << s.error().message;
            if (n <= refused) { // there are no more
                EXPECT_TRUE(s);
                break;
            }
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Codecs, EveryCodec, ::testing::ValuesIn(codec_keys()),
                         [](const ::testing::TestParamInfo<std::string>& i) { return i.param; });

// libzpaq's interpreter has no instruction limit, so a block whose model
// (HCOMP) or postprocessor (PCOMP) program loops forever would hang the
// decoder if the program ever ran. The adapter accepts only the programs its
// encoder writes and compares them before they run. Each case patches the
// first instruction of the program that a level actually executes into a
// jump to itself.
namespace {

struct ZpaqBlock {
    Bytes bytes;
    std::size_t components = 0; // n; levels without components never run HCOMP
    std::size_t hcomp_code = 0; // offset of the first HCOMP instruction
    std::size_t data = 0;       // offset of the first byte after the segment header
};

ZpaqBlock zpaq_block(const BlockMethod& c, ByteSpan raw, std::int64_t level) {
    ZpaqBlock z;
    auto enc = c.encode(raw, ParamValues{level}, {});
    EXPECT_TRUE(enc);
    if (!enc)
        return z;
    z.bytes = *enc;
    const Bytes& b = z.bytes;
    // 13-byte locator tag, "zPQ", level 2, type 1, then the header: size
    // (2 bytes), hh hm ph pm n, n components, 0, HCOMP code, 0.
    constexpr std::size_t h = 18;
    static constexpr std::uint8_t compsize[] = {0, 2, 3, 2, 3, 4, 6, 6, 3, 5};
    const std::size_t hsize = b[h] | (b[h + 1] << 8);
    z.components = b[h + 6];
    std::size_t pos = h + 7;
    for (std::size_t i = 0; i < z.components; ++i) {
        EXPECT_TRUE(b[pos] < std::size(compsize) && compsize[b[pos]] > 0);
        pos += compsize[b[pos]];
    }
    EXPECT_EQ(b[pos], 0) << "end of COMP";
    z.hcomp_code = pos + 1;
    // Segment header: 1, file name, 0, comment, 0, 0.
    pos = h + 2 + hsize;
    EXPECT_EQ(b[pos], 1) << "segment start";
    ++pos;
    while (b[pos] != 0)
        ++pos;
    ++pos;
    while (b[pos] != 0)
        ++pos;
    pos += 2;
    z.data = pos;
    return z;
}

std::string zpaq_text() {
    std::string text;
    for (int i = 0; i < 2000; ++i)
        text += "model program test line " + std::to_string(i) + "\n";
    return text;
}

} // namespace

TEST(Zpaq, BlockWithAForeignModelProgramIsRejectedBeforeItRuns) {
    const auto* e = Registry::instance().find("zpaq");
    ASSERT_TRUE(e && e->block);
    const std::string text = zpaq_text();
    const ByteSpan raw(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    int checked = 0;
    for (std::int64_t level = 1; level <= 5; ++level) {
        ZpaqBlock z = zpaq_block(*e->block, raw, level);
        if (z.components == 0)
            continue;               // HCOMP never runs at this level
        z.bytes[z.hcomp_code] = 63; // JMP, offset -1 from its operand
        z.bytes[z.hcomp_code + 1] = 254;
        Bytes out(raw.size());
        const auto st = e->block->decode(z.bytes, out, ParamValues{level}, {});
        ASSERT_FALSE(st) << level;
        EXPECT_NE(st.error().message.find("model differs"), std::string::npos) << st.error().message;
        ++checked;
    }
    EXPECT_EQ(checked, 3); // levels 3-5 run a context model
}

TEST(Zpaq, BlockWithAForeignPostprocessorIsRejectedBeforeItRuns) {
    const auto* e = Registry::instance().find("zpaq");
    ASSERT_TRUE(e && e->block);
    const std::string text = zpaq_text();
    const ByteSpan raw(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    int checked = 0;
    for (std::int64_t level = 1; level <= 2; ++level) {
        // LZ77 levels store the coded stream unmodeled, so PCOMP is plain:
        // 4-byte chunk length, then 1 (PCOMP follows), 2-byte length, code.
        ZpaqBlock z = zpaq_block(*e->block, raw, level);
        ASSERT_EQ(z.components, 0u) << level;
        const std::size_t code = z.data + 4 + 3;
        ASSERT_EQ(z.bytes[z.data + 4], 1) << "PCOMP present, level " << level;
        z.bytes[code] = 63; // JMP, offset -1 from its operand
        z.bytes[code + 1] = 254;
        Bytes out(raw.size());
        const auto st = e->block->decode(z.bytes, out, ParamValues{level}, {});
        ASSERT_FALSE(st) << level;
        EXPECT_NE(st.error().message.find("postprocessor differs"), std::string::npos) << st.error().message;
        ++checked;
    }
    EXPECT_EQ(checked, 2);
}

// Regression (UndefinedBehaviorSanitizer, D-0052): an empty block followed by
// tags made Snappy's writer compute offsets from the empty output's null
// buffer. An empty block is the one-byte header alone; anything after it is
// refused before Snappy decodes.
TEST(Snappy, EmptyBlockWithTrailingTagsIsRefused) {
    const auto* e = Registry::instance().find("snappy");
    ASSERT_TRUE(e && e->block);
    Bytes out;
    EXPECT_TRUE(e->block->decode(Bytes{0x00}, out, ParamValues{}, {}));
    const Bytes trailing{0x00, 0x01, 0x05}; // length 0, then a 4-byte copy from offset 5
    const auto st = e->block->decode(trailing, out, ParamValues{}, {});
    ASSERT_FALSE(st);
    EXPECT_EQ(st.error().code, ErrorCode::corrupt);
}

// Brotli's encoder is built with BROTLI_ENCODER_CLEANUP_ON_OOM: by default it
// calls exit() when an allocation fails, which ended the whole process from a
// worker thread (static destructors then waited for the other workers). With
// cleanup the call returns and frees what it allocated; it may still report a
// finished stream after a refused allocation, so the adapter fails the
// encoding whenever its allocator refused one (src/codecs/brotli.cpp).
TEST(Brotli, EncoderReturnsAndFreesEverythingWhenAnAllocationFails) {
    struct Budget {
        int left = 0;
        int live = 0;
        int refused = 0;
    };
    const auto alloc = [](void* opaque, std::size_t n) -> void* {
        auto& b = *static_cast<Budget*>(opaque);
        void* p = b.left-- > 0 ? std::malloc(n) : nullptr;
        if (p)
            ++b.live;
        else
            ++b.refused;
        return p;
    };
    const auto release = [](void* opaque, void* p) {
        if (!p)
            return;
        --static_cast<Budget*>(opaque)->live;
        std::free(p);
    };
    std::mt19937 rng(7);
    std::string text;
    const char* words[] = {"block ", "archive ", "stream ", "index ", "codec ", "the ", "of ", "\n"};
    while (text.size() < (16u << 10))
        text += words[rng() % 8];
    for (const std::uint32_t quality : {5u, 11u}) {
        int refused_inside = 0;
        bool clean = false;
        for (int budget = 0; budget < 5000 && !clean; ++budget) {
            Budget b{budget};
            BrotliEncoderState* s = BrotliEncoderCreateInstance(alloc, release, &b);
            if (!s) {
                EXPECT_EQ(b.live, 0) << budget;
                continue;
            }
            ASSERT_TRUE(BrotliEncoderSetParameter(s, BROTLI_PARAM_QUALITY, quality));
            ASSERT_TRUE(BrotliEncoderSetParameter(s, BROTLI_PARAM_LGWIN, 22));
            std::vector<std::uint8_t> out(BrotliEncoderMaxCompressedSize(text.size()) + 1024);
            std::size_t avail_in = text.size(), avail_out = out.size();
            const auto* next_in = reinterpret_cast<const std::uint8_t*>(text.data());
            std::uint8_t* next_out = out.data();
            const bool finished = BrotliEncoderCompressStream(s, BROTLI_OPERATION_FINISH, &avail_in, &next_in,
                                                              &avail_out, &next_out, nullptr) &&
                                  BrotliEncoderIsFinished(s);
            BrotliEncoderDestroyInstance(s);
            EXPECT_EQ(b.live, 0) << "quality " << quality << ", allocation budget " << budget;
            if (b.refused > 0) {
                ++refused_inside;
                continue;
            }
            ASSERT_TRUE(finished) << quality;
            std::string back(text.size(), '\0');
            std::size_t n = back.size();
            ASSERT_EQ(BrotliDecoderDecompress(out.size() - avail_out, out.data(), &n,
                                              reinterpret_cast<std::uint8_t*>(back.data())),
                      BROTLI_DECODER_RESULT_SUCCESS);
            EXPECT_EQ(back.substr(0, n), text) << quality;
            clean = true;
        }
        EXPECT_TRUE(clean) << quality;
        EXPECT_GT(refused_inside, 1) << quality;
    }
}

TEST(Lzma2, SevenZipEncoderWritesAStreamLiblzmaDecodes) {
    // 7-Zip's encoder from the LZMA SDK writes the same format (D-0066).
    const MethodEntry* e = Registry::instance().find("lzma2");
    ASSERT_NE(e, nullptr);
    const std::size_t enc = *param_index(e->info, "encoder");
    const std::size_t extreme = *param_index(e->info, "extreme");
    const Bytes in = text_bytes(300000, 21);
    ParamValues p = default_params(e->info);
    auto by_liblzma = e->block->encode(in, p, {});
    p[enc] = 1;
    auto by_sdk = e->block->encode(in, p, {});
    ASSERT_TRUE(by_liblzma && by_sdk);
    EXPECT_NE(*by_liblzma, *by_sdk);
    EXPECT_EQ((*by_liblzma)[0], (*by_sdk)[0]); // the same dictionary property
    EXPECT_EQ(*e->block->encode(in, p, {}), *by_sdk);
    for (const std::int64_t recorded : {0, 1}) { // the decoder does not depend on the encoder
        p[enc] = recorded;
        Bytes out(in.size());
        ASSERT_TRUE(e->block->decode(*by_sdk, out, p, {}));
        EXPECT_EQ(out, in);
    }
    ParamValues q = default_params(e->info);
    q[*param_index(e->info, "nice_len")] = 4; // enough for liblzma's bt4, not for 7-Zip's encoder
    EXPECT_TRUE(e->block->check_params(q));
    q[enc] = 1;
    EXPECT_FALSE(e->block->check_params(q));
    const auto alts = e->block->alternatives(default_params(e->info));
    ASSERT_EQ(alts.size(), 1u);
    EXPECT_EQ(alts[0][enc], 1);
    EXPECT_EQ(alts[0][extreme], 1);
    EXPECT_TRUE(e->block->alternatives(alts[0]).empty()); // liblzma's is none to it (D-0113)
}

// 7-Zip's encoder looks for matches on a thread of its own when it may, and
// writes the same stream (D-0113). Hash chains have no such thread.
TEST(Lzma2, ASecondThreadDoesNotChangeTheStream) {
    const MethodEntry* e = Registry::instance().find("lzma2");
    ASSERT_TRUE(e && e->block);
    Bytes in = text_bytes(3u << 20, 4);
    std::mt19937 g(5);
    for (std::size_t i = in.size() / 2; i < in.size() / 2 + (1u << 20); ++i)
        in[i] = static_cast<std::uint8_t>(g());
    for (const auto& settings :
         {std::map<std::string, std::int64_t>{{"preset", 9}, {"extreme", 1}, {"encoder", 1}},
          std::map<std::string, std::int64_t>{{"preset", 6}, {"dict_log", 18}, {"encoder", 1}},
          std::map<std::string, std::int64_t>{{"preset", 2}, {"encoder", 1}}}) {
        ParamValues p = default_params(e->info);
        for (const auto& [key, value] : settings)
            p[*param_index(e->info, key)] = value;
        for (const std::size_t n : {std::size_t{0}, std::size_t{1}, std::size_t{70000}, in.size()}) {
            const ByteSpan data = ByteSpan(in).first(n);
            BlockContext two;
            two.second_thread = true;
            const auto a = e->block->encode(data, p, {});
            const auto b = e->block->encode(data, p, two);
            ASSERT_TRUE(a && b) << (a ? b.error().message : a.error().message);
            EXPECT_EQ(*a, *b) << n;
            Bytes back(n);
            ASSERT_TRUE(e->block->decode(*b, back, p, {}));
            EXPECT_TRUE(std::ranges::equal(back, data));
        }
    }
}

// A block of 64 MiB takes this encoder a minute. It ends at the next chunk
// after a stop, with one thread and with two.
TEST(Lzma2, SevenZipEncoderCanBeStopped) {
    using clock = std::chrono::steady_clock;
    const MethodEntry* e = Registry::instance().find("lzma2");
    ASSERT_TRUE(e && e->block);
    ParamValues p = default_params(e->info);
    for (const auto& [key, value] :
         std::map<std::string, std::int64_t>{{"preset", 9}, {"extreme", 1}, {"encoder", 1}})
        p[*param_index(e->info, key)] = value;
    const Bytes in = text_bytes(4u << 20, 6);
    for (const bool second : {false, true}) {
        std::stop_source source;
        BlockContext ctx;
        ctx.stop = source.get_token();
        ctx.second_thread = second;
        source.request_stop();
        const auto start = clock::now();
        const auto stopped = e->block->encode(in, p, ctx);
        const auto took = clock::now() - start;
        ASSERT_FALSE(stopped);
        EXPECT_EQ(stopped.error().code, ErrorCode::cancelled) << stopped.error().message;
        const auto begun = clock::now();
        ASSERT_TRUE(e->block->encode(ByteSpan(in).first(2u << 20), p, {}));
        EXPECT_LT(took, clock::now() - begun) << "half of the block takes longer than the stop";
    }
}

TEST(Lzma, LiblzmaAndSdkEncodersAndWordAlignedContextRoundTrip) {
    const MethodEntry* e = Registry::instance().find("lzma");
    ASSERT_NE(e, nullptr);
    const std::size_t enc = *param_index(e->info, "encoder");
    const std::size_t lc = *param_index(e->info, "lc");
    const std::size_t lp = *param_index(e->info, "lp");
    const std::size_t pb = *param_index(e->info, "pb");
    const Bytes in = text_bytes(200000, 31);
    ParamValues p = default_params(e->info);
    auto by_liblzma = e->block->encode(in, p, {});
    p[enc] = 1;
    auto by_sdk = e->block->encode(in, p, {});
    ASSERT_TRUE(by_liblzma && by_sdk);
    EXPECT_EQ(Bytes(by_liblzma->begin(), by_liblzma->begin() + 5),
              Bytes(by_sdk->begin(), by_sdk->begin() + 5));
    for (const std::int64_t recorded : {0, 1}) {
        p[enc] = recorded;
        Bytes out(in.size());
        ASSERT_TRUE(e->block->decode(*by_sdk, out, p, {}));
        EXPECT_EQ(out, in);
    }
    // Word-aligned context (lc=0, lp=2, pb=2) on 4-byte records, and lc + lp > 4 rejection.
    ParamValues aligned = default_params(e->info);
    aligned[lc] = 0;
    aligned[lp] = 2;
    aligned[pb] = 2;
    expect_round_trip(*e->block, in, aligned);
    aligned[enc] = 1;
    expect_round_trip(*e->block, in, aligned);
    ParamValues invalid = default_params(e->info);
    invalid[lc] = 3;
    invalid[lp] = 2; // lc + lp == 5 > 4
    EXPECT_FALSE(e->block->check_params(invalid));
    invalid[lc] = -1; // 3, where the content says nothing
    EXPECT_FALSE(e->block->check_params(invalid));
    EXPECT_EQ(e->block->alternatives(default_params(e->info)).size(), 2u);
}

// D-0117: lc, lp, and pb are in the stream alone, so an archive is read by the versions that did not know
// them.
TEST(Lzma2, LiteralAndPositionBitsAreSettingsOfTheEncoderAlone) {
    const MethodEntry* e = Registry::instance().find("lzma2");
    ASSERT_NE(e, nullptr);
    const std::size_t lc = *param_index(e->info, "lc");
    const std::size_t lp = *param_index(e->info, "lp");
    const std::size_t pb = *param_index(e->info, "pb");
    const Bytes in = text_bytes(200000, 32);
    const ParamValues general = default_params(e->info);
    const auto as_before = e->block->encode(in, general, {});
    ASSERT_TRUE(as_before);
    for (const std::int64_t encoder : {0, 1})
        for (const auto& [c, l, b] :
             {std::array<std::int64_t, 3>{4, 0, 0}, {0, 2, 2}, {1, 3, 3}, {3, 0, 2}}) {
            ParamValues p = general;
            p[*param_index(e->info, "encoder")] = encoder;
            p[lc] = c;
            p[lp] = l;
            p[pb] = b;
            const auto enc = e->block->encode(in, p, {});
            ASSERT_TRUE(enc) << enc.error().message;
            ParamValues seen = general;
            e->block->read_from_data(ByteSpan(*enc).first(BlockMethod::kPeek), seen);
            EXPECT_EQ((std::array{seen[lc], seen[lp], seen[pb]}), (std::array{c, l, b}));
            p[*param_index(e->info, "encoder")] = 0;
            EXPECT_EQ(serialize_params(e->info, p), serialize_params(e->info, general));
            Bytes out(in.size());
            ASSERT_TRUE(e->block->decode(*enc, out, general, {}));
            EXPECT_EQ(out, in);
            if (encoder == 0) {
                EXPECT_EQ(*enc == *as_before, c == 3 && l == 0 && b == 2);
            }
        }
    ParamValues seen = general;
    e->block->read_from_data(ByteSpan(*as_before).first(3), seen);
    EXPECT_EQ(seen, general);
}

// D-0117: what the help says of 'text'. A Brotli that makes something of the mode fails here, and then text
// should get it.
TEST(Brotli, TheTextModeChangesNothingAndTheFontModeDoesFromQualityFour) {
    const auto& br = codecs::brotli();
    const std::size_t mode = *param_index(br.info(), "mode");
    for (const Bytes& in : {text_bytes(300000, 43), mixed_bytes(100000, 100000, 44)})
        for (std::int64_t quality = 0; quality <= 11; ++quality) {
            ParamValues p = default_params(br.info());
            p[0] = quality;
            const auto by_content = br.encode(in, p, {});
            p[mode] = 0;
            const auto generic = br.encode(in, p, {});
            p[mode] = 1;
            const auto text = br.encode(in, p, {});
            p[mode] = 2;
            const auto font = br.encode(in, p, {});
            ASSERT_TRUE(by_content && generic && text && font);
            EXPECT_EQ(*text, *generic) << "quality " << quality;
            EXPECT_EQ(*by_content, *generic) << "quality " << quality;
            if (quality >= 4 && quality <= 9) {
                EXPECT_NE(*font, *generic) << "quality " << quality;
            }
            expect_round_trip(br, in, p);
        }
}

TEST(Brotli, DistanceCodesAreSettingsOfTheEncoderAlone) {
    const auto& br = codecs::brotli();
    const std::size_t postfix = *param_index(br.info(), "npostfix");
    const std::size_t direct = *param_index(br.info(), "ndirect");
    const Bytes in = mixed_bytes(200000, 50000, 45);
    ParamValues p = default_params(br.info());
    p[0] = 9;
    const auto as_before = br.encode(in, p, {});
    const Bytes stored = serialize_params(br.info(), p);
    p[postfix] = 2;
    p[direct] = 12;
    const auto special = br.encode(in, p, {});
    ASSERT_TRUE(as_before && special);
    EXPECT_NE(*special, *as_before);
    EXPECT_EQ(serialize_params(br.info(), p), stored);
    expect_round_trip(br, in, p);
    for (const auto& [n, d] : {std::pair{2, 13}, {1, 32}, {0, 16}}) { // no multiple, or too many
        p[postfix] = n;
        p[direct] = d;
        EXPECT_FALSE(br.check_params(p)) << n << " " << d;
        EXPECT_FALSE(br.encode(in, p, {}));
    }
}

TEST(Brotli, RawDictionaryAndLargeWindowRoundTrip) {
    const auto& br = codecs::brotli();
    const Bytes base = random_bytes(32768, 41); // incompressible without the dictionary
    Bytes in = base;
    in[1000] ^= 1;
    const ByteSpan deps[] = {ByteSpan(base)};
    BlockContext ctx;
    ctx.dependencies = deps;
    auto params = [&](std::int64_t quality, std::int64_t lgwin) {
        ParamValues q = default_params(br.info());
        q[0] = quality;
        q[1] = lgwin;
        return q;
    };
    const ParamValues p = params(9, 22);
    auto without = br.encode(in, p, {});
    auto enc = br.encode(in, p, ctx);
    ASSERT_TRUE(without && enc);
    EXPECT_GT(without->size(), 32768u);
    EXPECT_LT(enc->size(), 1024u);
    Bytes out(in.size());
    ASSERT_TRUE(br.decode(*enc, out, p, ctx));
    EXPECT_EQ(out, in);
    // Without the dictionary the stream fails verification/decoding.
    Bytes bad(in.size(), 0);
    if (br.decode(*enc, bad, p, {})) {
        EXPECT_NE(bad, in);
    }

    // Large Window Brotli (lgwin = 26 > 24).
    const Bytes large_in = text_bytes(120000, 42);
    const ParamValues lw = params(4, 26);
    expect_round_trip(br, large_in, lw);
    // Decoding a large-window stream when parameters only allow lgwin=22 is rejected.
    auto lw_enc = br.encode(large_in, lw, {});
    ASSERT_TRUE(lw_enc);
    Bytes lw_out(large_in.size());
    EXPECT_FALSE(br.decode(*lw_enc, lw_out, p, {}));
}
