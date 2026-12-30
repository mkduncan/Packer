// Lossless JPEG repacking with Brunsli (D-0028). The
// derived stream's one part is the Brunsli stream; the inverse is Brunsli's
// decoder, whose JPEG writer re-creates the original bytes. Method version 1
// is bound to the pinned Brunsli commit: its writer is the pinned encoder of
// the JPEG entropy coding. Before either direction calls the library, the
// image geometry (JPEG SOF on the way in, Brunsli header on the way back) is
// checked against a fixed coefficient-memory budget and against the JPEG's
// size (at most kMaxBlocksPerByte MCU-aligned blocks per byte: a coded block
// takes at least one bit of a DC scan, so only degenerate files exceed it, and
// the encoder does not transform those), since the library sizes its
// coefficient arrays from those fields alone.
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <brunsli/decode.h>
#include <brunsli/encode.h>
#include <format>
#include <new>
#include <optional>

namespace packer::transforms {
namespace {

// Coefficient memory either direction may need: 64 coefficients of 2 bytes
// plus Brunsli's per-block state, for every block of every component.
constexpr std::uint64_t kBytesPerBlock = 130;
constexpr std::uint64_t kMaxCoefficientMemory = 512ull << 20;
constexpr std::uint64_t kMaxInput = 256ull << 20;
constexpr std::uint64_t kMaxBlocksPerByte = 8;

struct Geometry {
    std::uint32_t width = 0, height = 0;
    struct Comp {
        std::uint32_t h = 1, v = 1;
    };
    std::vector<Comp> comps;
};

// Coefficient memory of the geometry (MCU-aligned, as both JPEG and Brunsli
// allocate it), or nullopt when the geometry is invalid.
std::optional<std::uint64_t> coefficient_memory(const Geometry& g) {
    if (g.width == 0 || g.height == 0 || g.comps.empty())
        return std::nullopt;
    std::uint32_t mh = 1, mv = 1;
    for (const auto& c : g.comps) {
        if (c.h == 0 || c.v == 0)
            return std::nullopt;
        mh = std::max(mh, c.h);
        mv = std::max(mv, c.v);
    }
    const std::uint64_t cols = (g.width + 8ull * mh - 1) / (8ull * mh);
    const std::uint64_t rows = (g.height + 8ull * mv - 1) / (8ull * mv);
    std::uint64_t blocks = 0;
    for (const auto& c : g.comps)
        blocks += cols * c.h * rows * c.v;
    return blocks * kBytesPerBlock;
}

// The first SOF segment before any scan, or nullopt.
std::optional<Geometry> jpeg_geometry(ByteSpan in) {
    if (in.size() < 4 || in[0] != 0xFF || in[1] != 0xD8)
        return std::nullopt;
    std::size_t pos = 2;
    while (pos + 4 <= in.size()) {
        if (in[pos] != 0xFF)
            return std::nullopt;
        const std::uint8_t m = in[pos + 1];
        if (m == 0xFF) { // fill byte
            ++pos;
            continue;
        }
        if (m == 0xD8 || m == 0xD9 || m == 0xDA || (m >= 0xD0 && m <= 0xD7) || m == 0x01)
            return std::nullopt;
        const std::size_t len = (std::size_t{in[pos + 2]} << 8) | in[pos + 3];
        if (len < 2 || pos + 2 + len > in.size())
            return std::nullopt;
        const bool sof = m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
        if (sof) {
            const ByteSpan s = in.subspan(pos + 4, len - 2);
            if (s.size() < 6)
                return std::nullopt;
            Geometry g;
            g.height = (std::uint32_t{s[1]} << 8) | s[2];
            g.width = (std::uint32_t{s[3]} << 8) | s[4];
            const std::size_t n = s[5];
            if (n == 0 || n > 4 || s.size() < 6 + 3 * n)
                return std::nullopt;
            for (std::size_t i = 0; i < n; ++i)
                g.comps.push_back({std::uint32_t{s[7 + 3 * i]} >> 4, std::uint32_t{s[7 + 3 * i]} & 15});
            return g;
        }
        pos += 2 + len;
    }
    return std::nullopt;
}

// Brunsli stream header (signature section, then the header section's
// varint fields), or nullopt. A fallback stream (version 1, the original JPEG
// stored as is) has no geometry and needs no coefficient memory.
struct BrunsliHeader {
    bool fallback = false;
    Geometry g;
};

std::optional<BrunsliHeader> brunsli_header(ByteSpan in) {
    static constexpr std::array<std::uint8_t, 6> sig{0x0A, 0x04, 'B', 0xD2, 0xD5, 'N'};
    if (in.size() < sig.size() + 2 || !std::equal(sig.begin(), sig.end(), in.begin()))
        return std::nullopt;
    std::size_t pos = sig.size();
    auto base128 = [&](std::uint64_t& v) {
        v = 0;
        for (int shift = 0; shift < 63; shift += 7) {
            if (pos >= in.size())
                return false;
            const std::uint8_t b = in[pos++];
            v |= std::uint64_t{b & 0x7Fu} << shift;
            if (!(b & 0x80))
                return true;
        }
        return false;
    };
    if (in[pos++] != ((2u << 3) | 2u))
        return std::nullopt; // header section
    std::uint64_t len = 0;
    if (!base128(len) || len > in.size() - pos)
        return std::nullopt;
    const std::size_t end = pos + static_cast<std::size_t>(len);
    std::array<std::uint64_t, 5> field{};
    std::array<bool, 5> seen{};
    while (pos < end) {
        const std::uint8_t tag = in[pos++];
        std::uint64_t v = 0;
        if ((tag & 7) == 0) {
            if (!base128(v))
                return std::nullopt;
            if ((tag >> 3) < field.size()) {
                field[tag >> 3] = v;
                seen[tag >> 3] = true;
            }
        } else if ((tag & 7) == 2) {
            if (!base128(v) || v > end - pos)
                return std::nullopt;
            pos += static_cast<std::size_t>(v);
        } else {
            return std::nullopt;
        }
    }
    if (pos != end || !seen[3])
        return std::nullopt;
    BrunsliHeader h;
    if ((field[3] >> 2) == 1) {
        h.fallback = true;
        return h;
    }
    if (!seen[1] || !seen[2] || !seen[4] || field[1] > 65535 || field[2] > 65535)
        return std::nullopt;
    h.g.width = static_cast<std::uint32_t>(field[1]);
    h.g.height = static_cast<std::uint32_t>(field[2]);
    std::uint64_t sub = field[4];
    for (std::uint64_t i = 0; i < (field[3] & 3) + 1; ++i, sub >>= 8)
        h.g.comps.push_back(
            {static_cast<std::uint32_t>((sub >> 4) & 15) + 1, static_cast<std::uint32_t>(sub & 15) + 1});
    return h;
}

struct Sink {
    Bytes out;
    std::uint64_t limit = 0;
    static std::size_t put(void* self, const std::uint8_t* buf, std::size_t n) {
        auto& s = *static_cast<Sink*>(self);
        if (n > s.limit - s.out.size())
            return 0;
        s.out.insert(s.out.end(), buf, buf + n);
        return n;
    }
};

class JpegBrunsli final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::jpeg_brunsli;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "jpeg-brunsli";
            m.display_name = "Brunsli JPEG repacking";
            m.family = "repacking: JPEG coefficients re-modeled, exact JPEG rebuilt";
            m.library = "Brunsli";
            m.library_version = "c18b962 (2026-09-10)";
            m.license = "MIT";
            m.tier = Tier::core;
            m.speed_note = "forward and inverse: tens of MB/s (one pass over the coefficients)";
            m.memory_note =
                "whole stream in memory; coefficient arrays up to 512 MiB (checked before decoding)";
            m.suitable_for = "baseline and progressive Huffman-coded JPEG (JFIF, Exif)";
            m.decoder_note = "Brunsli decoder at the pinned commit; docs/format/methods.md";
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
        if (input.size() > kMaxInput)
            return std::optional<TransformOutput>{};
        const auto g = jpeg_geometry(input);
        if (!g)
            return std::optional<TransformOutput>{};
        const auto mem = coefficient_memory(*g);
        if (!mem || *mem > kMaxCoefficientMemory || *mem / kBytesPerBlock > kMaxBlocksPerByte * input.size())
            return std::optional<TransformOutput>{};
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        Sink s;
        s.limit = ctx.max_expansion ? std::min<std::uint64_t>(ctx.max_expansion, input.size()) : input.size();
        try {
            if (!EncodeBrunsli(
                    input.size(), input.data(), &s,
                    [](void* d, const unsigned char* b, std::size_t n) { return Sink::put(d, b, n); }))
                return std::optional<TransformOutput>{};
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "jpeg-brunsli: out of memory");
        } catch (...) {
            return std::optional<TransformOutput>{};
        }
        if (s.out.size() >= input.size())
            return std::optional<TransformOutput>{};
        TransformOutput out;
        out.note = std::format("Brunsli: {}x{} JPEG, {} -> {} bytes", g->width, g->height, input.size(),
                               s.out.size());
        out.parts.push_back(std::move(s.out));
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "jpeg-brunsli: " + what);
        };
        if (parts.size() != 1)
            return corrupt("expected 1 part");
        if (!params.empty())
            return corrupt("unexpected parameters");
        if (expected_size > kMaxInput)
            return make_error(ErrorCode::limit_exceeded,
                              "jpeg-brunsli: recorded size exceeds the method's limit");
        const auto h = brunsli_header(parts[0]);
        if (!h)
            return corrupt("invalid Brunsli header");
        if (!h->fallback) {
            const auto mem = coefficient_memory(h->g);
            if (!mem)
                return corrupt("invalid image geometry");
            if (*mem > kMaxCoefficientMemory)
                return make_error(ErrorCode::limit_exceeded,
                                  std::format("jpeg-brunsli: image needs {} bytes of coefficients (limit {})",
                                              *mem, kMaxCoefficientMemory));
            if (*mem / kBytesPerBlock > kMaxBlocksPerByte * expected_size)
                return corrupt("image has more blocks than a JPEG of the recorded size can hold");
        }
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        Sink s;
        s.limit = expected_size;
        s.out.reserve(static_cast<std::size_t>(expected_size));
        try {
            if (!DecodeBrunsli(parts[0].size(), parts[0].data(), &s, &Sink::put))
                return corrupt("Brunsli decoding failed");
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "jpeg-brunsli: out of memory");
        } catch (...) {
            return corrupt("Brunsli decoding failed");
        }
        if (s.out.size() != expected_size)
            return corrupt("reconstructed size differs from the recorded size");
        return std::move(s.out);
    }

    // inverse() refuses the headers that give nothing here, and allocates nothing for them.
    std::optional<std::uint64_t> working_memory(std::span<const ByteSpan> parts) const override {
        if (parts.empty())
            return std::nullopt;
        const auto h = brunsli_header(parts[0]);
        return h && !h->fallback ? coefficient_memory(h->g).value_or(0) : 0;
    }
};

} // namespace

const StreamTransform& jpeg_brunsli() {
    static const JpegBrunsli t;
    return t;
}

} // namespace packer::transforms
