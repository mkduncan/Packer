// PNG scanline unfiltering (D-0058). The input is a PNG's image data after
// inflation (each row a filter type byte and the filtered row); the image
// header comes from deflate-rebuild as the hint (TransformContext::hint).
// The transform undoes the five PNG filters and stores the filter types
// (part 1) and the pixels (part 2): the raw samples, the residuals of a
// median edge (LOCO-I) predictor with green subtraction, or a JPEG-LS
// stream (ISO/IEC 14495-1, CharLS), whichever the estimates prefer. When
// none is estimated smaller than the filtered data itself, it does not
// apply. The inverse rebuilds the pixels and filters every row again with
// its recorded type, which reproduces the input exactly
// (docs/format/methods.md).
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <charls/charls.h>
#include <cstdlib>
#include <format>
#include <lzma.h>
#include <memory>
#include <optional>
#include <zlib.h>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kMaxDimension = 0x7FFFFFFF; // PNG's limit for width and height
constexpr std::size_t kEstimateBands = 16;          // row bands sampled by the estimate
constexpr std::size_t kEstimateBytes = 4u << 20;    // filtered bytes the estimate samples at most
constexpr std::uint64_t kJlsMaxDimension = 100000;  // CharLS's limit for width and height

enum Predictor : std::uint8_t { raw_samples = 0, med_green = 1, jpeg_ls = 2 };

struct Header {
    std::uint64_t width = 0, height = 0;
    std::uint8_t depth = 0, color = 0, interlace = 0;
};

int channels(std::uint8_t color) {
    switch (color) {
    case 0:
        return 1;
    case 2:
        return 3;
    case 3:
        return 1;
    case 4:
        return 2;
    case 6:
        return 4;
    default:
        return 0;
    }
}

bool valid(const Header& h) {
    if (h.width == 0 || h.height == 0 || h.width > kMaxDimension || h.height > kMaxDimension ||
        h.interlace > 1)
        return false;
    switch (h.color) {
    case 0:
        return h.depth == 1 || h.depth == 2 || h.depth == 4 || h.depth == 8 || h.depth == 16;
    case 3:
        return h.depth == 1 || h.depth == 2 || h.depth == 4 || h.depth == 8;
    case 2:
    case 4:
    case 6:
        return h.depth == 8 || h.depth == 16;
    default:
        return false;
    }
}

// Whether the predictor applies: samples of 8 or 16 bits that are not
// palette indices.
bool predictable(const Header& h) {
    return h.depth >= 8 && h.color != 3;
}

// Whether the JPEG-LS form applies: the predictor's samples, without
// interlacing, within CharLS's dimensions.
bool jls_codable(const Header& h) {
    return predictable(h) && !h.interlace && h.width <= kJlsMaxDimension && h.height <= kJlsMaxDimension;
}

struct Pass {
    std::uint64_t width = 0, height = 0;
};

// The non-empty passes: the whole image, or the Adam7 sub-images.
std::vector<Pass> passes(const Header& h) {
    if (!h.interlace)
        return {{h.width, h.height}};
    static constexpr int x0[] = {0, 4, 0, 2, 0, 1, 0}, y0[] = {0, 0, 4, 0, 2, 0, 1};
    static constexpr int dx[] = {8, 8, 4, 4, 2, 2, 1}, dy[] = {8, 8, 8, 4, 4, 2, 2};
    std::vector<Pass> v;
    for (int p = 0; p < 7; ++p) {
        const std::uint64_t w = h.width > std::uint64_t(x0[p]) ? (h.width - x0[p] + dx[p] - 1) / dx[p] : 0;
        const std::uint64_t r = h.height > std::uint64_t(y0[p]) ? (h.height - y0[p] + dy[p] - 1) / dy[p] : 0;
        if (w && r)
            v.push_back({w, r});
    }
    return v;
}

struct Layout {
    std::vector<Pass> passes;
    std::size_t bits = 0;   // per pixel
    std::size_t stride = 0; // bytes between a byte and the one it is filtered against
    std::uint64_t rows = 0, pixel_bytes = 0;
    std::uint64_t row_bytes(const Pass& p) const { return (p.width * bits + 7) / 8; }
};

