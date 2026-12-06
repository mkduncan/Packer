// PNG scanline unfiltering (D-0058): every bit depth, color type, and
// interlace method is rebuilt exactly from parts computed here independently
// of the transform (the PNG filters and the median predictor as
// docs/format/methods.md defines them); the forward transform applies only
// with the image header and only when its estimate favors the unfiltered
// form; photographs are stored as JPEG-LS (D-0068); deflate-rebuild passes
// PNG image data on with its header, also as one of several streams;
// malformed parts fail cleanly.
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <charls/charls.h>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <random>
#include <string>
#include <tuple>

using namespace packer;
using namespace packer::testdata;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::png_unfilter();
}

struct Geometry {
    std::uint32_t width = 0, height = 0;
    std::uint8_t depth = 8, color = 2, interlace = 0;
};

int channels(std::uint8_t color) {
    return color == 2 ? 3 : color == 4 ? 2 : color == 6 ? 4 : 1;
}

struct PassSize {
    std::uint32_t w, h;
};

std::vector<PassSize> pass_sizes(const Geometry& g) {
    if (!g.interlace)
        return {{g.width, g.height}};
    const int x0[] = {0, 4, 0, 2, 0, 1, 0}, y0[] = {0, 0, 4, 0, 2, 0, 1}, dx[] = {8, 8, 4, 4, 2, 2, 1},
              dy[] = {8, 8, 8, 4, 4, 2, 2};
    std::vector<PassSize> v;
    for (int p = 0; p < 7; ++p) {
        const std::uint32_t w = g.width > std::uint32_t(x0[p]) ? (g.width - x0[p] + dx[p] - 1) / dx[p] : 0;
        const std::uint32_t h = g.height > std::uint32_t(y0[p]) ? (g.height - y0[p] + dy[p] - 1) / dy[p] : 0;
        if (w && h)
            v.push_back({w, h});
    }
    return v;
}

std::size_t row_bytes(const Geometry& g, std::uint32_t w) {
    return (std::size_t(w) * channels(g.color) * g.depth + 7) / 8;
}

Bytes ihdr(const Geometry& g) {
    Bytes b;
    be32(b, g.width);
    be32(b, g.height);
    b.insert(b.end(), {g.depth, g.color, 0, 0, g.interlace});
    return b;
}

int paeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

struct Image {
    Geometry g;
    Bytes header;   // IHDR data
    Bytes filtered; // the transform's input
    Bytes filters;  // one type per row
    Bytes pixels;   // unfiltered rows, pass after pass
};

// An image whose byte `x` of row `y` in pass `p` is pixel(p, y, x), each row
// filtered with type filter(p, y) by the PNG specification's definitions.
Image make_image(const Geometry& g, const std::function<std::uint8_t(int, std::uint32_t, std::size_t)>& pixel,
                 const std::function<int(int, std::uint32_t)>& filter) {
    Image im{g, ihdr(g), {}, {}, {}};
    const std::size_t stride = std::max<std::size_t>(1, std::size_t(channels(g.color)) * g.depth / 8);
    int p = 0;
    for (const auto& ps : pass_sizes(g)) {
        const std::size_t rb = row_bytes(g, ps.w);
        Bytes prev(rb, 0), cur(rb);
        for (std::uint32_t y = 0; y < ps.h; ++y) {
            for (std::size_t x = 0; x < rb; ++x)
                cur[x] = pixel(p, y, x);
            const int t = filter(p, y);
            im.filters.push_back(static_cast<std::uint8_t>(t));
            im.filtered.push_back(static_cast<std::uint8_t>(t));
            for (std::size_t x = 0; x < rb; ++x) {
                const int a = x >= stride ? cur[x - stride] : 0, b = prev[x],
                          c = x >= stride ? prev[x - stride] : 0;
                const int pr = t == 1 ? a : t == 2 ? b : t == 3 ? (a + b) / 2 : t == 4 ? paeth(a, b, c) : 0;
                im.filtered.push_back(static_cast<std::uint8_t>(cur[x] - pr));
            }
            im.pixels.insert(im.pixels.end(), cur.begin(), cur.end());
            prev = cur;
        }
        ++p;
    }
    return im;
}

