// bzip2 stream reconstruction (D-0058): streams libbzip2 1.0.8 wrote at any
// block size are found anywhere in a file and rebuilt byte for byte;
// streams it does not reproduce, damaged streams, and other data are left
// alone; malformed parameters and parts fail cleanly; identification
// recommends it for bzip2 files and archives apply it.
#include "analysis/identify.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/selftest.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <bzlib.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <string>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::bzip2_rebuild();
}

Bytes text(std::size_t n, std::uint32_t seed) {
    static const char* words[] = {"river ", "stone ",  "cloud ", "maple ",
                                  "ember ", "harbor ", "quiet ", "lantern "};
    Bytes out;
    std::uint32_t s = seed;
    while (out.size() < n) {
        s = s * 1103515245u + 12345u;
        const std::string_view w = words[(s >> 16) & 7];
        out.insert(out.end(), w.begin(), w.end());
        if (((s >> 8) & 15) == 0)
            out.push_back('\n');
    }
    out.resize(n);
    return out;
}

// A .bz2 stream of `data` from the bzip2 codec (BZ2_bzBuffToBuffCompress).
Bytes bz2(const Bytes& data, int block_size) {
    const MethodEntry* e = Registry::instance().find("bzip2");
    ParamValues p = default_params(e->info);
    p[0] = block_size;
    auto r = e->block->encode(data, p, {});
    EXPECT_TRUE(r) << r.error().message;
    return r ? *r : Bytes{};
}

// A valid stream libbzip2 does not write on its own: a flush ends the first
// block early.
Bytes flushed(const Bytes& data) {
    bz_stream s{};
    EXPECT_EQ(BZ2_bzCompressInit(&s, 9, 0, 30), BZ_OK);
    Bytes out(data.size() + data.size() / 50 + 1200);
    s.next_out = reinterpret_cast<char*>(out.data());
    s.avail_out = static_cast<unsigned>(out.size());
    const std::size_t half = data.size() / 2;
    s.next_in = const_cast<char*>(reinterpret_cast<const char*>(data.data()));
    s.avail_in = static_cast<unsigned>(half);
    while (BZ2_bzCompress(&s, BZ_FLUSH) == BZ_FLUSH_OK) {
    }
    s.avail_in = static_cast<unsigned>(data.size() - half);
    while (BZ2_bzCompress(&s, BZ_FINISH) == BZ_FINISH_OK) {
    }
    out.resize(out.size() - s.avail_out);
    BZ2_bzCompressEnd(&s);
    return out;
}

Result<Bytes> inverse(const std::vector<Bytes>& parts, ByteSpan params, std::uint64_t size) {
    std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, params, size, {});
}

std::optional<TransformOutput> round_trip(const Bytes& in) {
    auto f = tf().forward(in, {});
    EXPECT_TRUE(f) << f.error().message;
    if (!f || !*f)
        return std::nullopt;
    auto back = inverse((*f)->parts, (*f)->params, in.size());
    EXPECT_TRUE(back) << back.error().message;
    if (back) {
        EXPECT_EQ(*back, in);
    }
    return std::move(**f);
}

Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const auto& p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const stdfs::path& p, ByteSpan b) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-bz2-" + std::to_string(rd()) + std::to_string(rd()));
        stdfs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(path_, ec);
    }
    stdfs::path operator/(const char* s) const { return path_ / s; }

private:
    stdfs::path path_;
};

} // namespace

TEST(Bzip2Rebuild, IsRegisteredAsAPinnedTransform) {
    const MethodEntry* e = Registry::instance().find("bzip2-rebuild");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->transform, &tf());
    EXPECT_EQ(e->info.id, method_id::bzip2_rebuild);
    EXPECT_EQ(e->info.id, 0x0089);
    EXPECT_EQ(e->info.version, 1);
    EXPECT_EQ(e->info.kind, MethodKind::transform);
    EXPECT_TRUE(e->info.pinned_encoder);
    EXPECT_TRUE(e->info.safe_for_untrusted);
    EXPECT_FALSE(e->info.stable_public_format);
    EXPECT_EQ(e->info.library_version, "1.0.8");
}

