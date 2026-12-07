// Lossless spatial decorrelation and pixel coding for uncompressed raster
// images (BMP, TGA, Netpbm binary PGM P5 / PPM P6) and hinted raw pixel streams
// from webp-rebuild / jxl-rebuild. Separates the non-pixel skeleton (headers,
// palettes, per-row alignment padding, and footers) into part 0 and stores the
// pixel grid in part 1 as:
//   1: per-row 2D MED (LOCO-I) residuals with reversible green subtraction
//   2: lossless JPEG-LS stream (ISO/IEC 14495-1 via CharLS)
//   3: lossless WebP VP8L stream (RFC 9649 via libwebp, exact=1; v2+)
//   4: lossless 8-bit JPEG XL Modular stream (ISO/IEC 18181 via libjxl; v2+)
//   5: lossless 16-bit LE JPEG XL Modular stream (ISO/IEC 18181 via libjxl; v2+)
// Stores public formats and binds no encoder version.
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/pixel_codecs.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <charls/charls.h>
#include <cstdlib>
#include <cstring>
#include <format>
#include <lzma.h>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>
#include <zlib.h>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kMaxDimension = 65536;
constexpr std::uint64_t kMinPixelBytes = 512;
constexpr std::size_t kEstimateBands = 16;
constexpr std::size_t kEstimateBytes = 4u << 20;
constexpr std::uint64_t kMaxCoderBytes = 32ull << 20;

enum RasterPredictor : std::uint8_t {
    pred_med_green = 1,
    pred_jpeg_ls = 2,
    pred_webp_lossless = 3,
    pred_jxl_lossless = 4,
    pred_jxl_lossless_16le = 5,
    pred_jxl_lossless_16be = 6,
};

struct RasterLayout {
    std::string_view kind;
    std::uint64_t data_offset = 0;
    std::uint64_t width = 0;
    std::uint64_t height = 0;
    std::uint8_t channels = 0; // 1..4
    std::uint8_t depth = 8;    // 8 or 16
    std::uint8_t row_pad = 0;  // 0..3 bytes of row stride padding after width * channels * (depth/8)
    bool hinted = false;
    bool big_endian = false;
};

std::uint16_t le16(ByteSpan b, std::size_t o) {
    return static_cast<std::uint16_t>(std::uint16_t{b[o]} | (std::uint16_t{b[o + 1]} << 8));
}

std::uint32_t le32(ByteSpan b, std::size_t o) {
    return std::uint32_t{b[o]} | (std::uint32_t{b[o + 1]} << 8) | (std::uint32_t{b[o + 2]} << 16) |
           (std::uint32_t{b[o + 3]} << 24);
}

std::optional<RasterLayout> parse_bmp(ByteSpan in) {
    if (in.size() < 54 || in[0] != 'B' || in[1] != 'M')
        return std::nullopt;
    const std::uint32_t off_bits = le32(in, 10);
    const std::uint32_t dib = le32(in, 14);
    if (dib != 40 && dib != 52 && dib != 56 && dib != 108 && dib != 124)
        return std::nullopt;
    if (14ull + dib > in.size() || off_bits < 14ull + dib || off_bits > in.size())
        return std::nullopt;
    const auto w_signed = static_cast<std::int32_t>(le32(in, 18));
    const auto h_signed = static_cast<std::int32_t>(le32(in, 22));
    if (w_signed <= 0 || h_signed == 0 || h_signed == (-2147483647 - 1))
        return std::nullopt;
    const auto width = static_cast<std::uint64_t>(w_signed);
    const auto height = static_cast<std::uint64_t>(h_signed < 0 ? -h_signed : h_signed);
    if (width > kMaxDimension || height > kMaxDimension)
        return std::nullopt;
    const std::uint16_t planes = le16(in, 26);
    const std::uint16_t bpp = le16(in, 28);
    const std::uint32_t comp = le32(in, 30);
    if (planes != 1 || (bpp != 8 && bpp != 24 && bpp != 32))
        return std::nullopt;
    if (comp != 0 && !(comp == 3 && bpp == 32))
        return std::nullopt;

    const auto channels = static_cast<std::uint8_t>(bpp / 8u);
    const std::uint64_t row_bytes = width * channels;
    const auto row_pad = static_cast<std::uint8_t>((4u - (row_bytes & 3u)) & 3u);
    const std::uint64_t stride = row_bytes + row_pad;
    const auto span = checked_mul(stride, height);
    if (!span || *span > in.size() - off_bits)
        return std::nullopt;
    return RasterLayout{"BMP", off_bits, width, height, channels, 8, row_pad, false};
}