int med(int a, int b, int c) {
    const int mx = std::max(a, b), mn = std::min(a, b);
    return c >= mx ? mn : c <= mn ? mx : a + b - c;
}

// The predictor residuals of `im` (8- or 16-bit samples, not palette): each
// sample minus the median of its left, upper, and upper-left neighbors (0
// outside the pass), then red and blue minus green.
Bytes residuals(const Image& im) {
    const Geometry& g = im.g;
    const int ch = channels(g.color), bytes = g.depth / 8;
    const unsigned mod = g.depth == 16 ? 65536 : 256;
    Bytes out;
    std::size_t at = 0;
    for (const auto& ps : pass_sizes(g)) {
        auto s = [&](std::int64_t y, std::int64_t x, int c) -> int {
            if (y < 0 || x < 0)
                return 0;
            const std::size_t i =
                at + (std::size_t(y) * ps.w + std::size_t(x)) * ch * bytes + std::size_t(c) * bytes;
            return bytes == 2 ? (im.pixels[i] << 8) | im.pixels[i + 1] : im.pixels[i];
        };
        for (std::int64_t y = 0; y < ps.h; ++y)
            for (std::int64_t x = 0; x < ps.w; ++x) {
                std::vector<int> e(ch);
                for (int c = 0; c < ch; ++c)
                    e[c] = s(y, x, c) - med(s(y, x - 1, c), s(y - 1, x, c), s(y - 1, x - 1, c));
                if (g.color == 2 || g.color == 6) {
                    e[0] -= e[1];
                    e[2] -= e[1];
                }
                for (int c = 0; c < ch; ++c) {
                    const unsigned v = static_cast<unsigned>(e[c] + int(mod) * 4) % mod;
                    if (bytes == 2)
                        out.push_back(static_cast<std::uint8_t>(v >> 8));
                    out.push_back(static_cast<std::uint8_t>(v));
                }
            }
        at += std::size_t(ps.h) * row_bytes(g, ps.w);
    }
    return out;
}

Bytes params(const Geometry& g, std::uint8_t predictor) {
    Bytes p;
    auto varint = [&](std::uint64_t v) {
        while (v >= 0x80) {
            p.push_back(static_cast<std::uint8_t>(v | 0x80));
            v >>= 7;
        }
        p.push_back(static_cast<std::uint8_t>(v));
    };
    varint(g.width);
    varint(g.height);
    p.insert(p.end(), {g.depth, g.color, g.interlace, predictor});
    return p;
}

Result<Bytes> inverse(const std::vector<Bytes>& parts, ByteSpan prm, std::uint64_t size) {
    std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, prm, size, {});
}

Result<std::optional<TransformOutput>> forward(const Image& im) {
    TransformContext ctx;
    ctx.hint = im.header;
    return tf().forward(im.filtered, ctx);
}