std::optional<Layout> layout(const Header& h) {
    if (!valid(h))
        return std::nullopt;
    Layout l;
    l.passes = passes(h);
    l.bits = static_cast<std::size_t>(channels(h.color)) * h.depth;
    l.stride = std::max<std::size_t>(1, l.bits / 8);
    for (const auto& p : l.passes) {
        const auto n = checked_mul(p.height, l.row_bytes(p));
        const auto b = n ? checked_add(l.pixel_bytes, *n) : std::nullopt;
        if (!b)
            return std::nullopt;
        l.pixel_bytes = *b;
        l.rows += p.height;
    }
    if (!checked_add(l.rows, l.pixel_bytes))
        return std::nullopt;
    return l;
}

int paeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

// The PNG filter prediction of type `t` from the left, upper, and upper-left
// bytes.
int filter_prediction(int t, int a, int b, int c) {
    switch (t) {
    case 1:
        return a;
    case 2:
        return b;
    case 3:
        return (a + b) >> 1;
    case 4:
        return paeth(a, b, c);
    default:
        return 0;
    }
}

int med(int a, int b, int c) {
    const int mx = std::max(a, b), mn = std::min(a, b);
    return c >= mx ? mn : c <= mn ? mx : a + b - c;
}

// Applies (forward) or undoes (inverse) the predictor over one pass of
// `l` stored at `pix`: forward turns samples into residuals, from the last
// row to the first so every prediction reads samples; inverse rebuilds
// samples from the first row on.
void predict(const Header& h, const Layout& l, const Pass& p, std::uint8_t* pix, bool forward) {
    const std::size_t rb = static_cast<std::size_t>(l.row_bytes(p));
    const int ch = channels(h.color);
    const bool wide = h.depth == 16;
    const bool green = h.color == 2 || h.color == 6;
    const std::size_t n = static_cast<std::size_t>(p.width) * ch; // samples per row
    const unsigned mask = wide ? 0xFFFF : 0xFF;
    auto get = [&](const std::uint8_t* row, std::size_t i) -> int {
        return wide ? (row[2 * i] << 8) | row[2 * i + 1] : row[i];
    };
    auto set = [&](std::uint8_t* row, std::size_t i, unsigned v) {
        if (wide) {
            row[2 * i] = static_cast<std::uint8_t>(v >> 8);
            row[2 * i + 1] = static_cast<std::uint8_t>(v);
        } else {
            row[i] = static_cast<std::uint8_t>(v);
        }
    };
    std::vector<int> e(n);
    auto row_at = [&](std::uint64_t y) { return pix + static_cast<std::size_t>(y) * rb; };
    for (std::uint64_t k = 0; k < p.height; ++k) {
        const std::uint64_t y = forward ? p.height - 1 - k : k;
        std::uint8_t* r = row_at(y);
        const std::uint8_t* u = y ? row_at(y - 1) : nullptr;
        if (forward) {
            for (std::size_t i = 0; i < n; ++i) {
                const int a = i >= std::size_t(ch) ? get(r, i - ch) : 0, b = u ? get(u, i) : 0,
                          c = u && i >= std::size_t(ch) ? get(u, i - ch) : 0;
                e[i] = get(r, i) - med(a, b, c);
            }
            for (std::size_t i = 0; i < n; ++i) {
                const int g = green && i % ch != 1 && i % ch != 3 ? e[i - i % ch + 1] : 0;
                set(r, i, static_cast<unsigned>(e[i] - g) & mask);
            }
        } else {
            for (std::size_t i = 0; i < n; ++i)
                e[i] = get(r, i);
            for (std::size_t i = 0; i < n; ++i) {
                const int g = green && i % ch != 1 && i % ch != 3 ? e[i - i % ch + 1] : 0;
                const int a = i >= std::size_t(ch) ? get(r, i - ch) : 0, b = u ? get(u, i) : 0,
                          c = u && i >= std::size_t(ch) ? get(u, i - ch) : 0;
                set(r, i, static_cast<unsigned>(e[i] + g + med(a, b, c)) & mask);
            }
        }
    }
}