std::optional<RasterLayout> parse_pnm(ByteSpan in) {
    if (in.size() < 11 || in[0] != 'P' || (in[1] != '5' && in[1] != '6'))
        return std::nullopt;
    const std::uint8_t channels = in[1] == '5' ? 1 : 3;
    auto is_ws = [](std::uint8_t c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    if (!is_ws(in[2]))
        return std::nullopt;
    std::size_t pos = 2;
    auto next_uint = [&](std::uint64_t& val) -> bool {
        while (pos < in.size()) {
            if (is_ws(in[pos])) {
                ++pos;
            } else if (in[pos] == '#') {
                while (pos < in.size() && in[pos] != '\n')
                    ++pos;
            } else {
                break;
            }
        }
        if (pos >= in.size() || in[pos] < '0' || in[pos] > '9')
            return false;
        val = 0;
        while (pos < in.size() && in[pos] >= '0' && in[pos] <= '9') {
            if (val > kMaxDimension)
                return false;
            val = val * 10 + (in[pos] - '0');
            ++pos;
        }
        return true;
    };
    std::uint64_t width = 0, height = 0, maxval = 0;
    if (!next_uint(width) || !next_uint(height) || !next_uint(maxval))
        return std::nullopt;
    if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension ||
        (maxval != 255 && maxval != 65535))
        return std::nullopt;
    if (pos >= in.size() || !is_ws(in[pos]))
        return std::nullopt;
    ++pos; // single whitespace delimiter before binary raster
    const std::uint8_t depth = maxval == 65535 ? 16 : 8;
    const auto pix_bytes = checked_mul(width * channels * (depth / 8u), height);
    if (!pix_bytes || *pix_bytes > in.size() - pos)
        return std::nullopt;
    if (in.size() - pos - *pix_bytes > 16)
        return std::nullopt;
    return RasterLayout{
        channels == 1 ? "PGM" : "PPM", pos, width, height, channels, depth, 0, false, maxval == 65535};
}

std::optional<RasterLayout> parse_tga(ByteSpan in) {
    if (in.size() < 34)
        return std::nullopt;
    const std::uint8_t id_len = in[0];
    const std::uint8_t cmap_type = in[1];
    const std::uint8_t img_type = in[2];
    if (cmap_type > 1 || (img_type != 2 && img_type != 3))
        return std::nullopt;
    const std::uint16_t cmap_first = le16(in, 3);
    const std::uint16_t cmap_len = le16(in, 5);
    const std::uint8_t cmap_depth = in[7];
    if (cmap_type == 0) {
        if (cmap_first != 0 || cmap_len != 0 || cmap_depth != 0)
            return std::nullopt;
    } else {
        if (cmap_depth != 15 && cmap_depth != 16 && cmap_depth != 24 && cmap_depth != 32)
            return std::nullopt;
    }
    const std::uint16_t width = le16(in, 12);
    const std::uint16_t height = le16(in, 14);
    const std::uint8_t bpp = in[16];
    const std::uint8_t desc = in[17];
    if (width < 4 || height < 4 || (desc & 0xC0u) != 0)
        return std::nullopt;
    if (img_type == 3) {
        if (cmap_type != 0 || bpp != 8 || (desc & 0x0Fu) != 0)
            return std::nullopt;
    } else {
        if (bpp != 24 && bpp != 32)
            return std::nullopt;
        const std::uint8_t alpha = desc & 0x0Fu;
        if (bpp == 24 && alpha != 0)
            return std::nullopt;
        if (bpp == 32 && alpha != 0 && alpha != 8)
            return std::nullopt;
    }
    const std::uint64_t cmap_bytes = cmap_type ? std::uint64_t{cmap_len} * ((cmap_depth + 7u) / 8u) : 0;
    const std::uint64_t data_off = 18ull + id_len + cmap_bytes;
    const auto channels = static_cast<std::uint8_t>(bpp / 8u);
    const std::uint64_t pix_bytes = std::uint64_t{width} * std::uint64_t{height} * channels;
    if (data_off > in.size() || pix_bytes > in.size() - data_off)
        return std::nullopt;
    const bool has_v2_footer = in.size() >= 26 &&
                               std::memcmp(in.data() + in.size() - 18, "TRUEVISION-XFILE.\0", 18) == 0 &&
                               data_off + pix_bytes + 26 <= in.size();
    if (!has_v2_footer && data_off + pix_bytes != in.size())
        return std::nullopt;
    return RasterLayout{"TGA", data_off, width, height, channels, 8, 0, false};
}