std::uint8_t noise(std::uint64_t k) {
    k = (k ^ 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
    return static_cast<std::uint8_t>((k ^ (k >> 29)) * 0x94D049BB133111EBull >> 56);
}

const Geometry kLayouts[] = {
    {0, 0, 1, 0, 0}, {0, 0, 2, 0, 0},  {0, 0, 4, 0, 0},  {0, 0, 8, 0, 0}, {0, 0, 16, 0, 0},
    {0, 0, 8, 2, 0}, {0, 0, 16, 2, 0}, {0, 0, 1, 3, 0},  {0, 0, 2, 3, 0}, {0, 0, 4, 3, 0},
    {0, 0, 8, 3, 0}, {0, 0, 8, 4, 0},  {0, 0, 16, 4, 0}, {0, 0, 8, 6, 0}, {0, 0, 16, 6, 0},
};

void write_file(const stdfs::path& p, ByteSpan b) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void chunk(Bytes& png, const char* type, const Bytes& data) {
    be32(png, static_cast<std::uint32_t>(data.size()));
    Bytes td(type, type + 4);
    td.insert(td.end(), data.begin(), data.end());
    png.insert(png.end(), td.begin(), td.end());
    be32(png, crc(td));
}

// A PNG file of `im` written with the pinned zlib, optionally with a
// compressed text chunk (a second zlib stream) before the image data.
Bytes png_file(const Image& im, bool text) {
    Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    chunk(png, "IHDR", im.header);
    if (text) {
        Bytes t{'C', 'o', 'm', 'm', 'e', 'n', 't', 0, 0};
        std::string words;
        for (int i = 0; i < 2000; ++i)
            words += "word" + std::to_string(i % 37) + " ";
        const Bytes z = zlib_stream(Bytes(words.begin(), words.end()), 9);
        t.insert(t.end(), z.begin(), z.end());
        chunk(png, "zTXt", t);
    }
    chunk(png, "IDAT", zlib_stream(im.filtered, 6));
    chunk(png, "IEND", {});
    return png;
}

// Identical rows of noise under filter types cycling through all five:
// unfiltered, every row repeats the first.
Image repeated_rows(const Geometry& g, std::uint64_t seed = 0) {
    return make_image(
        g,
        [seed](int p, std::uint32_t, std::size_t x) {
            return noise(seed * 1000003 + x * 8 + std::size_t(p));
        },
        [](int, std::uint32_t y) { return int(y % 5); });
}

// A smooth image with slight noise stored without filtering, as some
// encoders write: the predictor residuals are smallest.
Image smooth(const Geometry& g, std::uint64_t seed = 0) {
    return make_image(
        g,
        [seed](int, std::uint32_t y, std::size_t x) {
            return static_cast<std::uint8_t>((x / 3) * 2 + y * (1 + x % 3) / 2 +
                                             (noise(seed * 7919 + y * 100003 + x) & 3));
        },
        [](int, std::uint32_t) { return 0; });
}

// A photograph-like image: smooth rings in correlated channels with slight
// noise, rows under cycling filters; 16-bit samples hold the 8-bit ones in
// their upper byte and slight noise in the lower. (Synthetic images with
// stronger or more regular noise suit generic codecs about as well as
// JPEG-LS.)
Image photo(const Geometry& g, std::uint64_t seed = 0) {
    const int ch = channels(g.color), bytes = g.depth / 8;
    return make_image(
        g,
        [=](int, std::uint32_t y, std::size_t x) {
            const std::size_t sample = x / std::size_t(bytes), px = sample / std::size_t(ch);
            const int c = int(sample % std::size_t(ch));
            const double r = std::hypot(double(px) - 70.0 - double(seed), double(y) - 40.0);
            const double v = 0.5 + 0.4 * std::sin(r / 6.0 + c * 0.3);
            const int n = int(noise(seed * 1000003 + y * 100003 + sample) % 3) - 1;
            const int s8 = std::clamp(int(v * 255) + n, 0, 255);
            const int s = bytes == 2 ? s8 * 256 + int(noise(seed * 7 + y * 100019 + sample) % 3) : s8;
            return static_cast<std::uint8_t>(bytes == 2 && x % 2 == 0 ? s >> 8 : s);
        },
        [](int, std::uint32_t y) { return int(y % 5); });
}

// The position of the SOS marker's NEAR byte in a JPEG-LS stream (ILV
// follows it).
std::size_t near_byte(const Bytes& jls) {
    for (std::size_t i = 2; i + 5 < jls.size(); ++i)
        if (jls[i] == 0xFF && jls[i + 1] == 0xDA)
            return i + 5 + 2 * std::size_t(jls[i + 4]);
    return 0;
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-png-" + std::to_string(rd()) + std::to_string(rd()));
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

TEST(PngUnfilter, IsRegisteredAsAStableTransform) {
    const MethodEntry* e = Registry::instance().find("png-unfilter");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->transform, &tf());
    EXPECT_EQ(e->info.id, method_id::png_unfilter);
    EXPECT_EQ(e->info.id, 0x0088);
    EXPECT_EQ(e->info.version, 2);
    EXPECT_EQ(e->info.kind, MethodKind::transform);
    EXPECT_FALSE(e->info.pinned_encoder);
    EXPECT_TRUE(e->info.safe_for_untrusted);
    EXPECT_TRUE(e->info.stable_public_format);
}

TEST(PngUnfilter, EveryLayoutIsRebuiltExactlyFromIndependentParts) {
    for (Geometry g : kLayouts)
        for (int il : {0, 1})
            for (auto [w, h] : {std::pair{1u, 1u}, std::pair{13u, 7u}, std::pair{37u, 29u}}) {
                g.width = w;
                g.height = h;
                g.interlace = static_cast<std::uint8_t>(il);
                SCOPED_TRACE(std::format("{}x{} depth {} color {} interlace {}", w, h, g.depth, g.color, il));
                const Image im = make_image(
                    g,
                    [](int p, std::uint32_t y, std::size_t x) {
                        return noise(y * 977 + x * 7 + std::size_t(p));
                    },
                    [](int p, std::uint32_t y) { return int((y + std::uint32_t(p)) % 5); });
                ASSERT_EQ(im.filtered.size(), im.filters.size() + im.pixels.size());
                auto back = inverse({im.filters, im.pixels}, params(g, 0), im.filtered.size());
                ASSERT_TRUE(back) << back.error().message;
                EXPECT_EQ(*back, im.filtered);
                const bool predictable = g.depth >= 8 && g.color != 3;
                if (predictable) {
                    back = inverse({im.filters, residuals(im)}, params(g, 1), im.filtered.size());
                    ASSERT_TRUE(back) << back.error().message;
                    EXPECT_EQ(*back, im.filtered);
                } else {
                    EXPECT_FALSE(inverse({im.filters, im.pixels}, params(g, 1), im.filtered.size()));
                }
                // When the forward transform applies, its parts are the same.
                auto f = forward(im);
                ASSERT_TRUE(f) << f.error().message;
                if (!*f)
                    continue;
                const TransformOutput& o = **f;
                ASSERT_EQ(o.parts.size(), 2u);
                EXPECT_EQ(o.parts[0], im.filters);
                ASSERT_FALSE(o.params.empty());
                if (o.params.back() == 0) {
                    EXPECT_EQ(o.parts[1], im.pixels);
                } else if (o.params.back() == 1) {
                    EXPECT_EQ(o.parts[1], residuals(im));
                } else {
                    EXPECT_EQ(*inverse(o.parts, o.params, im.filtered.size()), im.filtered);
                }
                EXPECT_EQ(o.params, params(g, o.params.back()));
            }
}

TEST(PngUnfilter, AppliesOnlyWithAMatchingImageHeader) {
    const Geometry g{64, 32, 8, 6, 0};
    const Image im = repeated_rows(g);
    auto f = forward(im);
    ASSERT_TRUE(f && *f);
    // Without the header, with a damaged one, or with data of another size.
    auto plain = tf().forward(im.filtered, {});
    ASSERT_TRUE(plain);
    EXPECT_FALSE(*plain);
    TransformContext ctx;
    Bytes h = im.header;
    h[10] = 1; // compression method
    ctx.hint = h;
    EXPECT_FALSE(*tf().forward(im.filtered, ctx));
    h = im.header;
    h[9] = 5; // color type
    ctx.hint = h;
    EXPECT_FALSE(*tf().forward(im.filtered, ctx));
    ctx.hint = ByteSpan(im.header).first(12);
    EXPECT_FALSE(*tf().forward(im.filtered, ctx));
    ctx.hint = im.header;
    Bytes longer = im.filtered;
    longer.push_back(0);
    EXPECT_FALSE(*tf().forward(longer, ctx));
    Bytes bad = im.filtered;
    bad[0] = 5; // filter type
    EXPECT_FALSE(*tf().forward(bad, ctx));
}

TEST(PngUnfilter, ChoosesTheFormTheEstimateFavors) {
    // Rows repeating two rows of noise irregularly, under changing filters:
    // the raw samples. (A residual row depends on the row above as well, so
    // the residuals repeat less often than the rows.)
    {
        const Image im = make_image(
            {200, 100, 8, 6, 0},
            [](int p, std::uint32_t y, std::size_t x) {
                return noise(std::size_t(y % 3 == 0) * 1000003 + x * 8 + std::size_t(p));
            },
            [](int, std::uint32_t y) { return int(y % 5); });
        auto f = forward(im);
        ASSERT_TRUE(f && *f);
        EXPECT_EQ((*f)->params.back(), 0);
        EXPECT_NE((*f)->note.find("raw samples"), std::string::npos) << (*f)->note;
    }
    // A smooth RGB image with slight noise stored without filtering: the
    // predictor residuals.
    {
        const Image im = smooth({300, 200, 8, 2, 0});
        auto f = forward(im);
        ASSERT_TRUE(f && *f);
        EXPECT_EQ((*f)->params.back(), 1);
        EXPECT_NE((*f)->note.find("residuals"), std::string::npos) << (*f)->note;
        EXPECT_EQ((*f)->parts[1], residuals(im));
    }
    // Noise columns rising by one per row under the Up filter, which leaves
    // nothing but ones: the filtered data stays as it is.
    {
        const Image im = make_image(
            {256, 64, 8, 0, 0},
            [](int, std::uint32_t y, std::size_t x) { return static_cast<std::uint8_t>(noise(x) + y); },
            [](int, std::uint32_t y) { return y ? 2 : 0; });
        auto f = forward(im);
        ASSERT_TRUE(f);
        EXPECT_FALSE(*f);
    }
}

TEST(PngUnfilter, InverseRejectsMalformedInput) {
    const Geometry g{40, 20, 8, 2, 0};
    const Image im = repeated_rows(g);
    const std::vector<Bytes> good{im.filters, im.pixels};
    const Bytes prm = params(g, 0);
    ASSERT_TRUE(inverse(good, prm, im.filtered.size()));
    auto fails = [&](const std::vector<Bytes>& parts, ByteSpan p, std::uint64_t size) {
        auto r = inverse(parts, p, size);
        return !r && r.error().code == ErrorCode::corrupt;
    };
    EXPECT_TRUE(fails({im.filters}, prm, im.filtered.size()));
    EXPECT_TRUE(fails({im.filters, im.pixels, {}}, prm, im.filtered.size()));
    EXPECT_TRUE(fails(good, prm, im.filtered.size() + 1));
    EXPECT_TRUE(fails(good, prm, im.filtered.size() - 1));
    EXPECT_TRUE(
        fails({Bytes(im.filters.begin() + 1, im.filters.end()), im.pixels}, prm, im.filtered.size() - 1));
    {
        Bytes f = im.filters;
        f[3] = 5;
        EXPECT_TRUE(fails({f, im.pixels}, prm, im.filtered.size()));
    }
    // Parameters: truncated, trailing bytes, invalid combinations, unknown
    // predictor, the predictor on palette indices.
    EXPECT_TRUE(fails(good, ByteSpan(prm).first(prm.size() - 1), im.filtered.size()));
    {
        Bytes p = prm;
        p.push_back(0);
        EXPECT_TRUE(fails(good, p, im.filtered.size()));
    }
    for (auto [depth, color] :
         {std::pair{4, 2}, std::pair{16, 3}, std::pair{3, 0}, std::pair{8, 1}, std::pair{8, 7}}) {
        Geometry b = g;
        b.depth = static_cast<std::uint8_t>(depth);
        b.color = static_cast<std::uint8_t>(color);
        EXPECT_TRUE(fails(good, params(b, 0), im.filtered.size())) << depth << " " << color;
    }
    {
        Geometry b = g;
        b.interlace = 2;
        EXPECT_TRUE(fails(good, params(b, 0), im.filtered.size()));
        b = g;
        b.width = 0;
        EXPECT_TRUE(fails(good, params(b, 0), im.filtered.size()));
    }
    EXPECT_TRUE(fails(good, params(g, 2), im.filtered.size()));
    EXPECT_TRUE(fails(good, params(g, 3), im.filtered.size()));
    {
        const Geometry pal{40, 20, 8, 3, 0};
        const Image pi = repeated_rows(pal);
        EXPECT_TRUE(fails({pi.filters, pi.pixels}, params(pal, 1), pi.filtered.size()));
    }
    // A header too large for any input is rejected from its sizes alone.
    {
        Geometry b = g;
        b.width = 0x7FFFFFFF;
        b.height = 0x7FFFFFFF;
        b.depth = 16;
        b.color = 6;
        EXPECT_TRUE(fails(good, params(b, 1), im.filtered.size()));
    }
    // Mutations of the parts fail cleanly or rebuild the recorded size.
    std::mt19937 rng(5);
    for (int i = 0; i < 400; ++i) {
        auto p = good;
        Bytes& m = p[rng() % 2];
        m[rng() % m.size()] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
        auto r = inverse(p, params(g, static_cast<std::uint8_t>(i & 1)), im.filtered.size());
        if (r) {
            EXPECT_EQ(r->size(), im.filtered.size());
        } else {
            EXPECT_EQ(r.error().code, ErrorCode::corrupt);
        }
    }
}

TEST(PngUnfilter, EveryJpegLsLayoutIsRebuiltFromAnIndependentStream) {
    // The JPEG-LS form as docs/format/methods.md defines it, written through
    // CharLS's C++ interface: any lossless JPEG-LS stream of the recorded
    // frame, also one with its own coding parameters (an LSE segment).
    for (Geometry g : kLayouts) {
        if (g.depth < 8 || g.color == 3)
            continue;
        for (auto [w, h] : {std::pair{1u, 1u}, std::pair{13u, 7u}, std::pair{37u, 29u}}) {
            g.width = w;
            g.height = h;
            SCOPED_TRACE(std::format("{}x{} depth {} color {}", w, h, g.depth, g.color));
            const Image im = make_image(
                g, [](int, std::uint32_t y, std::size_t x) { return noise(y * 977 + x * 7); },
                [](int, std::uint32_t y) { return int(y % 5); });
            const int ch = channels(g.color), bytes = g.depth / 8;
            const std::size_t px = std::size_t(w) * h;
            const unsigned mask = bytes == 2 ? 0xFFFF : 0xFF, half = (mask + 1) / 2;
            auto sample = [&](std::size_t p, int c) -> unsigned {
                const std::size_t i = (p * ch + c) * bytes;
                return bytes == 2 ? (im.pixels[i] << 8) | im.pixels[i + 1] : im.pixels[i];
            };
            std::vector<std::uint8_t> coder(im.pixels.size());
            for (std::size_t p = 0; p < px; ++p)
                for (int c = 0; c < ch; ++c) {
                    unsigned v = sample(p, c);
                    if ((g.color == 2 || g.color == 6) && (c == 0 || c == 2))
                        v = (v - sample(p, 1) + half) & mask;
                    const std::size_t at = (ch == 2 ? std::size_t(c) * px + p : p * ch + c) * bytes;
                    coder[at] = static_cast<std::uint8_t>(v);
                    if (bytes == 2)
                        coder[at + 1] = static_cast<std::uint8_t>(v >> 8);
                }
            const charls::frame_info fi{w, h, g.depth, ch};
            const auto mode = ch >= 3 ? charls::interleave_mode::line : charls::interleave_mode::none;
            for (bool own_parameters : {false, true}) {
                charls::jpegls_encoder e;
                e.frame_info(fi).interleave_mode(mode);
                if (own_parameters)
                    e.preset_coding_parameters({int32_t(mask), 2, 5, 9, 32});
                std::vector<std::uint8_t> stream(e.estimated_destination_size());
                e.destination(stream);
                stream.resize(e.encode(coder));
                auto back = inverse({im.filters, Bytes(stream.begin(), stream.end())}, params(g, 2),
                                    im.filtered.size());
                ASSERT_TRUE(back) << back.error().message;
                EXPECT_EQ(*back, im.filtered);
            }
        }
    }
}

TEST(PngUnfilter, PhotographsAreStoredAsJpegLs) {
    for (Geometry g : {Geometry{160, 96, 8, 0, 0}, Geometry{160, 96, 8, 2, 0}, Geometry{160, 96, 8, 4, 0},
                       Geometry{160, 96, 8, 6, 0}}) {
        SCOPED_TRACE(std::format("depth {} color {}", g.depth, g.color));
        const Image im = photo(g);
        auto f = forward(im);
        ASSERT_TRUE(f && *f);
        const TransformOutput& o = **f;
        EXPECT_EQ(o.params, params(g, 2)) << o.note;
        EXPECT_NE(o.note.find("as JPEG-LS"), std::string::npos) << o.note;
        EXPECT_EQ(o.parts[0], im.filters);
        // A JPEG-LS stream: SOI, then the SOF55 frame.
        ASSERT_GT(o.parts[1].size(), 4u);
        EXPECT_EQ(o.parts[1][0], 0xFF);
        EXPECT_EQ(o.parts[1][1], 0xD8);
        EXPECT_LT(o.parts[1].size(), im.pixels.size());
        auto back = inverse(o.parts, o.params, im.filtered.size());
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, im.filtered);
        // Interlaced, the same image keeps the other forms.
        Geometry il = g;
        il.interlace = 1;
        auto fi = forward(photo(il));
        ASSERT_TRUE(fi);
        if (*fi) {
            EXPECT_NE((*fi)->params.back(), 2);
        }
    }
}

