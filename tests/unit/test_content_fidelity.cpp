// Fidelity "content" (D-0069): a PNG file whose zlib stream deflate-rebuild
// cannot reproduce is stored as a re-encoding with identical image data,
// recorded with the original's size and digest, when that is estimated
// smaller than the file as it is; every other file keeps its bytes.
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "engine/bench.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "transforms/transforms.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <string>
#include <zlib.h>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const stdfs::path& p, ByteSpan b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ =
            stdfs::temp_directory_path() / ("packer-fidelity-" + std::to_string(rd()) + std::to_string(rd()));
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

void put_be32(Bytes& b, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8)
        b.push_back(static_cast<std::uint8_t>(v >> s));
}

void chunk(Bytes& png, const char* type, ByteSpan data) {
    put_be32(png, static_cast<std::uint32_t>(data.size()));
    const std::size_t at = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    put_be32(png, static_cast<std::uint32_t>(crc32(0, png.data() + at, static_cast<uInt>(data.size() + 4))));
}

// Filtered image data of a w x h 8-bit RGB image: smooth rings with slight
// noise (filter Sub), or noise (filter None).
Bytes image_data(std::uint32_t w, std::uint32_t h, bool rings) {
    std::mt19937 g(5);
    Bytes out;
    for (std::uint32_t y = 0; y < h; ++y) {
        Bytes row(w * 3);
        for (std::uint32_t i = 0; i < w * 3; ++i) {
            const double r = std::hypot(double(i / 3) - w / 2.0, double(y) - h / 3.0);
            row[i] = rings
                         ? static_cast<std::uint8_t>(128 + 90 * std::sin(r / 9 + (i % 3)) + int(g() % 3) - 1)
                         : static_cast<std::uint8_t>(g());
        }
        out.push_back(rings ? 1 : 0);
        for (std::uint32_t i = 0; i < w * 3; ++i)
            out.push_back(static_cast<std::uint8_t>(rings && i >= 3 ? row[i] - row[i - 3] : row[i]));
    }
    return out;
}

Bytes zlib_stream(ByteSpan data, bool rebuild_reproduces) {
    if (rebuild_reproduces) {
        uLongf n = compressBound(static_cast<uLong>(data.size()));
        Bytes out(n);
        EXPECT_EQ(compress2(out.data(), &n, data.data(), static_cast<uLong>(data.size()), 6), Z_OK);
        out.resize(n);
        return out;
    }
    // Mid-stream Z_SYNC_FLUSH produces valid RFC 1950 zlib that single-shot
    // zlib, libdeflate, and Zopfli do not reproduce bit-exactly.
    z_stream zs{};
    EXPECT_EQ(deflateInit(&zs, 6), Z_OK);
    Bytes out(compressBound(static_cast<uLong>(data.size())) + 64);
    const std::size_t half = data.size() / 2;
    zs.next_in = const_cast<Bytef*>(data.data());
    zs.avail_in = static_cast<uInt>(half);
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    EXPECT_EQ(deflate(&zs, Z_SYNC_FLUSH), Z_OK);
    zs.next_in = const_cast<Bytef*>(data.data() + half);
    zs.avail_in = static_cast<uInt>(data.size() - half);
    EXPECT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

Bytes png_file(std::uint32_t w, std::uint32_t h, bool rings, bool zlib_reproduces) {
    Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    Bytes ihdr;
    put_be32(ihdr, w);
    put_be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk(png, "IHDR", ihdr);
    const Bytes z = zlib_stream(image_data(w, h, rings), zlib_reproduces);
    for (std::size_t at = 0; at < z.size(); at += 8192)
        chunk(png, "IDAT", ByteSpan(z).subspan(at, std::min<std::size_t>(8192, z.size() - at)));
    chunk(png, "IEND", {});
    return png;
}

Result<engine::CreateReport> create(const config::Profile& p, const stdfs::path& in, const stdfs::path& out) {
    engine::CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = p;
    o.deterministic = true;
    engine::Progress pr;
    return engine::create_archive(o, pr);
}

const archive::Entry* entry(const archive::Index& x, std::string_view name) {
    for (const auto& e : x.entries)
        if (e.name == name)
            return &e;
    return nullptr;
}

void extract(const stdfs::path& archive, const stdfs::path& to) {
    stdfs::remove_all(to);
    engine::ExtractOptions eo;
    eo.archive = archive;
    eo.destination = to;
    engine::Progress pr;
    auto x = engine::extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
}

} // namespace

