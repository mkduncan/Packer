// Content fidelity for PNG files (D-0069): png_reencode keeps every chunk but
// the image data, whose inflated bytes stay identical, writes it as zlib's
// own compress2 at level 6 does, and leaves malformed files alone.
#include "transforms/transforms.hpp"

#include <cstring>
#include <gtest/gtest.h>
#include <libdeflate.h>
#include <string>
#include <utility>
#include <vector>
#include <zlib.h>

using namespace packer;

namespace {

void put_be32(Bytes& b, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8)
        b.push_back(static_cast<std::uint8_t>(v >> s));
}

std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

void chunk(Bytes& png, const std::string& type, ByteSpan data) {
    put_be32(png, static_cast<std::uint32_t>(data.size()));
    const std::size_t at = png.size();
    png.insert(png.end(), type.begin(), type.end());
    png.insert(png.end(), data.begin(), data.end());
    put_be32(png, static_cast<std::uint32_t>(crc32(0, png.data() + at, static_cast<uInt>(data.size() + 4))));
}

// Filtered image data of a w x h 8-bit RGB image.
Bytes image_data(std::uint32_t w, std::uint32_t h) {
    Bytes out;
    std::uint32_t x = 12345;
    for (std::uint32_t y = 0; y < h; ++y) {
        out.push_back(static_cast<std::uint8_t>(y % 5));
        for (std::uint32_t i = 0; i < w * 3; ++i) {
            x = x * 1103515245u + 12345u;
            out.push_back(static_cast<std::uint8_t>((i + y * 3) ^ (x >> 29)));
        }
    }
    return out;
}

// A zlib stream zlib does not reproduce.
Bytes libdeflate_zlib(ByteSpan data) {
    libdeflate_compressor* c = libdeflate_alloc_compressor(12);
    Bytes out(libdeflate_zlib_compress_bound(c, data.size()));
    out.resize(libdeflate_zlib_compress(c, data.data(), data.size(), out.data(), out.size()));
    libdeflate_free_compressor(c);
    return out;
}

// A multi-block flushed zlib stream that single-shot encoders do not reproduce.
Bytes flushed_zlib(ByteSpan data) {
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

Bytes zlib_level(ByteSpan data, int level) {
    uLongf n = compressBound(static_cast<uLong>(data.size()));
    Bytes out(n);
    EXPECT_EQ(compress2(out.data(), &n, data.data(), static_cast<uLong>(data.size()), level), Z_OK);
    out.resize(n);
    return out;
}

using Chunks = std::vector<std::pair<std::string, Bytes>>;

const Bytes kIhdr{0, 0, 0, 64, 0, 0, 0, 48, 8, 2, 0, 0, 0};

Bytes png_of(const Chunks& chunks) {
    Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    for (const auto& [type, data] : chunks)
        chunk(png, type, data);
    return png;
}

// IHDR, a text chunk, the zlib stream in IDAT chunks of `piece` bytes, a
// text chunk, IEND.
Chunks layout(ByteSpan z, std::size_t piece) {
    Chunks c{{"IHDR", kIhdr}, {"tEXt", Bytes{'a', 0, 'b'}}};
    for (std::size_t at = 0; at < z.size(); at += piece)
        c.emplace_back("IDAT", Bytes(z.begin() + at, z.begin() + std::min(z.size(), at + piece)));
    c.emplace_back("tEXt", Bytes{'c', 0, 'd'});
    c.emplace_back("IEND", Bytes{});
    return c;
}

Chunks chunks_of(const Bytes& png) {
    Chunks c;
    for (std::size_t pos = 8; pos + 12 <= png.size();) {
        const std::uint32_t len = be32(png.data() + pos);
        c.emplace_back(std::string(png.begin() + pos + 4, png.begin() + pos + 8),
                       Bytes(png.begin() + pos + 8, png.begin() + pos + 8 + len));
        pos += 12 + len;
    }
    return c;
}

Bytes inflated(ByteSpan z, std::size_t size) {
    Bytes out(size + 1);
    uLongf n = static_cast<uLongf>(out.size());
    EXPECT_EQ(uncompress(out.data(), &n, z.data(), static_cast<uLong>(z.size())), Z_OK);
    out.resize(n);
    return out;
}

constexpr std::uint64_t kMax = 1u << 30;

} // namespace

TEST(PngReencode, ImageDataIsDeflatedAgainAndEveryOtherChunkKept) {
    const Bytes image = image_data(64, 48);
    const Bytes png = png_of(layout(libdeflate_zlib(image), 100));
    const auto out = transforms::png_reencode(png, kMax);
    ASSERT_TRUE(out);
    const Chunks before = chunks_of(png), after = chunks_of(*out);
    ASSERT_EQ(after.size(), 5u);
    const char* types[] = {"IHDR", "tEXt", "IDAT", "tEXt", "IEND"};
    for (std::size_t i = 0; i < 5; ++i)
        EXPECT_EQ(after[i].first, types[i]);
    EXPECT_EQ(after[0], before[0]);
    EXPECT_EQ(after[1], before[1]);
    EXPECT_EQ(after[3], before[before.size() - 2]);
    EXPECT_EQ(after[2].second, zlib_level(image, 6)); // as compress2 writes it
    EXPECT_EQ(inflated(after[2].second, image.size()), image);
    EXPECT_EQ(png_of(after), *out); // every CRC valid
}

