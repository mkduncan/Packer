// Bit-exact lossless JPEG XL (ISO/IEC 18181 Modular, method 0x0093) stream
// reconstruction on the pinned libjxl 0.13.0. Handles both bare FF 0A JPEG XL
// codestreams and ISOBMFF JXL containers with metadata boxes (ftyp, Exif, xml,
// brob) around a single jxlc codestream box. Exposes the exact 8-bit or 16-bit
// pixel array for cross-file deduplication and solid compression (and passes
// fast effort < 7 images to image-filter v2), reconstructing the original .jxl
// byte-for-byte on extraction.
#include "codecs/alloc.hpp"
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/pixel_codecs.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <format>
#include <jxl/codestream_header.h>
#include <jxl/color_encoding.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <jxl/memory_manager.h>
#include <memory>
#include <optional>
#include <string>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kMaxInput = 128ull << 20;
constexpr std::uint64_t kMaxPixelBytes = 128ull << 20;
constexpr std::uint32_t kMaxDim = 16384;

std::uint32_t be32(ByteSpan b, std::size_t o) {
    return (std::uint32_t{b[o]} << 24) | (std::uint32_t{b[o + 1]} << 16) | (std::uint32_t{b[o + 2]} << 8) |
           b[o + 3];
}

std::uint64_t be64(ByteSpan b, std::size_t o) {
    return (std::uint64_t{be32(b, o)} << 32) | be32(b, o + 4);
}

struct JxlCodestreamSpan {
    std::size_t offset = 0;
    std::size_t size = 0;
};