TEST(Bzip2Rebuild, StreamsOfEveryBlockSizeAreRebuiltAnywhereInAFile) {
    for (int level = 1; level <= 9; ++level) {
        SCOPED_TRACE(level);
        // More than one block at the smaller sizes.
        const Bytes data = text(250000, static_cast<std::uint32_t>(level));
        const Bytes z = bz2(data, level);
        auto o = round_trip(z);
        ASSERT_TRUE(o);
        EXPECT_TRUE(o->parts[0].empty());
        EXPECT_EQ(o->parts[1], data);
        EXPECT_TRUE(o->part_boundaries.empty());
        EXPECT_EQ(o->params[0], 1);     // one stream
        EXPECT_EQ(o->params[1], level); // its block size
    }
    // Two streams inside other data, and a multi-stream file (pbzip2's
    // layout): residual and concatenated data, sub-stream boundaries.
    const Bytes a = text(70000, 21), b = text(130000, 22);
    const Bytes head(100, 'H'), mid{'-', '-', '-'}, tail(57, 'T');
    auto o = round_trip(cat({head, bz2(a, 9), mid, bz2(b, 3), tail}));
    ASSERT_TRUE(o);
    EXPECT_EQ(o->parts[0], cat({head, mid, tail}));
    EXPECT_EQ(o->parts[1], cat({a, b}));
    ASSERT_EQ(o->part_boundaries.size(), 2u);
    EXPECT_EQ(o->part_boundaries[1], (std::vector<std::uint64_t>{0, a.size()}));
    EXPECT_EQ(o->note.find("2 bzip2 streams rebuilt"), 0u) << o->note;
    o = round_trip(cat({bz2(a, 9), bz2(b, 9)}));
    ASSERT_TRUE(o);
    EXPECT_TRUE(o->parts[0].empty());
    // The output does not depend on anything but the input.
    auto again = tf().forward(cat({bz2(a, 9), bz2(b, 9)}), {});
    ASSERT_TRUE(again && *again);
    EXPECT_EQ((*again)->parts, o->parts);
    EXPECT_EQ((*again)->params, o->params);
}

TEST(Bzip2Rebuild, StreamsItCannotReproduceAndOtherDataAreLeftAlone) {
    const Bytes data = text(200000, 31);
    // A flushed stream decompresses but differs from libbzip2's own output.
    const Bytes f = flushed(data);
    ASSERT_NE(f, bz2(data, 9));
    auto r = tf().forward(f, {});
    ASSERT_TRUE(r);
    EXPECT_FALSE(*r);
    // ...and is kept as it is next to one that is rebuilt.
    auto o = round_trip(cat({f, bz2(data, 9)}));
    ASSERT_TRUE(o);
    EXPECT_EQ(o->parts[0], f);
    EXPECT_NE(o->note.find("1 stream not reproducible"), std::string::npos) << o->note;
    // Damaged and truncated streams, a bare header, text, nothing.
    Bytes damaged = bz2(data, 9);
    damaged[damaged.size() / 2] ^= 0x10;
    const Bytes z = bz2(data, 9);
    const Bytes truncated(z.begin(), z.begin() + static_cast<std::ptrdiff_t>(z.size() - 9));
    const std::string header = "BZh91AY&SY and then nothing a decoder accepts";
    for (const Bytes& in : {damaged, truncated, Bytes(header.begin(), header.end()), data, Bytes{}}) {
        auto x = tf().forward(in, {});
        ASSERT_TRUE(x);
        EXPECT_FALSE(*x);
    }
    // Tiny streams do not repay their table entry.
    auto tiny = tf().forward(bz2(Bytes{'a', 'b', 'c'}, 9), {});
    ASSERT_TRUE(tiny);
    EXPECT_FALSE(*tiny);
}

TEST(Bzip2Rebuild, ExpansionBudgetIsRespected) {
    const Bytes data = text(2u << 20, 7);
    const Bytes z = bz2(data, 9);
    ASSERT_LT(z.size() + (1u << 20), data.size());
    TransformContext ctx;
    ctx.max_expansion = z.size() + (1u << 20);
    auto r = tf().forward(z, ctx);
    ASSERT_TRUE(r);
    EXPECT_FALSE(*r);
    ctx.max_expansion = z.size() + data.size();
    r = tf().forward(z, ctx);
    ASSERT_TRUE(r && *r);
}