std::optional<RasterLayout> parse_raster(ByteSpan in, ByteSpan hint) {
    if (const auto hr = parse_raster_hint(hint)) {
        const auto need = checked_mul(std::uint64_t{hr->width} * hr->channels * (hr->depth / 8u), hr->height);
        if (need && *need == in.size())
            return RasterLayout{"RASTER",  0, hr->width, hr->height,    hr->channels,
                                hr->depth, 0, true,      hr->big_endian};
    }
    if (auto bmp = parse_bmp(in))
        return bmp;
    if (auto pnm = parse_pnm(in))
        return pnm;
    return parse_tga(in);
}

int med(int a, int b, int c) {
    const int mx = std::max(a, b), mn = std::min(a, b);
    return c >= mx ? mn : c <= mn ? mx : a + b - c;
}

void apply_med_green(std::uint64_t width, std::uint64_t height, std::uint8_t channels, std::uint8_t* pix,
                     bool forward) {
    const auto ch = static_cast<std::size_t>(channels);
    const std::size_t rb = static_cast<std::size_t>(width) * ch;
    const bool green = channels >= 3;
    std::vector<int> e(rb);
    auto row_at = [&](std::uint64_t y) { return pix + static_cast<std::size_t>(y) * rb; };
    for (std::uint64_t k = 0; k < height; ++k) {
        const std::uint64_t y = forward ? height - 1 - k : k;
        std::uint8_t* r = row_at(y);
        const std::uint8_t* u = y ? row_at(y - 1) : nullptr;
        if (forward) {
            for (std::size_t i = 0; i < rb; ++i) {
                const int a = i >= ch ? r[i - ch] : 0;
                const int b = u ? u[i] : 0;
                const int c = u && i >= ch ? u[i - ch] : 0;
                e[i] = static_cast<int>(r[i]) - med(a, b, c);
            }
            for (std::size_t i = 0; i < rb; ++i) {
                const std::size_t lane = i % ch;
                const int g = green && (lane == 0 || lane == 2) ? e[i - lane + 1] : 0;
                r[i] = static_cast<std::uint8_t>(static_cast<unsigned>(e[i] - g) & 0xFFu);
            }
        } else {
            for (std::size_t i = 0; i < rb; ++i)
                e[i] = r[i];
            for (std::size_t i = 0; i < rb; ++i) {
                const std::size_t lane = i % ch;
                const int g = green && (lane == 0 || lane == 2) ? e[i - lane + 1] : 0;
                const int a = i >= ch ? r[i - ch] : 0;
                const int b = u ? u[i] : 0;
                const int c = u && i >= ch ? u[i - ch] : 0;
                r[i] = static_cast<std::uint8_t>(static_cast<unsigned>(e[i] + g + med(a, b, c)) & 0xFFu);
            }
        }
    }
}

Bytes jls_color_shift(std::uint8_t channels, ByteSpan in, bool forward) {
    if (channels != 3)
        return Bytes(in.begin(), in.end());
    Bytes out(in.size());
    for (std::size_t i = 0; i + 2 < in.size(); i += 3) {
        const unsigned c0 = in[i], c1 = in[i + 1], c2 = in[i + 2];
        out[i] = static_cast<std::uint8_t>((forward ? c0 - c1 + 128u : c0 + c1 - 128u) & 0xFFu);
        out[i + 1] = static_cast<std::uint8_t>(c1);
        out[i + 2] = static_cast<std::uint8_t>((forward ? c2 - c1 + 128u : c2 + c1 - 128u) & 0xFFu);
    }
    return out;
}