// Converts `rows` rows of h's pixels from PNG's order (samples interleaved,
// 16-bit ones big-endian) to the JPEG-LS coder's (forward) or back: 16-bit
// samples little-endian, red and blue minus green plus half the sample
// range (modulo the range) for color types 2 and 6, and the two channels of
// color type 4 as two planes.
Bytes jls_samples(const Header& h, ByteSpan in, std::uint64_t rows, bool forward) {
    const int ch = channels(h.color);
    const bool wide = h.depth == 16, green = h.color == 2 || h.color == 6;
    const std::size_t bps = wide ? 2 : 1, px = static_cast<std::size_t>(h.width * rows);
    const unsigned mask = wide ? 0xFFFF : 0xFF, half = (mask + 1) / 2;
    auto png_at = [&](std::size_t p, int c) { return (p * ch + c) * bps; };
    auto jls_at = [&](std::size_t p, int c) { return (ch == 2 ? c * px + p : p * ch + c) * bps; };
    Bytes out(in.size());
    for (std::size_t p = 0; p < px; ++p) {
        std::array<unsigned, 4> s{};
        for (int c = 0; c < ch; ++c) {
            const std::size_t i = forward ? png_at(p, c) : jls_at(p, c);
            s[c] = !wide ? in[i] : forward ? (in[i] << 8) | in[i + 1] : in[i] | (in[i + 1] << 8);
        }
        if (green) {
            s[0] = (forward ? s[0] - s[1] + half : s[0] + s[1] - half) & mask;
            s[2] = (forward ? s[2] - s[1] + half : s[2] + s[1] - half) & mask;
        }
        for (int c = 0; c < ch; ++c) {
            const std::size_t i = forward ? jls_at(p, c) : png_at(p, c);
            if (!wide) {
                out[i] = static_cast<std::uint8_t>(s[c]);
            } else {
                out[i + (forward ? 0 : 1)] = static_cast<std::uint8_t>(s[c]);
                out[i + (forward ? 1 : 0)] = static_cast<std::uint8_t>(s[c] >> 8);
            }
        }
    }
    return out;
}

charls::interleave_mode jls_interleave(const Header& h) {
    return channels(h.color) >= 3 ? charls::interleave_mode::line : charls::interleave_mode::none;
}

// The JPEG-LS stream of `samples` (the coder's order) for `rows` rows of h:
// lossless, default coding parameters, no markers beyond the frame and its
// scans. Empty when CharLS fails.
Bytes jls_encode(const Header& h, ByteSpan samples, std::uint64_t rows) {
    const std::unique_ptr<charls_jpegls_encoder, decltype(&charls_jpegls_encoder_destroy)> e(
        charls_jpegls_encoder_create(), &charls_jpegls_encoder_destroy);
    if (!e)
        return {};
    const charls_frame_info fi{static_cast<std::uint32_t>(h.width), static_cast<std::uint32_t>(rows), h.depth,
                               channels(h.color)};
    constexpr auto ok = charls::jpegls_errc::success;
    std::size_t cap = 0, n = 0;
    if (charls_jpegls_encoder_set_frame_info(e.get(), &fi) != ok ||
        charls_jpegls_encoder_set_interleave_mode(e.get(), jls_interleave(h)) != ok ||
        charls_jpegls_encoder_get_estimated_destination_size(e.get(), &cap) != ok)
        return {};
    Bytes out(cap);
    if (charls_jpegls_encoder_set_destination_buffer(e.get(), out.data(), out.size()) != ok ||
        charls_jpegls_encoder_encode_from_buffer(e.get(), samples.data(), samples.size(), 0) != ok ||
        charls_jpegls_encoder_get_bytes_written(e.get(), &n) != ok)
        return {};
    out.resize(n);
    return out;
}

