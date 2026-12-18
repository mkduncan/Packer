#include "transforms/pixel_codecs.hpp"

#include "codecs/alloc.hpp"
#include "core/checked.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <jxl/codestream_header.h>
#include <jxl/color_encoding.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <jxl/memory_manager.h>
#include <memory>
#include <webp/decode.h>
#include <webp/encode.h>

namespace packer::transforms {
namespace {

constexpr std::uint32_t kWebpMaxDim = 16383;
constexpr std::uint32_t kJxlMaxDim = 65536;

void put_le32_h(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

std::uint32_t get_le32_h(const std::uint8_t* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
           (std::uint32_t{p[3]} << 24);
}

struct JxlEncDeleter {
    void operator()(JxlEncoder* e) const noexcept { JxlEncoderDestroy(e); }
};
struct JxlDecDeleter {
    void operator()(JxlDecoder* d) const noexcept { JxlDecoderDestroy(d); }
};

void* jxl_alloc_cb(void* opaque, std::size_t size) noexcept {
    return static_cast<codecs::CappedAllocator*>(opaque)->allocate(size);
}
void jxl_free_cb(void* opaque, void* address) noexcept {
    static_cast<codecs::CappedAllocator*>(opaque)->release(address);
}

} // namespace

Bytes make_raster_hint(std::uint32_t width, std::uint32_t height, std::uint8_t channels, std::uint8_t depth,
                       bool big_endian) {
    Bytes h{'P', 'K', 'R', 2};
    put_le32_h(h, width);
    put_le32_h(h, height);
    h.push_back(channels);
    h.push_back(depth);
    h.push_back(big_endian ? 1 : 0);
    return h;
}

std::optional<HintedRaster> parse_raster_hint(ByteSpan hint) {
    if (hint.size() != 15 || hint[0] != 'P' || hint[1] != 'K' || hint[2] != 'R' || hint[3] != 2)
        return std::nullopt;
    HintedRaster r;
    r.width = get_le32_h(hint.data() + 4);
    r.height = get_le32_h(hint.data() + 8);
    r.channels = hint[12];
    r.depth = hint[13];
    if (hint[14] > 1)
        return std::nullopt;
    r.big_endian = hint[14] != 0;
    if (r.width == 0 || r.height == 0 || r.width > kJxlMaxDim || r.height > kJxlMaxDim)
        return std::nullopt;
    if (r.channels < 1 || r.channels > 4 || (r.depth != 8 && r.depth != 16))
        return std::nullopt;
    return r;
}

Bytes webp_lossless_encode(ByteSpan pixels, std::uint32_t width, std::uint32_t height, std::uint8_t channels,
                           int preset, bool exact) {
    if (width == 0 || height == 0 || width > kWebpMaxDim || height > kWebpMaxDim)
        return {};
    if (channels != 3 && channels != 4)
        return {};
    const auto need = checked_mul(std::uint64_t{width} * channels, height);
    if (!need || pixels.size() != *need)
        return {};

    WebPConfig cfg;
    if (!WebPConfigInit(&cfg))
        return {};
    if (preset >= 0 && preset <= 9) {
        if (!WebPConfigLosslessPreset(&cfg, preset))
            return {};
    } else if (preset == 10) {
        cfg.lossless = 1; // WebPConfigInit default (method = 4, quality = 75)
    } else {
        return {};
    }
    cfg.lossless = 1;
    cfg.exact = exact ? 1 : 0;
    cfg.thread_level = 0;
    if (!WebPValidateConfig(&cfg))
        return {};

    WebPPicture pic;
    if (!WebPPictureInit(&pic))
        return {};
    pic.use_argb = 1;
    pic.width = static_cast<int>(width);
    pic.height = static_cast<int>(height);

    WebPMemoryWriter wrt;
    WebPMemoryWriterInit(&wrt);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &wrt;

    const int stride = static_cast<int>(width) * channels;
    const int imported = channels == 4 ? WebPPictureImportRGBA(&pic, pixels.data(), stride)
                                       : WebPPictureImportRGB(&pic, pixels.data(), stride);
    const bool ok = imported != 0 && WebPEncode(&cfg, &pic) != 0;
    WebPPictureFree(&pic);
    Bytes out;
    if (ok && wrt.mem && wrt.size > 0)
        out.assign(wrt.mem, wrt.mem + wrt.size);
    WebPMemoryWriterClear(&wrt);
    return out;
}

Result<Bytes> webp_lossless_decode(ByteSpan stream, std::uint32_t width, std::uint32_t height,
                                   std::uint8_t channels, std::uint64_t expected_bytes) {
    auto corrupt = [](const std::string& what) { return make_error(ErrorCode::corrupt, "webp: " + what); };
    if (stream.size() < 20)
        return corrupt("truncated WebP stream");
    if (std::memcmp(stream.data(), "RIFF", 4) != 0 || std::memcmp(stream.data() + 8, "WEBP", 4) != 0)
        return corrupt("not a WebP RIFF container");
    const std::uint64_t riff_size =
        static_cast<std::uint32_t>(stream[4]) | (static_cast<std::uint32_t>(stream[5]) << 8) |
        (static_cast<std::uint32_t>(stream[6]) << 16) | (static_cast<std::uint32_t>(stream[7]) << 24);
    if (riff_size + 8 != stream.size())
        return corrupt("WebP RIFF size differs from stream length (trailing or truncated bytes)");
    if (width == 0 || height == 0 || width > kWebpMaxDim || height > kWebpMaxDim)
        return corrupt("invalid WebP dimensions");
    if (channels != 3 && channels != 4)
        return corrupt("unsupported WebP channel count");
    const auto need = checked_mul(std::uint64_t{width} * channels, height);
    if (!need || *need != expected_bytes)
        return corrupt("WebP buffer size mismatch");

    WebPBitstreamFeatures feat{};
    if (WebPGetFeatures(stream.data(), stream.size(), &feat) != VP8_STATUS_OK)
        return corrupt("invalid WebP bitstream header");
    if (feat.width != static_cast<int>(width) || feat.height != static_cast<int>(height) ||
        feat.has_animation != 0 || feat.format != 2)
        return corrupt("WebP stream is not single-frame lossless VP8L with matching geometry");

    Bytes out(static_cast<std::size_t>(expected_bytes));
    const int stride = static_cast<int>(width) * channels;
    const std::uint8_t* res =
        channels == 4 ? WebPDecodeRGBAInto(stream.data(), stream.size(), out.data(), out.size(), stride)
                      : WebPDecodeRGBInto(stream.data(), stream.size(), out.data(), out.size(), stride);
    if (!res)
        return corrupt("WebP lossless decoding failed");
    return out;
}

Bytes jxl_lossless_encode(ByteSpan pixels, std::uint32_t width, std::uint32_t height, std::uint8_t channels,
                          std::uint8_t depth, bool big_endian, int effort) {
    if (width == 0 || height == 0 || width > kJxlMaxDim || height > kJxlMaxDim)
        return {};
    if (channels < 1 || channels > 4 || (depth != 8 && depth != 16) || effort < 1 || effort > 9)
        return {};
    const std::uint64_t bps = depth / 8u;
    const auto need = checked_mul(std::uint64_t{width} * channels * bps, height);
    if (!need || pixels.size() != *need)
        return {};

    std::unique_ptr<JxlEncoder, JxlEncDeleter> enc(JxlEncoderCreate(nullptr));
    if (!enc)
        return {};
    if (JxlEncoderUseContainer(enc.get(), JXL_FALSE) != JXL_ENC_SUCCESS)
        return {};

    JxlBasicInfo info;
    JxlEncoderInitBasicInfo(&info);
    info.xsize = width;
    info.ysize = height;
    info.bits_per_sample = depth;
    info.exponent_bits_per_sample = 0;
    info.uses_original_profile = JXL_TRUE;
    const bool is_gray = (channels == 1 || channels == 2);
    const bool has_alpha = (channels == 2 || channels == 4);
    info.num_color_channels = is_gray ? 1u : 3u;
    info.num_extra_channels = has_alpha ? 1u : 0u;
    info.alpha_bits = has_alpha ? depth : 0u;
    info.alpha_exponent_bits = 0;
    if (JxlEncoderSetBasicInfo(enc.get(), &info) != JXL_ENC_SUCCESS)
        return {};

    JxlColorEncoding color;
    std::memset(&color, 0, sizeof(color));
    JxlColorEncodingSetToSRGB(&color, is_gray ? JXL_TRUE : JXL_FALSE);
    if (JxlEncoderSetColorEncoding(enc.get(), &color) != JXL_ENC_SUCCESS)
        return {};

    JxlEncoderFrameSettings* fs = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
    if (!fs)
        return {};
    if (JxlEncoderSetFrameLossless(fs, JXL_TRUE) != JXL_ENC_SUCCESS ||
        JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, effort) != JXL_ENC_SUCCESS)
        return {};