std::optional<JxlCodestreamSpan> locate_jxl_codestream(ByteSpan in) {
    if (in.size() < 2 || in.size() > kMaxInput)
        return std::nullopt;
    if (in[0] == 0xFF && in[1] == 0x0A)
        return JxlCodestreamSpan{0, in.size()};

    static constexpr std::uint8_t kSig[12] = {0, 0, 0, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
    if (in.size() < 20 || std::memcmp(in.data(), kSig, 12) != 0)
        return std::nullopt;

    std::optional<JxlCodestreamSpan> found;
    std::size_t pos = 0;
    while (pos < in.size()) {
        if (in.size() - pos < 8)
            return std::nullopt;
        std::uint64_t bsize = be32(in, pos);
        const char* btype = reinterpret_cast<const char*>(in.data() + pos + 4);
        std::size_t hdr = 8;
        if (bsize == 1) {
            if (in.size() - pos < 16)
                return std::nullopt;
            bsize = be64(in, pos + 8);
            hdr = 16;
            if (bsize < 16)
                return std::nullopt;
        } else if (bsize == 0) {
            bsize = in.size() - pos;
        } else if (bsize < 8) {
            return std::nullopt;
        }
        if (bsize > in.size() - pos)
            return std::nullopt;
        const std::size_t payload_off = pos + hdr;
        const std::size_t payload_len = static_cast<std::size_t>(bsize) - hdr;

        if (std::memcmp(btype, "jbrd", 4) == 0 || std::memcmp(btype, "jBRD", 4) == 0 ||
            std::memcmp(btype, "jxlp", 4) == 0) {
            return std::nullopt; // JPEG bitstream reconstruction or split codestream boxes
        }
        if (std::memcmp(btype, "jxlc", 4) == 0) {
            if (found || payload_len < 2 || in[payload_off] != 0xFF || in[payload_off + 1] != 0x0A)
                return std::nullopt;
            found = JxlCodestreamSpan{payload_off, payload_len};
        }
        pos += static_cast<std::size_t>(bsize);
    }
    return found;
}

struct DecodedJxlLossless {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t channels = 0;
    std::uint8_t depth = 8;
    Bytes pixels;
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

bool same_srgb_profile(const JxlColorEncoding& a, bool is_gray) {
    JxlColorEncoding want;
    std::memset(&want, 0, sizeof(want));
    JxlColorEncodingSetToSRGB(&want, is_gray ? JXL_TRUE : JXL_FALSE);
    return a.color_space == want.color_space && a.white_point == want.white_point &&
           (is_gray || a.primaries == want.primaries) && a.transfer_function == want.transfer_function &&
           a.rendering_intent == want.rendering_intent;
}

std::optional<DecodedJxlLossless> decode_lossless_codestream(ByteSpan cs, std::uint64_t max_pixels) {
    codecs::CappedAllocator cap(512ull << 20);
    const JxlMemoryManager mm{&cap, &jxl_alloc_cb, &jxl_free_cb};
    std::unique_ptr<JxlDecoder, JxlDecDeleter> dec(JxlDecoderCreate(&mm));
    if (!dec)
        return std::nullopt;

    if (JxlDecoderSetKeepOrientation(dec.get(), JXL_TRUE) != JXL_DEC_SUCCESS ||
        JxlDecoderSetUnpremultiplyAlpha(dec.get(), JXL_FALSE) != JXL_DEC_SUCCESS ||
        JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING |
                                                 JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS)
        return std::nullopt;

    if (JxlDecoderSetInput(dec.get(), cs.data(), cs.size()) != JXL_DEC_SUCCESS)
        return std::nullopt;
    JxlDecoderCloseInput(dec.get());

    DecodedJxlLossless res;
    JxlPixelFormat fmt{};
    bool got_info = false, got_color = false, got_image = false;

    for (;;) {
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
        if (cap.exceeded() || cap.out_of_memory())
            return std::nullopt;
        if (st == JXL_DEC_BASIC_INFO) {
            JxlBasicInfo info;
            std::memset(&info, 0, sizeof(info));
            if (JxlDecoderGetBasicInfo(dec.get(), &info) != JXL_DEC_SUCCESS)
                return std::nullopt;
            if (info.xsize == 0 || info.ysize == 0 || info.xsize > kMaxDim || info.ysize > kMaxDim)
                return std::nullopt;
            if ((info.bits_per_sample != 8 && info.bits_per_sample != 16) ||
                info.exponent_bits_per_sample != 0)
                return std::nullopt;
            if (info.uses_original_profile != JXL_TRUE || info.have_animation != JXL_FALSE ||
                info.orientation != JXL_ORIENT_IDENTITY || info.intrinsic_xsize != info.xsize ||
                info.intrinsic_ysize != info.ysize)
                return std::nullopt;
            if ((info.num_color_channels != 1 && info.num_color_channels != 3) || info.num_extra_channels > 1)
                return std::nullopt;
            if (info.num_extra_channels == 1 &&
                (info.alpha_bits != info.bits_per_sample || info.alpha_exponent_bits != 0 ||
                 info.alpha_premultiplied != JXL_FALSE))
                return std::nullopt;

            res.width = info.xsize;
            res.height = info.ysize;
            res.channels = static_cast<std::uint8_t>(info.num_color_channels + info.num_extra_channels);
            res.depth = static_cast<std::uint8_t>(info.bits_per_sample);
            const auto pix_bytes =
                checked_mul(std::uint64_t{res.width} * res.channels * (res.depth / 8u), res.height);
            if (!pix_bytes || *pix_bytes > max_pixels)
                return std::nullopt;
            fmt = {res.channels, res.depth == 16 ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0};
            res.pixels.resize(static_cast<std::size_t>(*pix_bytes));
            got_info = true;
        } else if (st == JXL_DEC_COLOR_ENCODING) {
            if (!got_info)
                return std::nullopt;
            JxlColorEncoding enc_prof;
            std::memset(&enc_prof, 0, sizeof(enc_prof));
            if (JxlDecoderGetColorAsEncodedProfile(dec.get(), JXL_COLOR_PROFILE_TARGET_ORIGINAL, &enc_prof) !=
                JXL_DEC_SUCCESS)
                return std::nullopt;
            const bool is_gray = (res.channels == 1 || res.channels == 2);
            if (!same_srgb_profile(enc_prof, is_gray))
                return std::nullopt;
            got_color = true;
        } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            if (!got_info || !got_color || got_image)
                return std::nullopt;
            std::size_t need = 0;
            if (JxlDecoderImageOutBufferSize(dec.get(), &fmt, &need) != JXL_DEC_SUCCESS ||
                need != res.pixels.size())
                return std::nullopt;
            if (JxlDecoderSetImageOutBuffer(dec.get(), &fmt, res.pixels.data(), res.pixels.size()) !=
                JXL_DEC_SUCCESS)
                return std::nullopt;
        } else if (st == JXL_DEC_FULL_IMAGE) {
            got_image = true;
        } else if (st == JXL_DEC_SUCCESS) {
            break;
        } else {
            return std::nullopt;
        }
    }
    if (!got_image || JxlDecoderReleaseInput(dec.get()) != 0)
        return std::nullopt;
    return res;
}

class JxlRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const std::string ver = [] {
            const std::uint32_t v = JxlDecoderVersion();
            return std::to_string(v / 1000000) + "." + std::to_string((v / 1000) % 1000) + "." +
                   std::to_string(v % 1000);
        }();
        static const std::string dec_note =
            "pinned libjxl " + ver + " lossless modular encoder; parameter layout in docs/format/methods.md";
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::jxl_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "jxl-rebuild";
            m.display_name = "Lossless JPEG XL stream reconstruction";
            m.family =
                "precompression: lossless JPEG XL decoded to pixels, codestream rebuilt by pinned libjxl";
            m.library = "libjxl";
            m.library_version = ver;
            m.license = "BSD-3-Clause";
            m.tier = Tier::extended;
            m.speed_note =
                "forward: modular decode plus libjxl effort search; inverse: single lossless JXL encode";
            m.memory_note = "whole .jxl stream plus decoded pixel buffer (up to 128 MiB)";
            m.suitable_for = "lossless JPEG XL (.jxl) bare codestreams and ISOBMFF containers";
            m.decoder_note = dec_note;
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = true;
            m.stable_public_format = false;
            m.max_input = kMaxInput;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (ctx.expired())
            return std::optional<TransformOutput>{};
        const auto span = locate_jxl_codestream(input);
        if (!span)
            return std::optional<TransformOutput>{};
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        const std::uint64_t max_pix =
            ctx.max_expansion ? std::min<std::uint64_t>(kMaxPixelBytes, ctx.max_expansion) : kMaxPixelBytes;
        const ByteSpan target_cs = input.subspan(span->offset, span->size);
        auto dec = decode_lossless_codestream(target_cs, max_pix);
        if (!dec)
            return std::optional<TransformOutput>{};

        static constexpr int kEfforts[] = {7, 3, 1, 2, 4, 5, 6};
        std::optional<std::uint8_t> matched_effort;
        for (const int effort : kEfforts) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            if (ctx.expired())
                return std::optional<TransformOutput>{};
            const Bytes cand = jxl_lossless_encode(dec->pixels, dec->width, dec->height, dec->channels,
                                                   dec->depth, false, effort);
            const ByteSpan cand_cs = jxl_codestream_of(cand);
            if (cand_cs.size() == target_cs.size() &&
                std::memcmp(cand_cs.data(), target_cs.data(), target_cs.size()) == 0) {
                matched_effort = static_cast<std::uint8_t>(effort);
                break;
            }
        }
        if (!matched_effort)
            return std::optional<TransformOutput>{};

        Bytes skeleton;
        skeleton.reserve(input.size() - span->size);
        skeleton.insert(skeleton.end(), input.begin(),
                        input.begin() + static_cast<std::ptrdiff_t>(span->offset));
        skeleton.insert(skeleton.end(),
                        input.begin() + static_cast<std::ptrdiff_t>(span->offset + span->size), input.end());

        Writer w;
        w.varint(span->offset);
        w.varint(span->size);
        w.varint(dec->width);
        w.varint(dec->height);
        w.u8(dec->channels);
        w.u8(dec->depth);
        w.u8(*matched_effort);

        TransformOutput out;
        out.params = w.take();
        out.note = std::format("JPEG XL lossless {}x{}, {}-ch {}-bit (effort {}): {} -> {} pixel bytes",
                               dec->width, dec->height, dec->channels, dec->depth, *matched_effort,
                               input.size(), dec->pixels.size());
        const std::uint32_t w32 = dec->width, h32 = dec->height;
        const std::uint8_t ch = dec->channels, dp = dec->depth;
        out.parts.push_back(std::move(skeleton));
        out.parts.push_back(std::move(dec->pixels));
        if (*matched_effort < 7) {
            out.hints.push_back(PartHint{
                .part = 1,
                .offset = 0,
                .transform = "image-filter",
                .context = make_raster_hint(w32, h32, ch, dp, false),
            });
        }
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "jxl-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        if (expected_size < 2 || expected_size > kMaxInput)
            return corrupt("expected size out of bounds");

        Reader r(params, "jxl-rebuild parameters");
        std::uint64_t cs_offset = 0, cs_size = 0, width = 0, height = 0;
        PACKER_TRY_ASSIGN(cs_offset, r.varint());
        PACKER_TRY_ASSIGN(cs_size, r.varint());
        PACKER_TRY_ASSIGN(width, r.varint());
        PACKER_TRY_ASSIGN(height, r.varint());
        PACKER_TRY_ASSIGN(const std::uint8_t channels, r.u8());
        PACKER_TRY_ASSIGN(const std::uint8_t depth, r.u8());
        PACKER_TRY_ASSIGN(const std::uint8_t effort, r.u8());
        PACKER_TRY_STATUS(r.expect_end());

        if (width == 0 || height == 0 || width > kMaxDim || height > kMaxDim)
            return corrupt("invalid JPEG XL dimensions");
        if (channels < 1 || channels > 4 || (depth != 8 && depth != 16) || effort < 1 || effort > 7)
            return corrupt("invalid channels, bit depth, or effort");

        const auto pix_bytes = checked_mul(width * channels * (depth / 8u), height);
        if (!pix_bytes || *pix_bytes > kMaxPixelBytes || parts[1].size() != *pix_bytes)
            return corrupt("pixel buffer size mismatch");
        if (cs_size < 2 || cs_offset > expected_size || cs_size > expected_size - cs_offset)
            return corrupt("codestream range exceeds expected size");
        if (parts[0].size() != expected_size - cs_size || cs_offset > parts[0].size())
            return corrupt("skeleton size mismatch");
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        const Bytes enc =
            jxl_lossless_encode(parts[1], static_cast<std::uint32_t>(width),
                                static_cast<std::uint32_t>(height), channels, depth, false, effort);
        const ByteSpan cs = jxl_codestream_of(enc);
        if (cs.size() != cs_size)
            return corrupt("re-encoded JPEG XL codestream size differs from recorded size");

        Bytes out;
        out.reserve(static_cast<std::size_t>(expected_size));
        out.insert(out.end(), parts[0].begin(), parts[0].begin() + static_cast<std::ptrdiff_t>(cs_offset));
        out.insert(out.end(), cs.begin(), cs.end());
        out.insert(out.end(), parts[0].begin() + static_cast<std::ptrdiff_t>(cs_offset), parts[0].end());
        if (out.size() != expected_size)
            return corrupt("reconstructed JPEG XL size mismatch");
        return out;
    }
};

} // namespace

const StreamTransform& jxl_rebuild() {
    static const JxlRebuild t;
    return t;
}

} // namespace packer::transforms