Bytes jls_encode(std::uint64_t width, std::uint64_t rows, std::uint8_t channels, ByteSpan samples) {
    if (channels != 1 && channels != 3)
        return {};
    const std::unique_ptr<charls_jpegls_encoder, decltype(&charls_jpegls_encoder_destroy)> e(
        charls_jpegls_encoder_create(), &charls_jpegls_encoder_destroy);
    if (!e)
        return {};
    const charls_frame_info fi{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(rows), 8,
                               channels};
    const auto imode = channels == 3 ? charls::interleave_mode::line : charls::interleave_mode::none;
    constexpr auto ok = charls::jpegls_errc::success;
    std::size_t cap = 0, n = 0;
    if (charls_jpegls_encoder_set_frame_info(e.get(), &fi) != ok ||
        charls_jpegls_encoder_set_interleave_mode(e.get(), imode) != ok ||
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
        if (m == 0xDA) {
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
                break;
            }
        }
    }
    return false;
}

Result<Bytes> jls_decode(std::uint64_t width, std::uint64_t height, std::uint8_t channels, ByteSpan stream,
                         std::uint64_t expected_bytes) {
    auto corrupt = [](std::string what) { return make_error(ErrorCode::corrupt, "image-filter: " + what); };
    if (stream.empty() || (channels != 1 && channels != 3))
        return corrupt("invalid JPEG-LS stream");
    if (!jls_ends_at_eoi(stream))
        return corrupt("trailing data or missing EOI in JPEG-LS stream");
    const std::unique_ptr<charls_jpegls_decoder, decltype(&charls_jpegls_decoder_destroy)> d(
        charls_jpegls_decoder_create(), &charls_jpegls_decoder_destroy);
    if (!d)
        return make_error(ErrorCode::out_of_memory, "image-filter: out of memory creating JPEG-LS decoder");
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
        return corrupt("the pixels are not a valid JPEG-LS stream");
    const auto imode = channels == 3 ? charls::interleave_mode::line : charls::interleave_mode::none;
    if (fi.width != width || fi.height != height || fi.bits_per_sample != 8 ||
        fi.component_count != channels || near_lossless != 0 || mode != imode ||
        transform != charls::color_transformation::none)
        return corrupt("JPEG-LS frame parameters differ from image parameters");
    if (charls_jpegls_decoder_get_destination_size(d.get(), 0, &need) != ok || need != expected_bytes)
        return corrupt("JPEG-LS destination size mismatch");
    Bytes out(static_cast<std::size_t>(expected_bytes));
    if (charls_jpegls_decoder_decode_to_buffer(d.get(), out.data(), out.size(), 0) != ok)
        return corrupt("JPEG-LS decoding failed");
    return out;
}

constexpr std::uint64_t kNoEst = ~std::uint64_t{0};

std::uint64_t deflated_size(ByteSpan in) {
    uLongf n = compressBound(static_cast<uLong>(in.size()));
    Bytes out(n);
    if (compress2(out.data(), &n, in.data(), static_cast<uLong>(in.size()), 1) != Z_OK)
        return kNoEst;
    return n;
}