// Without the guard every PNG file a transform applies to after re-encoding
// is re-encoded; with fidelity "bytes" none is.
TEST(ContentFidelity, PngFilesZlibCannotReproduceAreReencoded) {
    TempDir t;
    const Bytes foreign = png_file(96, 64, true, false);
    const Bytes native = png_file(96, 64, true, true);
    Bytes malformed = foreign;
    malformed.push_back(0); // a byte after IEND
    write_file(t / "in/foreign.png", foreign);
    write_file(t / "in/native.png", native);
    write_file(t / "in/malformed.png", malformed);
    config::Profile p = *config::find_builtin("Balanced");
    EXPECT_EQ(p.optimization.fidelity, config::Fidelity::bytes);
    p.optimization.transform_guard = false;
    config::Profile content = p;
    content.optimization.fidelity = config::Fidelity::content;
    auto rb = create(p, t / "in", t / "bytes.pkra");
    auto rc = create(content, t / "in", t / "content.pkra");
    ASSERT_TRUE(rb) << rb.error().message;
    ASSERT_TRUE(rc) << rc.error().message;
    EXPECT_EQ(rc->input_bytes, foreign.size() + native.size() + malformed.size());
    EXPECT_EQ(rb->input_bytes, rc->input_bytes);

    const auto canonical = transforms::png_reencode(foreign, 1u << 30);
    ASSERT_TRUE(canonical);
    auto r = archive::ArchiveReader::open(t / "content.pkra");
    ASSERT_TRUE(r) << r.error().message;
    const archive::Entry* f = entry(r->index(), "foreign.png");
    ASSERT_TRUE(f);
    ASSERT_TRUE(f->meta.content_origin);
    EXPECT_EQ(f->meta.content_origin->kind, 1u);
    EXPECT_EQ(f->meta.content_origin->size, foreign.size());
    EXPECT_EQ(f->meta.content_origin->digest, Blake3::hash(foreign));
    EXPECT_EQ(f->size, canonical->size());
    EXPECT_EQ(f->digest, Blake3::hash(*canonical));
    for (const char* name : {"native.png", "malformed.png"}) {
        const archive::Entry* e = entry(r->index(), name);
        ASSERT_TRUE(e);
        EXPECT_FALSE(e->meta.content_origin) << name;
    }
    bool noted = false;
    for (const auto& rec : rc->transforms)
        noted = noted || (rec.applied &&
                          rec.note.starts_with(std::format("re-encoded ({} -> {} bytes, fidelity content): ",
                                                           foreign.size(), canonical->size())));
    EXPECT_TRUE(noted);

    extract(t / "content.pkra", t / "out");
    EXPECT_EQ(read_file(t / "out/in/foreign.png"), *canonical);
    EXPECT_EQ(read_file(t / "out/in/native.png"), native);
    EXPECT_EQ(read_file(t / "out/in/malformed.png"), malformed);

    auto rbytes = archive::ArchiveReader::open(t / "bytes.pkra");
    ASSERT_TRUE(rbytes) << rbytes.error().message;
    for (const auto& e : rbytes->index().entries)
        EXPECT_FALSE(e.meta.content_origin) << e.name;
    extract(t / "bytes.pkra", t / "out");
    EXPECT_EQ(read_file(t / "out/in/foreign.png"), foreign);
}

// With the guard, a re-encoding is kept only when its parts are estimated
// smaller than the original stored as it is: noise is not re-encoded.
TEST(ContentFidelity, AReencodingIsKeptOnlyWhenSmallerThanTheOriginal) {
    TempDir t;
    const Bytes noise = png_file(128, 96, false, false);
    const Bytes rings = png_file(256, 192, true, false);
    write_file(t / "in/noise.png", noise);
    write_file(t / "in/rings.png", rings);
    config::Profile p = *config::find_builtin("Balanced");
    p.optimization.fidelity = config::Fidelity::content;
    auto rc = create(p, t / "in", t / "content.pkra");
    ASSERT_TRUE(rc) << rc.error().message;
    auto r = archive::ArchiveReader::open(t / "content.pkra");
    ASSERT_TRUE(r) << r.error().message;
    const archive::Entry* n = entry(r->index(), "noise.png");
    const archive::Entry* g = entry(r->index(), "rings.png");
    ASSERT_TRUE(n && g);
    EXPECT_FALSE(n->meta.content_origin);
    EXPECT_TRUE(g->meta.content_origin);
    bool noise_noted = false;
    for (const auto& rec : rc->transforms)
        noise_noted = noise_noted || (rec.item.ends_with("noise.png") && !rec.applied &&
                                      rec.note.starts_with("re-encoded ("));
    EXPECT_TRUE(noise_noted);
    extract(t / "content.pkra", t / "out");
    EXPECT_EQ(read_file(t / "out/in/noise.png"), noise);
    EXPECT_EQ(read_file(t / "out/in/rings.png"), *transforms::png_reencode(rings, 1u << 30));
}

// The benchmark's round-trip comparison accepts a PNG file restored as its
// re-encoding and counts it; any other difference is still a failure.
TEST(ContentFidelity, BenchmarkComparisonCountsReencodings) {
    TempDir t;
    const Bytes foreign = png_file(64, 48, true, false);
    write_file(t / "in/a.png", foreign);
    write_file(t / "out/in/a.png", *transforms::png_reencode(foreign, 1u << 30));
    const stdfs::path inputs[] = {t / "in"};
    auto c = engine::compare_extraction(inputs, t / "out", 1);
    EXPECT_TRUE(c.problem.empty()) << c.problem;
    EXPECT_EQ(c.reencoded, 1u);
    Bytes other = foreign;
    other.back() ^= 1;
    write_file(t / "out/in/a.png", other);
    c = engine::compare_extraction(inputs, t / "out", 1);
    EXPECT_FALSE(c.problem.empty());
    EXPECT_EQ(c.reencoded, 0u);
}