TEST(PngUnfilter, InverseRejectsMalformedJpegLs) {
    const Geometry g{120, 80, 8, 2, 0};
    const Image im = photo(g, 3);
    auto f = forward(im);
    ASSERT_TRUE(f && *f);
    ASSERT_EQ((*f)->params.back(), 2) << (*f)->note;
    const Bytes jls = (*f)->parts[1];
    const Bytes prm = params(g, 2);
    const std::uint64_t size = im.filtered.size();
    ASSERT_TRUE(inverse({im.filters, jls}, prm, size));
    auto fails = [&](const Bytes& stream, ByteSpan p, std::uint64_t n) {
        auto r = inverse({im.filters, stream}, p, n);
        return !r && r.error().code == ErrorCode::corrupt;
    };
    EXPECT_TRUE(fails({}, prm, size));
    EXPECT_TRUE(fails(Bytes(jls.begin(), jls.begin() + std::ptrdiff_t(jls.size() / 2)), prm, size));
    EXPECT_TRUE(fails(im.pixels, prm, size));
    // A frame other than the header's: four channels recorded, three coded.
    {
        Geometry b = g;
        b.color = 6;
        EXPECT_TRUE(fails(jls, params(b, 2), size + std::uint64_t(g.width) * g.height));
    }
    // Sample interleave and near-lossless coding are not the stored form.
    const std::size_t near = near_byte(jls);
    ASSERT_NE(near, 0u);
    ASSERT_EQ(jls[near], 0);
    ASSERT_EQ(jls[near + 1], 1);
    {
        Bytes s = jls;
        s[near + 1] = 2;
        EXPECT_TRUE(fails(s, prm, size));
        s = jls;
        s[near] = 1;
        EXPECT_TRUE(fails(s, prm, size));
    }
    // The JPEG-LS form only where it applies: not interlaced, not palette
    // indices or samples below 8 bits, at most 100000 pixels wide and high.
    for (auto [depth, color, interlace, width] : {std::tuple{8, 2, 1, 120u}, std::tuple{8, 3, 0, 120u},
                                                  std::tuple{4, 0, 0, 120u}, std::tuple{8, 0, 0, 100001u}}) {
        Geometry b = g;
        b.depth = static_cast<std::uint8_t>(depth);
        b.color = static_cast<std::uint8_t>(color);
        b.interlace = static_cast<std::uint8_t>(interlace);
        b.width = width;
        b.height = 1;
        auto r = inverse({Bytes{0}, jls}, params(b, 2), 1 + row_bytes(b, width));
        ASSERT_FALSE(r) << depth << " " << color << " " << interlace << " " << width;
        EXPECT_EQ(r.error().code, ErrorCode::corrupt);
        EXPECT_NE(r.error().message.find("invalid predictor"), std::string::npos) << r.error().message;
    }
    // Mutations fail cleanly or rebuild the recorded size.
    std::mt19937 rng(11);
    for (int i = 0; i < 300; ++i) {
        Bytes s = jls;
        s[rng() % s.size()] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
        auto r = inverse({im.filters, s}, prm, size);
        if (r) {
            EXPECT_EQ(r->size(), size);
        } else {
            EXPECT_EQ(r.error().code, ErrorCode::corrupt);
        }
    }
}