// Verifies a JPEG-LS codestream ends at its first EOI marker (FF D9) with no
// trailing bytes (CharLS stops at EOI without checking the remaining buffer).
bool jls_ends_at_eoi(ByteSpan s) {
    if (s.size() < 4 || s[0] != 0xFF || s[1] != 0xD8)
        return false;
    std::size_t pos = 2;
    while (pos + 2 <= s.size()) {
        if (s[pos] != 0xFF)
            return false;
        while (pos < s.size() && s[pos] == 0xFF)
            ++pos;
        if (pos >= s.size())
            return false;
        const std::uint8_t m = s[pos++];
        if (m == 0xD9)
            return pos == s.size();
        if (m == 0x00 || (m >= 0xD0 && m <= 0xD7) || m == 0x01)
            continue;
        if (pos + 2 > s.size())
            return false;
        const std::size_t len = (std::size_t{s[pos]} << 8) | s[pos + 1];
        if (len < 2 || len > s.size() - pos)
            return false;
        pos += len;
        if (m == 0xDA) { // SOS: scan data uses 0xFF followed by <0x80 for bit-stuffing
            while (pos < s.size()) {
                if (s[pos] != 0xFF) {
                    ++pos;
                    continue;
                }
                if (pos + 1 >= s.size())
                    return false;
                if (s[pos + 1] < 0x80) {
                    pos += 2;
                    continue;
                }
                break; // marker found
            }
        }
    }
    return false;
}

// Decodes the JPEG-LS stream of h's pixels into `size` bytes of the coder's
// samples. The frame must be the one jls_encode writes: h's dimensions,
// depth, and channels, its interleave mode, lossless, no color transform.
Result<Bytes> jls_decode(const Header& h, ByteSpan stream, std::uint64_t size) {
    auto corrupt = [](std::string what) { return make_error(ErrorCode::corrupt, "png-unfilter: " + what); };
    if (stream.empty())
        return corrupt("the JPEG-LS stream is empty");
    if (!jls_ends_at_eoi(stream))
        return corrupt("trailing data or missing EOI in JPEG-LS stream");
    const std::unique_ptr<charls_jpegls_decoder, decltype(&charls_jpegls_decoder_destroy)> d(
        charls_jpegls_decoder_create(), &charls_jpegls_decoder_destroy);
    if (!d)
        return make_error(ErrorCode::out_of_memory, "png-unfilter: no memory for the JPEG-LS decoder");
    constexpr auto ok = charls::jpegls_errc::success;
    charls_frame_info fi{};
    std::int32_t near_lossless = 0;
    charls::interleave_mode mode{};
    charls::color_transformation transform{};
    std::size_t need = 0;
    if (charls_jpegls_decoder_set_source_buffer(d.get(), stream.data(), stream.size()) != ok ||
        charls_jpegls_decoder_read_header(d.get()) != ok ||
        charls_jpegls_decoder_get_frame_info(d.get(), &fi) != ok ||
        charls_jpegls_decoder_get_near_lossless(d.get(), 0, &near_lossless) != ok ||
        charls_jpegls_decoder_get_interleave_mode(d.get(), &mode) != ok ||
        charls_jpegls_decoder_get_color_transformation(d.get(), &transform) != ok)
        return corrupt("the pixels are not a JPEG-LS stream");
    if (fi.width != h.width || fi.height != h.height || fi.bits_per_sample != h.depth ||
        fi.component_count != channels(h.color) || near_lossless != 0 || mode != jls_interleave(h) ||
        transform != charls::color_transformation::none)
        return corrupt("the JPEG-LS frame differs from the image header");
    if (charls_jpegls_decoder_get_destination_size(d.get(), 0, &need) != ok || need != size)
        return corrupt("the JPEG-LS frame differs from the image header");
    Bytes out(static_cast<std::size_t>(size));
    if (charls_jpegls_decoder_decode_to_buffer(d.get(), out.data(), out.size(), 0) != ok)
        return corrupt("the JPEG-LS stream does not decode");
    return out;
}