std::uint64_t lzma_fast_size(ByteSpan in) {
    lzma_options_lzma opt{};
    if (lzma_lzma_preset(&opt, 0))
        return kNoEst;
    const lzma_filter filters[] = {{LZMA_FILTER_LZMA2, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
    Bytes out(lzma_stream_buffer_bound(in.size()));
    std::size_t n = 0;
    if (lzma_raw_buffer_encode(filters, nullptr, in.data(), in.size(), out.data(), &n, out.size()) != LZMA_OK)
        return kNoEst;
    return n;
}

class ImageFilter final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::image_filter;
            m.version = 2;
            m.kind = MethodKind::transform;
            m.key = "image-filter";
            m.display_name = "Raster image spatial decorrelation and lossless WebP/JXL/JPEG-LS coding";
            m.family = "image: 2D MED (LOCO-I) + green subtraction, JPEG-LS, WebP VP8L, or JPEG XL Modular";
            m.library = "built-in; CharLS, libwebp, and libjxl";
            m.library_version = "2.4.5 / 1.6.0 / 0.13.0";
            m.license = "LicenseRef-Packer-First-Party";
            m.tier = Tier::core;
            m.speed_note =
                "forward: 2D MED + green decorrelation plus sampled JPEG-LS, WebP VP8L, and JXL Modular "
                "evaluation; inverse: one pass or JPEG-LS / WebP / JXL decode";
            m.memory_note = "whole image in memory: input, skeleton, and pixel buffer";
            m.suitable_for =
                "uncompressed 8/24/32-bit BMP, TGA, binary PGM (P5) / PPM (P6), and hinted WebP/JXL rasters";
            m.decoder_note =
                "built-in 2D MED + green inverse, ISO/IEC 14495-1 JPEG-LS, RFC 9649 WebP VP8L, and "
                "ISO/IEC 18181 JPEG XL Modular; layout in docs/format/methods.md";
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
        if (input.size() > info().max_input || ctx.expired())
            return std::optional<TransformOutput>{};
        const auto l = parse_raster(input, ctx.hint);
        if (!l)
            return std::optional<TransformOutput>{};
        const std::size_t bps = l->depth / 8u;
        const std::size_t rb = static_cast<std::size_t>(l->width) * l->channels * bps;
        const std::size_t stride = rb + l->row_pad;
        const std::size_t pix_bytes = rb * static_cast<std::size_t>(l->height);
        if (pix_bytes < kMinPixelBytes)
            return std::optional<TransformOutput>{};

        Bytes skeleton;
        skeleton.reserve(input.size() - pix_bytes);
        skeleton.insert(skeleton.end(), input.begin(),
                        input.begin() + static_cast<std::ptrdiff_t>(l->data_offset));
        Bytes pixels(pix_bytes);
        for (std::size_t y = 0; y < static_cast<std::size_t>(l->height); ++y) {
            const std::size_t row_off = static_cast<std::size_t>(l->data_offset) + y * stride;
            std::memcpy(pixels.data() + y * rb, input.data() + row_off, rb);
            if (l->row_pad) {
                skeleton.insert(skeleton.end(), input.begin() + static_cast<std::ptrdiff_t>(row_off + rb),
                                input.begin() + static_cast<std::ptrdiff_t>(row_off + stride));
            }
        }
        const std::size_t span_end =
            static_cast<std::size_t>(l->data_offset) + static_cast<std::size_t>(l->height) * stride;
        skeleton.insert(skeleton.end(), input.begin() + static_cast<std::ptrdiff_t>(span_end), input.end());
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        // 16-bit rasters (Netpbm P5/P6 or hinted from jxl-rebuild) use lossless JPEG XL Modular when smaller
        // than LZMA2.
        if (l->depth == 16) {
            if (pix_bytes > kMaxCoderBytes)
                return std::optional<TransformOutput>{};
            const std::uint64_t raw_xz = lzma_fast_size(pixels);
            Bytes jxl =
                jxl_lossless_encode(pixels, static_cast<std::uint32_t>(l->width),
                                    static_cast<std::uint32_t>(l->height), l->channels, 16, l->big_endian, 7);
            if (jxl.empty() || jxl.size() >= raw_xz)
                return std::optional<TransformOutput>{};
            auto back = jxl_lossless_decode(jxl, static_cast<std::uint32_t>(l->width),
                                            static_cast<std::uint32_t>(l->height), l->channels, 16,
                                            l->big_endian, pix_bytes);
            if (!back || *back != pixels)
                return std::optional<TransformOutput>{};

            Writer w;
            w.varint(l->data_offset);
            w.varint(l->width);
            w.varint(l->height);
            w.u8(l->channels);
            w.u8(l->row_pad);
            w.u8(l->big_endian ? pred_jxl_lossless_16be : pred_jxl_lossless_16le);

            TransformOutput out;
            out.params = w.take();
            out.note = std::format(
                "{} {}x{}, {}-channel 16-bit: {} pixel bytes stored as JPEG XL Modular ({} bytes)", l->kind,
                l->width, l->height, l->channels, pix_bytes, jxl.size());
            out.parts.push_back(std::move(skeleton));
            out.parts.push_back(std::move(jxl));
            out.terminal_parts = true;
            return std::optional<TransformOutput>(std::move(out));
        }

        const bool can_med = (l->channels == 1 || l->channels == 3 || l->channels == 4);
        Bytes residuals;
        if (can_med) {
            residuals = pixels;
            apply_med_green(l->width, l->height, l->channels, residuals.data(), true);
        }

        const std::uint64_t want = std::max<std::uint64_t>(1, kEstimateBytes / (rb * kEstimateBands));
        const std::uint64_t band =
            std::min<std::uint64_t>(want, (l->height + kEstimateBands - 1) / kEstimateBands);
        std::uint64_t est_raw = 0, est_pred = can_med ? 0 : kNoEst, band_rows = 0;
        Bytes band_pixels, band_residuals;
        for (std::size_t k = 0; k < kEstimateBands; ++k) {
            const std::uint64_t y0 = l->height * k / kEstimateBands;
            const std::uint64_t y1 = std::min(l->height, y0 + band);
            if (y0 >= y1 || (k && y0 == l->height * (k - 1) / kEstimateBands))
                continue;
            const auto rows = static_cast<std::size_t>(y1 - y0);
            const ByteSpan rp = ByteSpan(pixels).subspan(static_cast<std::size_t>(y0) * rb, rows * rb);
            est_raw += deflated_size(rp);
            band_pixels.insert(band_pixels.end(), rp.begin(), rp.end());
            if (can_med) {
                const ByteSpan mp = ByteSpan(residuals).subspan(static_cast<std::size_t>(y0) * rb, rows * rb);
                est_pred += deflated_size(mp);
                band_residuals.insert(band_residuals.end(), mp.begin(), mp.end());
            }
            band_rows += rows;
        }

        RasterPredictor chosen_pred = pred_med_green;
        Bytes coded;
        std::string coder_label;

        if (band_rows > 0 && pix_bytes <= kMaxCoderBytes && !ctx.expired()) {
            const std::uint64_t min_deflate = std::min(est_raw, est_pred);
            std::uint64_t est_jls = kNoEst, est_webp = kNoEst, est_jxl = kNoEst;

            if (l->channels == 1 || l->channels == 3) {
                const std::size_t sz = jls_encode(l->width, band_rows, l->channels,
                                                  jls_color_shift(l->channels, band_pixels, true))
                                           .size();
                if (sz > 0)
                    est_jls = sz;
            }
            if ((l->channels == 3 || l->channels == 4) && l->width <= 16383 && l->height <= 16383 &&
                band_rows <= 16383 && !ctx.expired()) {
                const std::size_t sz =
                    webp_lossless_encode(band_pixels, static_cast<std::uint32_t>(l->width),
                                         static_cast<std::uint32_t>(band_rows), l->channels, 4, true)
                        .size();
                if (sz > 0)
                    est_webp = sz;
            }
            if (l->width <= 65536 && l->height <= 65536 && band_rows <= 65536 && !ctx.expired()) {
                const std::size_t sz =
                    jxl_lossless_encode(band_pixels, static_cast<std::uint32_t>(l->width),
                                        static_cast<std::uint32_t>(band_rows), l->channels, 8, false, 5)
                        .size();
                if (sz > 0)
                    est_jxl = sz;
            }

            const std::uint64_t best_coder_est = std::min({est_jls, est_webp, est_jxl});
            const bool check_xz =
                best_coder_est != kNoEst &&
                (l->hinted ? (best_coder_est < min_deflate) : (5 * best_coder_est < 4 * min_deflate));
            if (check_xz && !ctx.expired()) {
                const std::uint64_t est_xz = std::min<std::uint64_t>(
                    lzma_fast_size(band_pixels), can_med ? lzma_fast_size(band_residuals) : kNoEst);
                const bool beats_xz =
                    l->hinted ? (best_coder_est < est_xz) : (5 * best_coder_est < 4 * est_xz);
                if (beats_xz) {
                    struct Cand {
                        std::uint64_t est;
                        RasterPredictor pred;
                    };
                    std::array<Cand, 3> order{{
                        {est_jxl, pred_jxl_lossless},
                        {est_webp, pred_webp_lossless},
                        {est_jls, pred_jpeg_ls},
                    }};
                    std::stable_sort(order.begin(), order.end(),
                                     [](const Cand& a, const Cand& b) { return a.est < b.est; });

                    for (const auto& c : order) {
                        if (c.est == kNoEst || ctx.expired())
                            continue;
                        if (c.pred == pred_jpeg_ls) {
                            Bytes s = jls_encode(l->width, l->height, l->channels,
                                                 jls_color_shift(l->channels, pixels, true));
                            if (!s.empty()) {
                                auto back = jls_decode(l->width, l->height, l->channels, s, pixels.size());
                                if (back && jls_color_shift(l->channels, *back, false) == pixels) {
                                    chosen_pred = pred_jpeg_ls;
                                    coder_label = std::format("as JPEG-LS ({} bytes)", s.size());
                                    coded = std::move(s);
                                    break;
                                }
                            }
                        } else if (c.pred == pred_webp_lossless) {
                            Bytes s = webp_lossless_encode(pixels, static_cast<std::uint32_t>(l->width),
                                                           static_cast<std::uint32_t>(l->height), l->channels,
                                                           6, true);
                            if (!s.empty()) {
                                auto back = webp_lossless_decode(s, static_cast<std::uint32_t>(l->width),
                                                                 static_cast<std::uint32_t>(l->height),
                                                                 l->channels, pixels.size());
                                if (back && *back == pixels) {
                                    chosen_pred = pred_webp_lossless;
                                    coder_label = std::format("as WebP VP8L ({} bytes)", s.size());
                                    coded = std::move(s);
                                    break;
                                }
                            }
                        } else if (c.pred == pred_jxl_lossless) {
                            Bytes s = jxl_lossless_encode(pixels, static_cast<std::uint32_t>(l->width),
                                                          static_cast<std::uint32_t>(l->height), l->channels,
                                                          8, false, 7);
                            if (!s.empty()) {
                                auto back = jxl_lossless_decode(s, static_cast<std::uint32_t>(l->width),
                                                                static_cast<std::uint32_t>(l->height),
                                                                l->channels, 8, false, pixels.size());
                                if (back && *back == pixels) {
                                    chosen_pred = pred_jxl_lossless;
                                    coder_label = std::format("as JPEG XL Modular ({} bytes)", s.size());
                                    coded = std::move(s);
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        const bool use_coder = !coded.empty();
        if (!use_coder && (!can_med || est_pred >= est_raw))
            return std::optional<TransformOutput>{};

        Writer w;
        w.varint(l->data_offset);
        w.varint(l->width);
        w.varint(l->height);
        w.u8(l->channels);
        w.u8(l->row_pad);
        w.u8(use_coder ? chosen_pred : pred_med_green);

        TransformOutput out;
        out.params = w.take();
        out.note = std::format(
            "{} {}x{}, {}-channel: {} pixel bytes stored {}", l->kind, l->width, l->height, l->channels,
            pix_bytes,
            use_coder ? coder_label
                      : std::format("as MED+green residuals (deflate est {} -> {})", est_raw, est_pred));
        out.parts.push_back(std::move(skeleton));
        out.parts.push_back(use_coder ? std::move(coded) : std::move(residuals));
        out.terminal_parts = true;
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](std::string what) {
            return make_error(ErrorCode::corrupt, "image-filter: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        Reader r(params, "image-filter parameters");
        std::uint64_t data_offset = 0, width = 0, height = 0;
        PACKER_TRY_ASSIGN(data_offset, r.varint());
        PACKER_TRY_ASSIGN(width, r.varint());
        PACKER_TRY_ASSIGN(height, r.varint());
        PACKER_TRY_ASSIGN(const std::uint8_t channels, r.u8());
        PACKER_TRY_ASSIGN(const std::uint8_t row_pad, r.u8());
        PACKER_TRY_ASSIGN(const std::uint8_t pred, r.u8());
        PACKER_TRY_STATUS(r.expect_end());

        if (width == 0 || height == 0 || width > kMaxDimension || height > kMaxDimension)
            return corrupt("invalid raster dimensions");
        if (channels < 1 || channels > 4 || row_pad > 3)
            return corrupt("invalid raster channel count or row padding");

        const std::uint8_t max_pred = (ctx.method_version == 1) ? pred_jpeg_ls : pred_jxl_lossless_16be;
        if (pred < pred_med_green || pred > max_pred)
            return corrupt("invalid raster predictor");
        if (ctx.method_version == 1 && channels == 2)
            return corrupt("invalid v1 raster channel count");
        if (pred == pred_med_green && channels == 2)
            return corrupt("MED+green predictor invalid for 2-channel raster");
        if (pred == pred_jpeg_ls && (channels != 1 && channels != 3))
            return corrupt("JPEG-LS predictor invalid for channel count");
        if (pred == pred_webp_lossless &&
            ((channels != 3 && channels != 4) || width > 16383 || height > 16383))
            return corrupt("WebP predictor invalid for raster geometry");

        const bool is_16 = (pred == pred_jxl_lossless_16le || pred == pred_jxl_lossless_16be);
        const std::uint64_t bps = is_16 ? 2u : 1u;
        const std::uint64_t rb = width * channels * bps;
        const std::uint64_t stride = rb + row_pad;
        const auto pix_bytes = checked_mul(rb, height);
        const auto span_bytes = checked_mul(stride, height);
        if (!pix_bytes || !span_bytes || data_offset > expected_size ||
            *span_bytes > expected_size - data_offset)
            return corrupt("raster layout exceeds expected size");
        const ByteSpan skeleton = parts[0];
        if (skeleton.size() != expected_size - *pix_bytes)
            return corrupt("skeleton size mismatch");

        Bytes pixels;
        if (pred == pred_jpeg_ls) {
            PACKER_TRY_ASSIGN(const Bytes jls_raw, jls_decode(width, height, channels, parts[1], *pix_bytes));
            pixels = jls_color_shift(channels, jls_raw, false);
        } else if (pred == pred_webp_lossless) {
            PACKER_TRY_ASSIGN(pixels,
                              webp_lossless_decode(parts[1], static_cast<std::uint32_t>(width),
                                                   static_cast<std::uint32_t>(height), channels, *pix_bytes));
        } else if (pred == pred_jxl_lossless || is_16) {
            const std::uint8_t depth = is_16 ? 16 : 8;
            const bool be = (pred == pred_jxl_lossless_16be);
            PACKER_TRY_ASSIGN(pixels, jxl_lossless_decode(parts[1], static_cast<std::uint32_t>(width),
                                                          static_cast<std::uint32_t>(height), channels, depth,
                                                          be, *pix_bytes));
        } else {
            if (parts[1].size() != *pix_bytes)
                return corrupt("residual pixel buffer size mismatch");
            pixels.assign(parts[1].begin(), parts[1].end());
            apply_med_green(width, height, channels, pixels.data(), false);
        }
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        Bytes out(static_cast<std::size_t>(expected_size));
        const auto off = static_cast<std::size_t>(data_offset);
        if (off > 0)
            std::memcpy(out.data(), skeleton.data(), off);
        std::size_t sk_pos = off;
        const auto row_b = static_cast<std::size_t>(rb);
        const auto str_b = static_cast<std::size_t>(stride);
        for (std::size_t y = 0; y < static_cast<std::size_t>(height); ++y) {
            const std::size_t dst_row = off + y * str_b;
            std::memcpy(out.data() + dst_row, pixels.data() + y * row_b, row_b);
            if (row_pad) {
                std::memcpy(out.data() + dst_row + row_b, skeleton.data() + sk_pos, row_pad);
                sk_pos += row_pad;
            }
        }
        const std::size_t tail = skeleton.size() - sk_pos;
        if (tail > 0)
            std::memcpy(out.data() + off + static_cast<std::size_t>(*span_bytes), skeleton.data() + sk_pos,
                        tail);
        return out;
    }
};

} // namespace

const StreamTransform& image_filter() {
    static const ImageFilter t;
    return t;
}

} // namespace packer::transforms