    const JxlPixelFormat fmt{
        channels,
        depth == 16 ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8,
        big_endian ? JXL_BIG_ENDIAN : JXL_LITTLE_ENDIAN,
        0,
    };
    if (JxlEncoderAddImageFrame(fs, &fmt, pixels.data(), pixels.size()) != JXL_ENC_SUCCESS)
        return {};
    JxlEncoderCloseInput(enc.get());

    Bytes out;
    std::array<std::uint8_t, 65536> buf{};
    for (;;) {
        std::uint8_t* next_out = buf.data();
        std::size_t avail_out = buf.size();
        const JxlEncoderStatus st = JxlEncoderProcessOutput(enc.get(), &next_out, &avail_out);
        const std::size_t written = buf.size() - avail_out;
        out.insert(out.end(), buf.data(), buf.data() + written);
        if (st == JXL_ENC_SUCCESS)
            return out;
        if (st != JXL_ENC_NEED_MORE_OUTPUT)
            return {};
    }
}

ByteSpan jxl_codestream_of(ByteSpan in) {
    if (in.size() < 2)
        return {};
    if (in[0] == 0xFF && in[1] == 0x0A)
        return in;

    static constexpr std::uint8_t kSig[12] = {0, 0, 0, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
    if (in.size() < 20 || std::memcmp(in.data(), kSig, 12) != 0)
        return {};

    auto be32 = [](const std::uint8_t* p) -> std::uint32_t {
        return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
    };
    ByteSpan found{};
    bool saw = false;
    std::size_t pos = 0;
    while (pos < in.size()) {
        if (in.size() - pos < 8)
            return {};
        std::uint64_t bsize = be32(in.data() + pos);
        const char* btype = reinterpret_cast<const char*>(in.data() + pos + 4);
        std::size_t hdr = 8;
        if (bsize == 1) {
            if (in.size() - pos < 16)
                return {};
            bsize = (std::uint64_t{be32(in.data() + pos + 8)} << 32) | be32(in.data() + pos + 12);
            hdr = 16;
            if (bsize < 16)
                return {};
        } else if (bsize == 0) {
            bsize = in.size() - pos;
        } else if (bsize < 8) {
            return {};
        }
        if (bsize > in.size() - pos)
            return {};
        if (std::memcmp(btype, "jbrd", 4) == 0 || std::memcmp(btype, "jBRD", 4) == 0 ||
            std::memcmp(btype, "jxlp", 4) == 0)
            return {};
        if (std::memcmp(btype, "jxlc", 4) == 0) {
            const std::size_t plen = static_cast<std::size_t>(bsize) - hdr;
            if (saw || plen < 2 || in[pos + hdr] != 0xFF || in[pos + hdr + 1] != 0x0A)
                return {};
            saw = true;
            found = in.subspan(pos + hdr, plen);
        }
        pos += static_cast<std::size_t>(bsize);
    }
    return saw ? found : ByteSpan{};
}

Result<Bytes> jxl_lossless_decode(ByteSpan stream, std::uint32_t width, std::uint32_t height,
                                  std::uint8_t channels, std::uint8_t depth, bool big_endian,
                                  std::uint64_t expected_bytes) {
    auto corrupt = [](const std::string& what) { return make_error(ErrorCode::corrupt, "jxl: " + what); };
    if (stream.size() < 2)
        return corrupt("truncated JPEG XL stream");
    if (width == 0 || height == 0 || width > kJxlMaxDim || height > kJxlMaxDim)
        return corrupt("invalid JPEG XL dimensions");
    if (channels < 1 || channels > 4 || (depth != 8 && depth != 16))
        return corrupt("invalid JPEG XL channel count or bit depth");
    const std::uint64_t bps = depth / 8u;
    const auto need = checked_mul(std::uint64_t{width} * channels * bps, height);
    if (!need || *need != expected_bytes)
        return corrupt("JPEG XL destination size mismatch");

    const std::uint64_t mem_cap = std::min<std::uint64_t>(
        1024ull << 20, std::max<std::uint64_t>(64ull << 20, expected_bytes * 8 + (64ull << 20)));
    codecs::CappedAllocator cap(mem_cap);
    const JxlMemoryManager mm{&cap, &jxl_alloc_cb, &jxl_free_cb};
    std::unique_ptr<JxlDecoder, JxlDecDeleter> dec(JxlDecoderCreate(&mm));
    if (!dec)
        return make_error(ErrorCode::out_of_memory, "jxl: out of memory");

    if (JxlDecoderSetKeepOrientation(dec.get(), JXL_TRUE) != JXL_DEC_SUCCESS ||
        JxlDecoderSetUnpremultiplyAlpha(dec.get(), JXL_FALSE) != JXL_DEC_SUCCESS ||
        JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS)
        return corrupt("cannot initialize JPEG XL decoder");

    if (JxlDecoderSetInput(dec.get(), stream.data(), stream.size()) != JXL_DEC_SUCCESS)
        return corrupt("cannot feed JPEG XL stream");
    JxlDecoderCloseInput(dec.get());

    const JxlPixelFormat fmt{
        channels,
        depth == 16 ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8,
        big_endian ? JXL_BIG_ENDIAN : JXL_LITTLE_ENDIAN,
        0,
    };

    Bytes out;
    bool got_info = false, got_image = false;
    for (;;) {
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
        if (cap.exceeded())
            return make_error(ErrorCode::limit_exceeded, "jxl: stream exceeded decoder memory limit");
        if (cap.out_of_memory())
            return make_error(ErrorCode::out_of_memory, "jxl: out of memory");
        if (st == JXL_DEC_BASIC_INFO) {
            JxlBasicInfo info;
            std::memset(&info, 0, sizeof(info));
            if (JxlDecoderGetBasicInfo(dec.get(), &info) != JXL_DEC_SUCCESS)
                return corrupt("invalid basic info");
            const bool is_gray = (channels == 1 || channels == 2);
            const bool has_alpha = (channels == 2 || channels == 4);
            if (info.xsize != width || info.ysize != height || info.bits_per_sample != depth ||
                info.exponent_bits_per_sample != 0 || info.have_animation != JXL_FALSE ||
                info.num_color_channels != (is_gray ? 1u : 3u) ||
                info.num_extra_channels != (has_alpha ? 1u : 0u) ||
                info.alpha_bits != (has_alpha ? depth : 0u))
                return corrupt("JPEG XL codestream header differs from recorded parameters");
            got_info = true;
        } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            if (!got_info || got_image)
                return corrupt("unexpected image buffer request");
            std::size_t buf_size = 0;
            if (JxlDecoderImageOutBufferSize(dec.get(), &fmt, &buf_size) != JXL_DEC_SUCCESS ||
                buf_size != expected_bytes)
                return corrupt("JPEG XL output buffer size mismatch");
            out.resize(static_cast<std::size_t>(expected_bytes));
            if (JxlDecoderSetImageOutBuffer(dec.get(), &fmt, out.data(), out.size()) != JXL_DEC_SUCCESS)
                return corrupt("cannot bind JPEG XL output buffer");
        } else if (st == JXL_DEC_FULL_IMAGE) {
            got_image = true;
        } else if (st == JXL_DEC_SUCCESS) {
            break;
        } else {
            return corrupt("JPEG XL decoding failed");
        }
    }
    if (!got_image || out.size() != expected_bytes)
        return corrupt("JPEG XL stream produced no image");
    if (JxlDecoderReleaseInput(dec.get()) != 0)
        return corrupt("trailing bytes after JPEG XL codestream");
    return out;
}

Result<Bytes> pinned_webp_lossless(ByteSpan pixels, std::uint32_t width, std::uint32_t height,
                                   std::uint8_t channels, int preset, bool exact) {
    Bytes out = webp_lossless_encode(pixels, width, height, channels, preset, exact);
    if (out.empty())
        return make_error(ErrorCode::invalid_argument, "pinned_webp_lossless: encoding failed");
    return out;
}

Result<Bytes> pinned_jxl_lossless(ByteSpan pixels, std::uint32_t width, std::uint32_t height,
                                  std::uint8_t channels, std::uint8_t depth, int effort) {
    Bytes out = jxl_lossless_encode(pixels, width, height, channels, depth, false, effort);
    if (out.empty())
        return make_error(ErrorCode::invalid_argument, "pinned_jxl_lossless: encoding failed");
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

} // namespace packer::transforms
