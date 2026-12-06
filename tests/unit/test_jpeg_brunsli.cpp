// Brunsli JPEG repacking (Sections 2.8, 7, 31.2; D-0028): every synthetic
// fixture (baseline 4:4:4 and 4:2:0 with partial MCUs, grayscale,
// progressive, optimized tables, restart markers, Exif and comment, CMYK)
// is repacked smaller and rebuilt bit-exactly; inputs that are not JPEG are
// left alone; geometry beyond the coefficient budget is refused before the
// library allocates; malformed streams fail cleanly; archives extract the
// original files.
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <set>
#include <string>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::jpeg_brunsli();
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

stdfs::path fixtures() {
    return stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg";
}

std::vector<stdfs::path> fixture_files() {
    std::vector<stdfs::path> v;
    for (const auto& e : stdfs::directory_iterator(fixtures()))
        if (e.path().extension() == ".jpg")
            v.push_back(e.path());
    std::sort(v.begin(), v.end());
    return v;
}

Result<Bytes> inverse(const TransformOutput& o, std::uint64_t size) {
    std::vector<ByteSpan> parts(o.parts.begin(), o.parts.end());
    return tf().inverse(parts, o.params, size, {});
}

void base128(Bytes& b, std::uint64_t v) {
    do {
        b.push_back(static_cast<std::uint8_t>((v & 0x7F) | (v > 0x7F ? 0x80 : 0)));
        v >>= 7;
    } while (v);
}

// A Brunsli signature and header section with the given geometry.
Bytes brunsli_header(std::uint64_t w, std::uint64_t h, std::uint64_t version_comp,
                     std::uint64_t subsampling) {
    Bytes fields;
    fields.push_back(1 << 3);
    base128(fields, w);
    fields.push_back(2 << 3);
    base128(fields, h);
    fields.push_back(3 << 3);
    base128(fields, version_comp);
    fields.push_back(4 << 3);
    base128(fields, subsampling);
    Bytes b{0x0A, 0x04, 'B', 0xD2, 0xD5, 'N', (2 << 3) | 2};
    base128(b, fields.size());
    b.insert(b.end(), fields.begin(), fields.end());
    b.insert(b.end(), 64, 0);
    return b;
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-jpeg-" + std::to_string(rd()) + std::to_string(rd()));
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

TEST(JpegBrunsli, IsRegisteredAsAPinnedTransform) {
    const MethodEntry* e = Registry::instance().find("jpeg-brunsli");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->transform, &tf());
    EXPECT_EQ(e->info.id, method_id::jpeg_brunsli);
    EXPECT_EQ(e->info.version, 1);
    EXPECT_EQ(e->info.kind, MethodKind::transform);
    EXPECT_TRUE(e->info.pinned_encoder);
    EXPECT_TRUE(e->info.safe_for_untrusted);
    EXPECT_TRUE(e->info.whole_buffer);
    EXPECT_FALSE(e->info.stable_public_format);
}

TEST(JpegBrunsli, EveryFixtureIsRepackedAndRebuiltExactly) {
    const auto files = fixture_files();
    ASSERT_EQ(files.size(), 8u);
    for (const auto& f : files) {
        const Bytes jpg = read_file(f);
        auto out = tf().forward(jpg, {});
        ASSERT_TRUE(out) << f << ": " << out.error().message;
        ASSERT_TRUE(*out) << f << ": not applied";
        const TransformOutput& o = **out;
        EXPECT_TRUE(o.params.empty());
        ASSERT_EQ(o.parts.size(), 1u);
        EXPECT_LT(o.parts[0].size(), jpg.size()) << f;
        EXPECT_NE(o.note.find("Brunsli"), std::string::npos);
        auto back = inverse(o, jpg.size());
        ASSERT_TRUE(back) << f << ": " << back.error().message;
        EXPECT_EQ(*back, jpg) << f;
        // The recorded size is binding.
        EXPECT_FALSE(inverse(o, jpg.size() - 1));
        EXPECT_FALSE(inverse(o, jpg.size() + 1));
    }
}

TEST(JpegBrunsli, OtherInputsAreLeftAlone) {
    const Bytes jpg = read_file(fixtures() / "baseline-444.jpg");
    const std::string text(5000, 'a');
    for (const Bytes& in : {Bytes(text.begin(), text.end()), Bytes{}, Bytes{0xFF, 0xD8},
                            Bytes(jpg.begin(), jpg.begin() + 200)}) {
        auto out = tf().forward(in, {});
        ASSERT_TRUE(out) << out.error().message;
        EXPECT_FALSE(*out) << in.size();
    }
    // Truncated scan data or trailing bytes: either not applied or rebuilt exactly.
    Bytes tail = jpg;
    tail.insert(tail.end(), {'t', 'r', 'a', 'i', 'l'});
    for (const Bytes& in : {Bytes(jpg.begin(), jpg.end() - 300), tail}) {
        auto out = tf().forward(in, {});
        ASSERT_TRUE(out) << out.error().message;
        if (!*out)
            continue;
        auto back = inverse(**out, in.size());
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, in);
    }
}