TEST(PngUnfilter, DeflateRebuildPassesPngImageDataWithItsHeader) {
    const Image im = repeated_rows({120, 80, 8, 6, 0});
    for (bool text : {false, true}) {
        SCOPED_TRACE(text);
        const Bytes png = png_file(im, text);
        auto f = transforms::deflate_rebuild().forward(png, {});
        ASSERT_TRUE(f && *f);
        const TransformOutput& o = **f;
        ASSERT_EQ(o.hints.size(), 1u);
        EXPECT_EQ(o.hints[0].part, 1u);
        EXPECT_EQ(o.hints[0].transform, "png-unfilter");
        EXPECT_EQ(o.hints[0].context, im.header);
        // The image data follows the text chunk's stream.
        if (text) {
            ASSERT_EQ(o.part_boundaries.size(), 2u);
            ASSERT_EQ(o.part_boundaries[1].size(), 2u);
            EXPECT_EQ(o.hints[0].offset, o.part_boundaries[1][1]);
        } else {
            EXPECT_EQ(o.hints[0].offset, 0u);
            EXPECT_EQ(o.parts[1], im.filtered);
        }
    }
}

TEST(PngUnfilter, ArchivesUnfilterPngFilesAndExtractThemExactly) {
    TempDir t;
    stdfs::create_directories(t / "in");
    // Different images: identical image data would be stored once. (Images
    // that inflate to far more than real ones, such as repeated rows, run
    // out of the decomposition budget, 64 times the file size, before
    // png-unfilter: deflate-rebuild, container-split, and png-unfilter each
    // count the image data.)
    write_file(t / "in/plain.png", png_file(smooth({160, 120, 8, 2, 0}, 1), false));
    write_file(t / "in/text.png", png_file(smooth({160, 120, 8, 2, 0}, 2), true));
    for (bool on : {true, false}) {
        SCOPED_TRACE(on);
        engine::CreateOptions o;
        o.inputs = {t / "in"};
        o.output = t / "x.pkra";
        o.profile = *config::find_builtin("Maximum");
        o.profile.transforms["png-unfilter"] = on;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        auto c = engine::create_archive(o, pr);
        ASSERT_TRUE(c) << c.error().message;
        std::size_t applied = 0;
        std::string notes;
        for (const auto& r : c->transforms) {
            if (r.method == "png-unfilter" && r.applied)
                ++applied;
            notes += r.item + " " + r.method + ": " + r.note + "\n";
        }
        EXPECT_EQ(applied, on ? 2u : 0u) << notes;
        stdfs::remove_all(t / "out");
        engine::ExtractOptions eo;
        eo.archive = t / "x.pkra";
        eo.destination = t / "out";
        auto x = engine::extract_archive(eo, pr);
        ASSERT_TRUE(x) << x.error().message;
        EXPECT_EQ(read_file(t / "out/in/plain.png"), read_file(t / "in/plain.png"));
        EXPECT_EQ(read_file(t / "out/in/text.png"), read_file(t / "in/text.png"));
    }
}