// LZMA2 (xz preset 0, raw: no container) size of `in`: the estimate
// JPEG-LS is weighed against.
std::uint64_t lzma_fast(ByteSpan in) {
    lzma_options_lzma opt;
    if (lzma_lzma_preset(&opt, 0))
        return ~0ull;
    const lzma_filter filters[] = {{LZMA_FILTER_LZMA2, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
    Bytes out(lzma_stream_buffer_bound(in.size()));
    std::size_t n = 0;
    if (lzma_raw_buffer_encode(filters, nullptr, in.data(), in.size(), out.data(), &n, out.size()) != LZMA_OK)
        return ~0ull;
    return n;
}

// Deflate (level 1) size of `parts` concatenated, the estimate's measure.
std::uint64_t deflated(std::initializer_list<ByteSpan> parts) {
    Bytes in;
    for (const auto& p : parts)
        in.insert(in.end(), p.begin(), p.end());
    uLongf n = compressBound(static_cast<uLong>(in.size()));
    Bytes out(n);
    if (compress2(out.data(), &n, in.data(), static_cast<uLong>(in.size()), 1) != Z_OK)
        return ~0ull;
    return n;
}

// The IHDR chunk's data: width, height, bit depth, color type, compression
// method, filter method, interlace method.
std::optional<Header> parse_header(ByteSpan ihdr) {
    if (ihdr.size() != 13 || ihdr[10] != 0 || ihdr[11] != 0)
        return std::nullopt;
    auto be32 = [&](std::size_t at) {
        return (std::uint64_t{ihdr[at]} << 24) | (std::uint64_t{ihdr[at + 1]} << 16) |
               (std::uint64_t{ihdr[at + 2]} << 8) | ihdr[at + 3];
    };
    return Header{be32(0), be32(4), ihdr[8], ihdr[9], ihdr[12]};
}

class PngUnfilter final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::png_unfilter;
            m.version = 2;
            m.kind = MethodKind::transform;
            m.key = "png-unfilter";
            m.display_name = "PNG scanline unfiltering";
            m.family = "image: PNG filters undone, optional median predictor or JPEG-LS";
            m.library = "built-in; CharLS for JPEG-LS";
            m.library_version = "2.4.5";
            m.license = "LicenseRef-Packer-First-Party";
            m.tier = Tier::core;
            m.speed_note =
                "forward: one pass over the pixels plus a deflate estimate of at most 4 MiB per form, "
                "and for photographs JPEG-LS and xz estimates and coding (tens of MB/s); inverse: one "
                "pass, or JPEG-LS decoding";
            m.memory_note = "whole image data in memory: input, filter types, and pixels";
            m.suitable_for = "PNG image data that deflate-rebuild inflated (it passes the image header)";
            m.decoder_note = "built-in, and any JPEG-LS decoder (ISO/IEC 14495-1) for the JPEG-LS form; "
                             "definitions in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = true;
            m.max_input = 256ull << 20;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() > info().max_input)
            return std::optional<TransformOutput>{};
        const auto h = parse_header(ctx.hint);
        if (!h)
            return std::optional<TransformOutput>{};
        const auto l = layout(*h);
        if (!l || l->rows + l->pixel_bytes != input.size())
            return std::optional<TransformOutput>{};
        Bytes filters, pixels(static_cast<std::size_t>(l->pixel_bytes));
        filters.reserve(static_cast<std::size_t>(l->rows));
        std::array<std::uint64_t, 5> counts{};
        std::size_t ip = 0, op = 0;
        for (const auto& p : l->passes) {
            const std::size_t rb = static_cast<std::size_t>(l->row_bytes(p)), s = l->stride;
            for (std::uint64_t y = 0; y < p.height; ++y) {
                const int t = input[ip++];
                if (t > 4)
                    return std::optional<TransformOutput>{};
                filters.push_back(static_cast<std::uint8_t>(t));
                ++counts[static_cast<std::size_t>(t)];
                if (rb == 0)
                    continue;
                std::uint8_t* cur = pixels.data() + op;
                const std::uint8_t* prev = y ? cur - rb : nullptr;
                for (std::size_t x = 0; x < rb; ++x) {
                    const int a = x >= s ? cur[x - s] : 0, b = prev ? prev[x] : 0,
                              c = prev && x >= s ? prev[x - s] : 0;
                    cur[x] = static_cast<std::uint8_t>(input[ip + x] + filter_prediction(t, a, b, c));
                }
                ip += rb;
                op += rb;
            }
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
        }
        Bytes residuals;
        if (predictable(*h)) {
            residuals = pixels;
            std::size_t at = 0;
            for (const auto& p : l->passes) {
                predict(*h, *l, p, residuals.data() + at, true);
                at += static_cast<std::size_t>(p.height * l->row_bytes(p));
            }
        }
        // Estimate each form on the same row bands of the first pass.
        const Pass& p0 = l->passes.front();
        const std::size_t rb = static_cast<std::size_t>(l->row_bytes(p0));
        const std::uint64_t want = std::max<std::uint64_t>(1, kEstimateBytes / ((rb + 1) * kEstimateBands));
        const std::uint64_t band =
            std::min<std::uint64_t>(want, (p0.height + kEstimateBands - 1) / kEstimateBands);
        std::uint64_t est_filtered = 0, est_raw = 0, est_pred = 0;
        Bytes band_filtered, band_pixels, band_residuals;
        std::uint64_t band_rows = 0;
        for (std::size_t k = 0; k < kEstimateBands; ++k) {
            const std::uint64_t y0 = p0.height * k / kEstimateBands;
            const std::uint64_t y1 = std::min(p0.height, y0 + band);
            if (y0 >= y1 || (k && y0 == p0.height * (k - 1) / kEstimateBands))
                continue;
            const auto rows = static_cast<std::size_t>(y1 - y0);
            const ByteSpan f = input.subspan(static_cast<std::size_t>(y0) * (rb + 1), rows * (rb + 1));
            const ByteSpan t = ByteSpan(filters).subspan(static_cast<std::size_t>(y0), rows);
            est_filtered += deflated({f});
            est_raw += deflated({t, ByteSpan(pixels).subspan(static_cast<std::size_t>(y0) * rb, rows * rb)});
            if (!residuals.empty())
                est_pred +=
                    deflated({t, ByteSpan(residuals).subspan(static_cast<std::size_t>(y0) * rb, rows * rb)});
            if (jls_codable(*h)) {
                const auto at = static_cast<std::ptrdiff_t>(y0 * rb),
                           n = static_cast<std::ptrdiff_t>(rows * rb);
                band_filtered.insert(band_filtered.end(), f.begin(), f.end());
                band_pixels.insert(band_pixels.end(), pixels.begin() + at, pixels.begin() + at + n);
                band_residuals.insert(band_residuals.end(), residuals.begin() + at,
                                      residuals.begin() + at + n);
                band_rows += rows;
            }
        }
        const bool use_pred = !residuals.empty() && est_pred < est_raw;
        const std::uint64_t best = use_pred ? est_pred : est_raw;
        // JPEG-LS is weighed against xz on the same rows: it is chosen when its
        // stream is smaller than 4/5 of the smallest xz estimate. Deflate's
        // estimates do not tell photographs, where JPEG-LS is smaller, from
        // synthetic images, where it can be several times larger (D-0068);
        // they only spare the xz estimates when JPEG-LS cannot pass.
        std::uint64_t est_jls = 0, est_xz = 0;
        Bytes jls;
        if (band_rows) {
            est_jls = jls_encode(*h, jls_samples(*h, band_pixels, band_rows, true), band_rows).size();
            if (est_jls && 5 * est_jls < 4 * std::min(best, est_filtered)) {
                est_xz =
                    std::min({lzma_fast(band_filtered), lzma_fast(band_pixels), lzma_fast(band_residuals)});
                if (5 * est_jls < 4 * est_xz)
                    jls = jls_encode(*h, jls_samples(*h, pixels, h->height, true), h->height);
            }
            // A stream that does not decode to the pixels again is not used.
            if (!jls.empty()) {
                auto back = jls_decode(*h, jls, pixels.size());
                if (!back || jls_samples(*h, *back, h->height, false) != pixels)
                    jls.clear();
            }
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
        }
        const bool use_jls = !jls.empty();
        if (!use_jls && best >= est_filtered)
            return std::optional<TransformOutput>{};
        Writer w;
        w.varint(h->width);
        w.varint(h->height);
        w.u8(h->depth);
        w.u8(h->color);
        w.u8(h->interlace);
        w.u8(use_jls ? jpeg_ls : use_pred ? med_green : raw_samples);
        TransformOutput out;
        out.params = w.take();
        out.note = std::format(
            "PNG {}x{}, color type {}, {}-bit{}: {} rows unfiltered (filter types 0-4: {}/{}/{}/{}/{}); "
            "pixels stored {} (deflate estimate: filtered {}, raw {}, predicted {}; JPEG-LS {}, xz {})",
            h->width, h->height, h->color, h->depth, h->interlace ? ", Adam7" : "", l->rows, counts[0],
            counts[1], counts[2], counts[3], counts[4],
            use_jls    ? std::format("as JPEG-LS ({} bytes)", jls.size())
            : use_pred ? std::string("as median-predictor residuals")
                       : std::string("as raw samples"),
            est_filtered, est_raw, residuals.empty() ? std::string("-") : std::to_string(est_pred),
            est_jls ? std::to_string(est_jls) : std::string("-"),
            est_xz ? std::to_string(est_xz) : std::string("-"));
        out.parts.push_back(std::move(filters));
        out.parts.push_back(use_jls ? std::move(jls) : use_pred ? std::move(residuals) : std::move(pixels));
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](std::string what) {
            return make_error(ErrorCode::corrupt, "png-unfilter: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        Reader r(params, "png-unfilter parameters");
        Header h;
        PACKER_TRY_ASSIGN(h.width, r.varint());
        PACKER_TRY_ASSIGN(h.height, r.varint());
        PACKER_TRY_ASSIGN(h.depth, r.u8());
        PACKER_TRY_ASSIGN(h.color, r.u8());
        PACKER_TRY_ASSIGN(h.interlace, r.u8());
        PACKER_TRY_ASSIGN(const std::uint8_t pred, r.u8());
        PACKER_TRY_STATUS(r.expect_end());
        const auto l = layout(h);
        if (!l)
            return corrupt("invalid image header");
        const std::uint16_t ver = ctx.method_version == 0 ? 2 : ctx.method_version;
        if (pred == jpeg_ls && ver < 2)
            return corrupt("JPEG-LS predictor requires png-unfilter version 2");
        if (pred > jpeg_ls || (pred == med_green && !predictable(h)) || (pred == jpeg_ls && !jls_codable(h)))
            return corrupt("invalid predictor");
        if (parts[0].size() != l->rows || (pred != jpeg_ls && parts[1].size() != l->pixel_bytes) ||
            l->rows + l->pixel_bytes != expected_size)
            return corrupt("part sizes differ from the image header");
        Bytes pixels;
        if (pred == jpeg_ls) {
            PACKER_TRY_ASSIGN(const Bytes samples, jls_decode(h, parts[1], l->pixel_bytes));
            pixels = jls_samples(h, samples, h.height, false);
        } else {
            pixels.assign(parts[1].begin(), parts[1].end());
        }
        Bytes out(static_cast<std::size_t>(expected_size));
        std::size_t ip = 0, op = 0, fp = 0;
        for (const auto& p : l->passes) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            if (pred == med_green)
                predict(h, *l, p, pixels.data() + ip, false);
            const std::size_t rb = static_cast<std::size_t>(l->row_bytes(p)), s = l->stride;
            for (std::uint64_t y = 0; y < p.height; ++y) {
                const int t = parts[0][fp++];
                if (t > 4)
                    return corrupt("invalid filter type");
                out[op++] = static_cast<std::uint8_t>(t);
                const std::uint8_t* cur = pixels.data() + ip;
                const std::uint8_t* prev = y ? cur - rb : nullptr;
                for (std::size_t x = 0; x < rb; ++x) {
                    const int a = x >= s ? cur[x - s] : 0, b = prev ? prev[x] : 0,
                              c = prev && x >= s ? prev[x - s] : 0;
                    out[op + x] = static_cast<std::uint8_t>(cur[x] - filter_prediction(t, a, b, c));
                }
                ip += rb;
                op += rb;
            }
        }
        return out;
    }
};

} // namespace

const StreamTransform& png_unfilter() {
    static const PngUnfilter t;
    return t;
}

} // namespace packer::transforms