TEST(JpegBrunsli, GeometryBeyondTheBudgetIsRefusedBeforeDecoding) {
    // JPEG: SOF0 of 65535 x 65535 with three 15x15-sampled components.
    Bytes sof{0xFF, 0xD8, 0xFF, 0xC0, 0, 17, 8, 0xFF, 0xFF, 0xFF, 0xFF, 3};
    for (std::uint8_t c = 1; c <= 3; ++c)
        sof.insert(sof.end(), {c, 0xFF, 0});
    sof.insert(sof.end(), 1000, 0);
    auto out = tf().forward(sof, {});
    ASSERT_TRUE(out) << out.error().message;
    EXPECT_FALSE(*out);

    // Brunsli: 65535 x 65535, four components at 15x15 sampling.
    const Bytes big = brunsli_header(65535, 65535, (2 << 2) | 3, 0xEEEEEEEEu);
    const ByteSpan parts[] = {big};
    auto r = tf().inverse(parts, {}, 1u << 20, {});
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::limit_exceeded) << r.error().message;

    // Within the budget, but more blocks than a JPEG of the recorded size can
    // hold (one bit per block at least).
    const Bytes wide = brunsli_header(4096, 4096, (2 << 2) | 0, 0);
    const ByteSpan wide_parts[] = {wide};
    auto w = tf().inverse(wide_parts, {}, 1000, {});
    ASSERT_FALSE(w);
    EXPECT_EQ(w.error().code, ErrorCode::corrupt);
    EXPECT_NE(w.error().message.find("blocks"), std::string::npos) << w.error().message;
    Bytes wide_sof{0xFF, 0xD8, 0xFF, 0xC0, 0, 11, 8, 0x10, 0x00, 0x10, 0x00, 1, 1, 0x11, 0};
    wide_sof.insert(wide_sof.end(), 1000, 0);
    auto f = tf().forward(wide_sof, {});
    ASSERT_TRUE(f) << f.error().message;
    EXPECT_FALSE(*f);

    // A small geometry passes the checks and fails in the decoder.
    const Bytes small = brunsli_header(16, 16, (2 << 2) | 0, 0);
    const ByteSpan small_parts[] = {small};
    auto s = tf().inverse(small_parts, {}, 1000, {});
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().code, ErrorCode::corrupt);
}

TEST(JpegBrunsli, InverseRejectsMalformedInput) {
    const Bytes jpg = read_file(fixtures() / "progressive.jpg");
    auto out = tf().forward(jpg, {});
    ASSERT_TRUE(out && *out);
    const Bytes good = (*out)->parts[0];
    // Wrong part count, parameters, or recorded size.
    const ByteSpan two[] = {good, good};
    EXPECT_FALSE(tf().inverse(two, {}, jpg.size(), {}));
    const ByteSpan one[] = {good};
    const Bytes params{1};
    EXPECT_FALSE(tf().inverse(one, params, jpg.size(), {}));
    EXPECT_FALSE(tf().inverse(one, {}, 512ull << 20, {}));
    // Mutations fail cleanly or (when the damage lands in unused bits) rebuild a
    // stream of the recorded size; the archive's digest catches the latter.
    std::mt19937 g(7);
    for (int i = 0; i < 300; ++i) {
        Bytes m = good;
        if (m.empty())
            continue;
        switch (i % 3) {
        case 0:
            m[g() % m.size()] ^= static_cast<std::uint8_t>(1u << (g() % 8));
            break;
        case 1:
            m.resize(g() % m.size());
            break;
        default: {
            const std::size_t pos = g() % m.size();
            const auto val = static_cast<std::uint8_t>(g());
            Bytes ext;
            ext.reserve(m.size() + 1);
            ext.insert(ext.end(), m.begin(), m.begin() + static_cast<std::ptrdiff_t>(pos));
            ext.push_back(val);
            ext.insert(ext.end(), m.begin() + static_cast<std::ptrdiff_t>(pos), m.end());
            m = std::move(ext);
            break;
        }
        }
        const ByteSpan mp[] = {m};
        auto r = tf().inverse(mp, {}, jpg.size(), {});
        if (r) {
            EXPECT_EQ(r->size(), jpg.size());
        }
    }
}

TEST(JpegBrunsli, ArchivesStoreRepackedJpegsAndExtractThemExactly) {
    TempDir t;
    std::set<std::string> names;
    for (const auto& f : fixture_files()) {
        stdfs::create_directories(t / "in");
        stdfs::copy_file(f, t / "in" / f.filename().string().c_str());
        names.insert(f.filename().string());
    }
    engine::CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "x.pkra";
    o.profile = *config::find_builtin("Balanced");
    o.deterministic = true;
    engine::Progress pr;
    auto c = engine::create_archive(o, pr);
    ASSERT_TRUE(c) << c.error().message;
    std::set<std::string> applied;
    for (const auto& r : c->transforms) {
        EXPECT_EQ(r.method, "jpeg-brunsli") << r.item;
        if (r.applied)
            applied.insert(stdfs::path(r.item).filename().string());
    }
    EXPECT_EQ(applied, names);
    engine::ExtractOptions eo;
    eo.archive = t / "x.pkra";
    eo.destination = t / "out";
    auto x = engine::extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const auto& n : names)
        EXPECT_EQ(read_file(t / "out/in" / n.c_str()), read_file(t / "in" / n.c_str())) << n;
}