TEST(PngReencode, DeflateRebuildReproducesTheResult) {
    // deflate-rebuild v2 already reproduces single-shot libdeflate PNGs directly;
    // mid-stream Z_SYNC_FLUSH PNGs still require content-fidelity re-encoding.
    const Bytes ld_png = png_of(layout(libdeflate_zlib(image_data(64, 48)), 1000));
    auto ld_rebuilt = transforms::deflate_rebuild().forward(ld_png, {});
    ASSERT_TRUE(ld_rebuilt);
    EXPECT_TRUE(*ld_rebuilt);

    const Bytes png = png_of(layout(flushed_zlib(image_data(64, 48)), 1000));
    const auto out = transforms::png_reencode(png, kMax);
    ASSERT_TRUE(out);
    auto before = transforms::deflate_rebuild().forward(png, {});
    ASSERT_TRUE(before);
    EXPECT_FALSE(*before);
    auto after = transforms::deflate_rebuild().forward(*out, {});
    ASSERT_TRUE(after);
    EXPECT_TRUE(*after);
}

TEST(PngReencode, FilesAlreadyInThatFormOrMalformedAreLeftAlone) {
    const Bytes image = image_data(64, 48);
    const Bytes z = libdeflate_zlib(image);
    const Chunks good = layout(z, 300);
    const auto canonical = transforms::png_reencode(png_of(good), kMax);
    ASSERT_TRUE(canonical);
    EXPECT_FALSE(transforms::png_reencode(*canonical, kMax));
    EXPECT_FALSE(transforms::png_reencode(png_of(layout(zlib_level(image, 6), 1u << 20)), kMax));

    auto fails = [&](Bytes png, const char* what) {
        EXPECT_FALSE(transforms::png_reencode(png, kMax)) << what;
    };
    fails(Bytes(z.begin(), z.end()), "not a PNG file");
    Bytes bad_crc = png_of(good);
    bad_crc[8 + 25 + 9] ^= 1; // a byte of the first text chunk
    fails(bad_crc, "CRC");
    Chunks split = good;
    split.insert(split.begin() + 3, {"tEXt", Bytes{'e', 0, 'f'}});
    fails(png_of(split), "two runs of IDAT chunks");
    Chunks no_end = good;
    no_end.pop_back();
    fails(png_of(no_end), "no IEND");
    Bytes trailing = png_of(good);
    trailing.push_back(0);
    fails(trailing, "bytes after IEND");
    Chunks ihdr_late = good;
    std::swap(ihdr_late[0], ihdr_late[1]);
    fails(png_of(ihdr_late), "IHDR not first");
    fails(png_of(layout(ByteSpan(z).first(z.size() - 4), 300)), "truncated zlib stream");
    Bytes longer = z;
    longer.push_back(0);
    fails(png_of(layout(longer, 300)), "bytes after the zlib stream");
    Bytes raw = z;
    raw[0] = 0x0F; // not DEFLATE
    fails(png_of(layout(raw, 300)), "compression method");

    // A preset dictionary.
    z_stream s{};
    ASSERT_EQ(deflateInit(&s, 9), Z_OK);
    const Bytes dict{'d', 'i', 'c', 't'};
    ASSERT_EQ(deflateSetDictionary(&s, dict.data(), static_cast<uInt>(dict.size())), Z_OK);
    Bytes zd(deflateBound(&s, static_cast<uLong>(image.size())));
    s.next_in = const_cast<Bytef*>(image.data());
    s.avail_in = static_cast<uInt>(image.size());
    s.next_out = zd.data();
    s.avail_out = static_cast<uInt>(zd.size());
    ASSERT_EQ(deflate(&s, Z_FINISH), Z_STREAM_END);
    zd.resize(s.total_out);
    deflateEnd(&s);
    fails(png_of(layout(zd, 300)), "preset dictionary");

    // The inflated size is bounded.
    EXPECT_FALSE(transforms::png_reencode(png_of(good), image.size() - 1));
    EXPECT_TRUE(transforms::png_reencode(png_of(good), image.size()));
}

TEST(PngReencode, AnimationFramesAreKeptAsTheyAre) {
    const Bytes image = image_data(64, 48);
    Chunks c = layout(libdeflate_zlib(image), 500);
    c.insert(c.begin() + 1, {"acTL", Bytes{0, 0, 0, 2, 0, 0, 0, 0}});
    const Bytes frame = libdeflate_zlib(image_data(64, 48));
    Bytes fdat{0, 0, 0, 2};
    fdat.insert(fdat.end(), frame.begin(), frame.end());
    c.insert(c.end() - 1, {"fdAT", fdat});
    const auto out = transforms::png_reencode(png_of(c), kMax);
    ASSERT_TRUE(out);
    const Chunks after = chunks_of(*out);
    ASSERT_GE(after.size(), 3u);
    EXPECT_EQ(after[1], c[1]);
    EXPECT_EQ(after[after.size() - 2], c[c.size() - 2]); // the frame's own zlib stream is not touched
}
