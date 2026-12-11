// Bit-exact lossless WebP (VP8L, RFC 9649, method 0x0092) stream reconstruction
// on the pinned libwebp 1.6.0. Parses simple RIFF WEBP VP8L containers as well
// as extended VP8X containers carrying ICCP/EXIF/XMP metadata chunks around a
// single lossless VP8L image chunk, decodes the RGBA pixels, and finds the
// libwebp lossless preset and exact-alpha setting that reproduce the VP8L
// bitstream byte-for-byte. Part 0 holds the RIFF/metadata skeleton and part 1
// holds the RGBA pixels with a raster hint for image-filter v2 (so fast/weak
// WebP files can be re-coded with JPEG XL Modular or MED + solid codecs while
// restoring the original .webp byte-for-byte on extraction).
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
#include <optional>
#include <string>
#include <webp/decode.h>
#include <webp/encode.h>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kMaxInput = 128ull << 20;
constexpr std::uint64_t kMaxPixelBytes = 128ull << 20;
constexpr std::uint32_t kMaxDim = 16383;

std::uint32_t le32(ByteSpan b, std::size_t o) {
    return std::uint32_t{b[o]} | (std::uint32_t{b[o + 1]} << 8) | (std::uint32_t{b[o + 2]} << 16) |
           (std::uint32_t{b[o + 3]} << 24);
}

struct WebpLayout {
    std::size_t vp8l_offset = 0; // offset of VP8L chunk payload (after 'VP8L' + size32)
    std::size_t vp8l_size = 0;   // exact VP8L payload length (excluding RIFF pad byte)
    bool has_pad = false;
    std::uint8_t pad_byte = 0;
};

std::optional<WebpLayout> parse_lossless_webp(ByteSpan in) {
    if (in.size() < 20 || in.size() > kMaxInput)
        return std::nullopt;
    if (std::memcmp(in.data(), "RIFF", 4) != 0 || std::memcmp(in.data() + 8, "WEBP", 4) != 0)
        return std::nullopt;
    const std::uint64_t riff_size = le32(in, 4);
    if (8ull + riff_size != in.size())
        return std::nullopt;

    WebpLayout l;
    bool saw_vp8l = false;
    std::size_t pos = 12;
    while (pos < in.size()) {
        if (in.size() - pos < 8)
            return std::nullopt;
        const char* tag = reinterpret_cast<const char*>(in.data() + pos);
        const std::uint32_t clen = le32(in, pos + 4);
        pos += 8;
        if (clen > in.size() - pos)
            return std::nullopt;
        const bool odd = (clen & 1u) != 0;
        if (odd && clen == in.size() - pos)
            return std::nullopt; // missing RIFF pad byte

        if (std::memcmp(tag, "VP8L", 4) == 0) {
            if (saw_vp8l || clen < 5)
                return std::nullopt;
            saw_vp8l = true;
            l.vp8l_offset = pos;
            l.vp8l_size = clen;
            l.has_pad = odd;
            l.pad_byte = odd ? in[pos + clen] : 0;
        } else if (std::memcmp(tag, "VP8X", 4) == 0) {
            if (pos != 20 || clen != 10)
                return std::nullopt;
            if ((in[pos] & 0x02u) != 0)
                return std::nullopt; // animation flag
        } else if (std::memcmp(tag, "ICCP", 4) == 0 || std::memcmp(tag, "EXIF", 4) == 0 ||
                   std::memcmp(tag, "XMP ", 4) == 0) {
            // Preserved verbatim in the container skeleton.
        } else {
            return std::nullopt; // lossy VP8, ALPH, ANIM/ANMF, or non-standard chunk
        }
        pos += static_cast<std::size_t>(clen) + (odd ? 1u : 0u);
    }
    if (!saw_vp8l || pos != in.size())
        return std::nullopt;
    return l;
}

// Extracts the VP8L payload from a simple RIFF WEBP VP8L buffer written by webp_lossless_encode.
ByteSpan vp8l_payload_of(ByteSpan riff_webp) {
    if (riff_webp.size() < 20 || std::memcmp(riff_webp.data(), "RIFF", 4) != 0 ||
        std::memcmp(riff_webp.data() + 8, "WEBP", 4) != 0 ||
        std::memcmp(riff_webp.data() + 12, "VP8L", 4) != 0)
        return {};
    const std::uint32_t sz = le32(riff_webp, 16);
    if (sz > riff_webp.size() - 20)
        return {};
    return riff_webp.subspan(20, sz);
}

class WebpRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const std::string ver = [] {
            const int v = WebPGetEncoderVersion();
            return std::to_string((v >> 16) & 0xFF) + "." + std::to_string((v >> 8) & 0xFF) + "." +
                   std::to_string(v & 0xFF);
        }();
        static const std::string dec_note =
            "pinned libwebp " + ver + " lossless VP8L encoder; parameter layout in docs/format/methods.md";
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::webp_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "webp-rebuild";
            m.display_name = "Lossless WebP (VP8L) stream reconstruction";
            m.family = "precompression: lossless WebP decoded to RGBA, VP8L stream rebuilt by pinned libwebp";
            m.library = "libwebp";
            m.library_version = ver;
            m.license = "BSD-3-Clause";
            m.tier = Tier::extended;
            m.speed_note =
                "forward: RGBA decode plus libwebp lossless preset search; inverse: single VP8L encode";
            m.memory_note = "whole WebP file plus decoded RGBA buffer (up to 128 MiB)";
            m.suitable_for =
                "lossless WebP (.webp) images, including VP8X containers with ICC/Exif/XMP metadata";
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
        const auto layout = parse_lossless_webp(input);
        if (!layout)
            return std::optional<TransformOutput>{};

        WebPBitstreamFeatures feat{};
        if (WebPGetFeatures(input.data(), input.size(), &feat) != VP8_STATUS_OK)
            return std::optional<TransformOutput>{};
        if (feat.format != 2 || feat.has_animation != 0 || feat.width <= 0 || feat.height <= 0 ||
            static_cast<std::uint32_t>(feat.width) > kMaxDim ||
            static_cast<std::uint32_t>(feat.height) > kMaxDim)
            return std::optional<TransformOutput>{};

        const auto width = static_cast<std::uint32_t>(feat.width);
        const auto height = static_cast<std::uint32_t>(feat.height);
        const auto rgba_bytes = checked_mul(std::uint64_t{width} * 4u, height);
        if (!rgba_bytes || *rgba_bytes > kMaxPixelBytes)
            return std::optional<TransformOutput>{};
        if (ctx.max_expansion && *rgba_bytes > ctx.max_expansion)
            return std::optional<TransformOutput>{};
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        Bytes rgba(static_cast<std::size_t>(*rgba_bytes));
        if (!WebPDecodeRGBAInto(input.data(), input.size(), rgba.data(), rgba.size(),
                                static_cast<int>(width * 4u)))
            return std::optional<TransformOutput>{};

        bool has_zero_alpha = false;
        bool has_nonzero_rgb_under_zero_alpha = false;
        for (std::size_t p = 0; p < rgba.size(); p += 4) {
            if (rgba[p + 3] == 0) {
                has_zero_alpha = true;
                if ((rgba[p] | rgba[p + 1] | rgba[p + 2]) != 0) {
                    has_nonzero_rgb_under_zero_alpha = true;
                    break;
                }
            }
        }

        const ByteSpan target_vp8l = input.subspan(layout->vp8l_offset, layout->vp8l_size);
        static constexpr int kPresets[] = {6, 10, 4, 5, 3, 2, 1, 0, 7, 8, 9};

        std::optional<std::pair<std::uint8_t, bool>> matched;
        for (const int preset : kPresets) {
            for (const bool exact : {false, true}) {
                // When no pixel has alpha == 0, exact=false and exact=true are identical;
                // when any alpha == 0 pixel carries non-zero RGB, exact=false could not have written it.
                if (!has_zero_alpha && exact)
                    continue;
                if (has_nonzero_rgb_under_zero_alpha && !exact)
                    continue;
                if (ctx.stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
                if (ctx.expired())
                    return std::optional<TransformOutput>{};

                const Bytes cand = webp_lossless_encode(rgba, width, height, 4, preset, exact);
                const ByteSpan cand_vp8l = vp8l_payload_of(cand);
                if (cand_vp8l.size() == target_vp8l.size() &&
                    std::memcmp(cand_vp8l.data(), target_vp8l.data(), target_vp8l.size()) == 0) {
                    matched = std::pair{static_cast<std::uint8_t>(preset), exact};
                    break;
                }
            }
            if (matched)
                break;
        }
        if (!matched)
            return std::optional<TransformOutput>{};

        const std::size_t after_vp8l = layout->vp8l_offset + layout->vp8l_size + (layout->has_pad ? 1u : 0u);
        Bytes skeleton;
        skeleton.reserve(input.size() - layout->vp8l_size);
        skeleton.insert(skeleton.end(), input.begin(),
                        input.begin() + static_cast<std::ptrdiff_t>(layout->vp8l_offset));
        skeleton.insert(skeleton.end(), input.begin() + static_cast<std::ptrdiff_t>(after_vp8l), input.end());

        const std::uint8_t flags =
            static_cast<std::uint8_t>((matched->second ? 1u : 0u) | (layout->has_pad ? 2u : 0u));
        Writer w;
        w.varint(layout->vp8l_offset);
        w.varint(layout->vp8l_size);
        w.varint(width);
        w.varint(height);
        w.u8(matched->first);
        w.u8(flags);
        if (layout->has_pad)
            w.u8(layout->pad_byte);

        TransformOutput out;
        out.params = w.take();
        out.note = std::format("WebP VP8L {}x{} (preset {}, exact={}): {} -> {} RGBA bytes", width, height,
                               matched->first, matched->second ? 1 : 0, input.size(), rgba.size());
        out.parts.push_back(std::move(skeleton));
        out.parts.push_back(std::move(rgba));
        out.hints.push_back(PartHint{
            .part = 1,
            .offset = 0,
            .transform = "image-filter",
            .context = make_raster_hint(width, height, 4, 8, false),
        });
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "webp-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        if (expected_size < 20 || expected_size > kMaxInput)
            return corrupt("expected size out of bounds");

        Reader r(params, "webp-rebuild parameters");
        std::uint64_t vp8l_offset = 0, vp8l_size = 0, width = 0, height = 0;
        PACKER_TRY_ASSIGN(vp8l_offset, r.varint());
        PACKER_TRY_ASSIGN(vp8l_size, r.varint());
        PACKER_TRY_ASSIGN(width, r.varint());
        PACKER_TRY_ASSIGN(height, r.varint());
        PACKER_TRY_ASSIGN(const std::uint8_t preset, r.u8());
        PACKER_TRY_ASSIGN(const std::uint8_t flags, r.u8());
        std::uint8_t pad_byte = 0;
        const bool exact = (flags & 1u) != 0;
        const bool has_pad = (flags & 2u) != 0;
        if ((flags & ~3u) != 0 || preset > 10)
            return corrupt("invalid preset or flags");
        if (has_pad) {
            PACKER_TRY_ASSIGN(pad_byte, r.u8());
        }
        PACKER_TRY_STATUS(r.expect_end());

        if (width == 0 || height == 0 || width > kMaxDim || height > kMaxDim)
            return corrupt("invalid WebP dimensions");
        const auto rgba_bytes = checked_mul(width * 4u, height);
        if (!rgba_bytes || *rgba_bytes > kMaxPixelBytes || parts[1].size() != *rgba_bytes)
            return corrupt("RGBA pixel buffer size mismatch");

        const std::uint64_t span = vp8l_size + (has_pad ? 1u : 0u);
        if (vp8l_offset < 20 || vp8l_offset > expected_size || span > expected_size - vp8l_offset)
            return corrupt("VP8L chunk range exceeds expected size");
        if (parts[0].size() != expected_size - span || vp8l_offset > parts[0].size())
            return corrupt("skeleton size mismatch");
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        const Bytes encoded = webp_lossless_encode(parts[1], static_cast<std::uint32_t>(width),
                                                   static_cast<std::uint32_t>(height), 4, preset, exact);
        const ByteSpan vp8l = vp8l_payload_of(encoded);
        if (vp8l.size() != vp8l_size)
            return corrupt("re-encoded VP8L chunk size differs from recorded size");

        Bytes out;
        out.reserve(static_cast<std::size_t>(expected_size));
        out.insert(out.end(), parts[0].begin(), parts[0].begin() + static_cast<std::ptrdiff_t>(vp8l_offset));
        out.insert(out.end(), vp8l.begin(), vp8l.end());
        if (has_pad)
            out.push_back(pad_byte);
        out.insert(out.end(), parts[0].begin() + static_cast<std::ptrdiff_t>(vp8l_offset), parts[0].end());
        if (out.size() != expected_size)
            return corrupt("reconstructed WebP size mismatch");
        return out;
    }
};

} // namespace

const StreamTransform& webp_rebuild() {
    static const WebpRebuild t;
    return t;
}

} // namespace packer::transforms