TEST(Bzip2Rebuild, InverseRejectsMalformedInput) {
    const Bytes a = text(60000, 41), b = text(9000, 42);
    const Bytes in = cat({Bytes(10, 'x'), bz2(a, 9), Bytes(5, 'y'), bz2(b, 2)});
    auto f = tf().forward(in, {});
    ASSERT_TRUE(f && *f);
    const std::vector<Bytes> good = (*f)->parts;
    const Bytes params = (*f)->params;
    ASSERT_TRUE(inverse(good, params, in.size()));
    auto fails = [&](const std::vector<Bytes>& parts, ByteSpan p, std::uint64_t size) {
        auto r = inverse(parts, p, size);
        return !r && r.error().code == ErrorCode::corrupt;
    };
    EXPECT_TRUE(fails({good[0]}, params, in.size()));
    EXPECT_TRUE(fails({good[0], good[1], {}}, params, in.size()));
    EXPECT_TRUE(fails(good, params, in.size() + 1));
    EXPECT_TRUE(fails(good, params, in.size() - 1));
    EXPECT_TRUE(fails(good, Bytes{0}, in.size())); // empty table
    EXPECT_TRUE(fails(good, ByteSpan(params).first(params.size() - 1), in.size()));
    {
        Bytes p = params;
        p.push_back(0);
        EXPECT_TRUE(fails(good, p, in.size()));
    }
    for (int level : {0, 10}) {
        Bytes p = params;
        p[1] = static_cast<std::uint8_t>(level);
        EXPECT_TRUE(fails(good, p, in.size()));
    }
    {
        auto p = good;
        p[1].push_back('z'); // unused data
        EXPECT_TRUE(fails(p, params, in.size() + 1));
        p = good;
        p[0].pop_back();
        EXPECT_TRUE(fails(p, params, in.size() - 1));
    }
    std::mt19937 rng(9);
    for (int i = 0; i < 300; ++i) {
        auto p = good;
        Bytes prm = params;
        Bytes& m = i % 3 == 0 ? prm : p[rng() % 2];
        if (m.empty())
            continue;
        m[rng() % m.size()] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
        auto r = inverse(p, prm, in.size());
        if (r) {
            EXPECT_EQ(r->size(), in.size());
        } else {
            EXPECT_EQ(r.error().code, ErrorCode::corrupt);
        }
    }
}

TEST(Bzip2Rebuild, IdentificationRecommendsItAndArchivesApplyIt) {
    const Bytes data = text(300000, 51);
    const Bytes z = bz2(data, 9);
    const auto c = analysis::classify(ByteSpan(z).first(std::min<std::size_t>(z.size(), 64u << 10)), z.size(),
                                      "notes.bz2");
    EXPECT_EQ(c.format, "bzip2");
    ASSERT_FALSE(c.recommended_transforms.empty());
    EXPECT_EQ(c.recommended_transforms[0], "bzip2-recompress");
    EXPECT_EQ(analysis::transform_status("bzip2-recompress"),
              "available (bzip2 reconstruction (libbzip2 1.0.8))");

    TempDir t;
    stdfs::create_directories(t / "in");
    write_file(t / "in/notes.bz2", z);
    for (const char* name : {"Balanced", "Archive Preservation"}) {
        engine::CreateOptions o;
        o.inputs = {t / "in"};
        o.output = t / "x.pkra";
        o.profile = *config::find_builtin(name);
        o.profile.optimization.transform_guard = false; // the stream is too small to pay (D-0061)
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        auto cr = engine::create_archive(o, pr);
        ASSERT_TRUE(cr) << name << ": " << cr.error().message;
        bool applied = false;
        for (const auto& r : cr->transforms)
            if (r.method == "bzip2-rebuild" && r.applied)
                applied = true;
        // Archive Preservation uses stable public formats only.
        EXPECT_EQ(applied, std::string_view(name) == "Balanced") << name;
        stdfs::remove_all(t / "out");
        engine::ExtractOptions eo;
        eo.archive = t / "x.pkra";
        eo.destination = t / "out";
        auto x = engine::extract_archive(eo, pr);
        ASSERT_TRUE(x) << name << ": " << x.error().message;
        EXPECT_EQ(read_file(t / "out/in/notes.bz2"), z) << name;
    }
}
