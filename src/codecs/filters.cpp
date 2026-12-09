// Block filters (D-0026): reversible transforms applied before a
// block's codec. Every filter here is a pure function of the block bytes and
// its stored parameters, so decoding needs nothing but the payload. Branch
// converters and the delta filter are the LZMA SDK's public-domain
// implementations (the same algorithms as the xz/7z filters); shuffles,
// delta-of-delta, and RLE are specified in docs/format/methods.md.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

extern "C" {
#include <Bra.h>
#include <Delta.h>
}

#include <array>
#include <cstring>
#include <limits>

namespace packer::codecs {
namespace {

constexpr std::uint64_t kMaxFilterInput = std::numeric_limits<std::uint32_t>::max();

MethodInfo filter_info(std::uint16_t id, std::string_view key, std::string_view name, std::string_view family,
                       std::string_view library, std::string_view license, std::span<const ParamSpec> params,
                       std::string_view suitable, std::string_view decoder_note, bool stable) {
    MethodInfo i;
    i.id = id;
    i.version = 1;
    i.kind = MethodKind::filter;
    i.key = key;
    i.display_name = name;
    i.family = family;
    i.library = library;
    i.library_version = library == "LZMA SDK (Igor Pavlov)" ? "25.01" : "1";
    i.license = license;
    i.tier = Tier::core;
    i.params = params;
    i.speed_note = "linear time, several hundred MB/s or more";
    i.memory_note = "decoder: one block-sized buffer";
    i.suitable_for = suitable;
    i.decoder_note = decoder_note;
    i.stable_public_format = stable;
    i.max_input = kMaxFilterInput;
    return i;
}

// Same-size filters: the decoder input and output have the recorded size.
class SameSizeFilter : public BlockMethod {
public:
    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const final {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument,
                              std::string(info().key) + ": block dependencies are not supported");
        if (in.size() > kMaxFilterInput)
            return make_error(ErrorCode::limit_exceeded, std::string(info().key) + ": block too large");
        PACKER_TRY_STATUS(check_params(p));
        Bytes out(in.size());
        forward(in, out, p);
        return out;
    }
    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const final {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, std::string(info().key) + ": unexpected block dependency");
        if (in.size() != out.size())
            return make_error(ErrorCode::corrupt,
                              std::string(info().key) + ": size differs from the recorded size");
        if (auto st = check_params(p); !st)
            return make_error(ErrorCode::corrupt, st.error().message);
        inverse(in, out, p);
        return {};
    }
    std::uint64_t decode_memory(const ParamValues&, std::uint64_t) const override { return 4096; }

protected:
    virtual void forward(ByteSpan in, MutableByteSpan out, const ParamValues& p) const = 0;
    virtual void inverse(ByteSpan in, MutableByteSpan out, const ParamValues& p) const = 0;
};

// ---- delta (LZMA SDK Delta.c; xz/7z "Delta" filter semantics)

constexpr ParamSpec kDeltaParams[] = {
    {"distance", "Distance", "Bytes between the values that are subtracted (the record or sample width).", 1,
     256, 1, true},
};

class DeltaFilter final : public SameSizeFilter {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i =
            filter_info(method_id::delta, "delta", "Delta", "byte-wise difference at a fixed distance",
                        "LZMA SDK (Igor Pavlov)", "LicenseRef-Public-Domain", kDeltaParams,
                        "fixed-width samples and records: PCM audio, raw images, tables of integers",
                        "same as the xz/7z Delta filter with the given distance", true);
        return i;
    }

protected:
    void forward(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        if (in.empty())
            return;
        std::array<Byte, DELTA_STATE_SIZE> st{};
        std::memcpy(out.data(), in.data(), in.size());
        Delta_Encode(st.data(), static_cast<unsigned>(p[0]), out.data(), out.size());
    }
    void inverse(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        if (in.empty())
            return;
        std::array<Byte, DELTA_STATE_SIZE> st{};
        std::memcpy(out.data(), in.data(), in.size());
        Delta_Decode(st.data(), static_cast<unsigned>(p[0]), out.data(), out.size());
    }
};

// ---- delta-of-delta: second difference of little-endian unsigned integers

constexpr ParamSpec kWidthParams[] = {
    {"width", "Integer width", "Bytes per little-endian integer: 1, 2, 4, or 8.", 1, 8, 4, true},
};

std::uint64_t load_le(const std::uint8_t* p, unsigned w) {
    std::uint64_t v = 0;
    for (unsigned i = 0; i < w; ++i)
        v |= std::uint64_t{p[i]} << (8 * i);
    return v;
}
void store_le(std::uint8_t* p, unsigned w, std::uint64_t v) {
    for (unsigned i = 0; i < w; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

class DeltaOfDeltaFilter final : public SameSizeFilter {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = filter_info(
            method_id::delta_of_delta, "delta-of-delta", "Delta of delta",
            "second difference of fixed-width integers", "built-in", "LicenseRef-Packer-First-Party",
            kWidthParams, "timestamps, counters, and other steadily increasing integer series",
            "docs/format/methods.md (delta-of-delta)", false);
        return i;
    }
    Status check_params(const ParamValues& p) const override {
        if (p.empty() || (p[0] != 1 && p[0] != 2 && p[0] != 4 && p[0] != 8))
            return make_error(ErrorCode::invalid_argument, "delta-of-delta: width must be 1, 2, 4, or 8");
        return {};
    }

protected:
    void forward(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const unsigned w = static_cast<unsigned>(p[0]);
        const std::uint64_t mask = w == 8 ? ~0ull : (1ull << (8 * w)) - 1;
        const std::size_t n = in.size() / w;
        std::uint64_t prev = 0, prev_d = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint64_t v = load_le(in.data() + i * w, w);
            const std::uint64_t d = (v - prev) & mask;
            store_le(out.data() + i * w, w, (d - prev_d) & mask);
            prev = v;
            prev_d = d;
        }
        if (const std::size_t rem = in.size() - n * w; rem > 0)
            std::memcpy(out.data() + n * w, in.data() + n * w, rem);
    }
    void inverse(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const unsigned w = static_cast<unsigned>(p[0]);
        const std::uint64_t mask = w == 8 ? ~0ull : (1ull << (8 * w)) - 1;
        const std::size_t n = in.size() / w;
        std::uint64_t prev = 0, prev_d = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint64_t d = (load_le(in.data() + i * w, w) + prev_d) & mask;
            const std::uint64_t v = (d + prev) & mask;
            store_le(out.data() + i * w, w, v);
            prev = v;
            prev_d = d;
        }
        if (const std::size_t rem = in.size() - n * w; rem > 0)
            std::memcpy(out.data() + n * w, in.data() + n * w, rem);
    }
};

// ---- byte shuffle: byte k of every element is grouped together

constexpr ParamSpec kByteShuffleParams[] = {
    {"element", "Element size", "Bytes per element (field or number) whose bytes are grouped by position.", 2,
     16, 4, true},
};

class ByteShuffleFilter final : public SameSizeFilter {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = filter_info(
            method_id::byte_shuffle, "byte-shuffle", "Byte shuffle",
            "byte transposition of fixed-size elements", "built-in", "LicenseRef-Packer-First-Party",
            kByteShuffleParams, "arrays of integers and floating-point numbers",
            "docs/format/methods.md (byte-shuffle); same layout as Blosc's shuffle", false);
        return i;
    }

protected:
    void forward(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const std::size_t e = static_cast<std::size_t>(p[0]), n = in.size() / e;
        for (std::size_t b = 0; b < e; ++b)
            for (std::size_t i = 0; i < n; ++i)
                out[b * n + i] = in[i * e + b];
        if (const std::size_t rem = in.size() - n * e; rem > 0)
            std::memcpy(out.data() + n * e, in.data() + n * e, rem);
    }
    void inverse(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const std::size_t e = static_cast<std::size_t>(p[0]), n = in.size() / e;
        for (std::size_t b = 0; b < e; ++b)
            for (std::size_t i = 0; i < n; ++i)
                out[i * e + b] = in[b * n + i];
        if (const std::size_t rem = in.size() - n * e; rem > 0)
            std::memcpy(out.data() + n * e, in.data() + n * e, rem);
    }
};

// ---- bit shuffle: bit k of every element is grouped together

constexpr ParamSpec kBitShuffleParams[] = {
    {"element", "Element size", "Bytes per element whose bits are grouped by position.", 1, 16, 4, true},
};

// Transposes an 8x8 bit matrix: bit c of input byte r becomes bit r of output byte c.
std::array<std::uint8_t, 8> transpose8(const std::array<std::uint8_t, 8>& x) {
    std::uint64_t v = 0;
    for (int r = 0; r < 8; ++r)
        v |= std::uint64_t{x[static_cast<std::size_t>(r)]} << (8 * r);
    std::uint64_t t = (v ^ (v >> 7)) & 0x00AA00AA00AA00AAull;
    v ^= t ^ (t << 7);
    t = (v ^ (v >> 14)) & 0x0000CCCC0000CCCCull;
    v ^= t ^ (t << 14);
    t = (v ^ (v >> 28)) & 0x00000000F0F0F0F0ull;
    v ^= t ^ (t << 28);
    std::array<std::uint8_t, 8> o{};
    for (int c = 0; c < 8; ++c)
        o[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(v >> (8 * c));
    return o;
}

class BitShuffleFilter final : public SameSizeFilter {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = filter_info(method_id::bit_shuffle, "bit-shuffle", "Bit shuffle",
                                                "bit transposition of fixed-size elements", "built-in",
                                                "LicenseRef-Packer-First-Party", kBitShuffleParams,
                                                "numerical arrays whose values use few significant bits",
                                                "docs/format/methods.md (bit-shuffle)", false);
        return i;
    }

protected:
    // Elements are processed in groups of 8: output plane k (bit k%8 of byte
    // k/8 of each element) holds one byte per group. Leftover elements and
    // bytes are copied unchanged.
    void forward(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const std::size_t e = static_cast<std::size_t>(p[0]);
        const std::size_t groups = in.size() / e / 8, done = groups * 8 * e;
        std::array<std::uint8_t, 8> x{};
        for (std::size_t g = 0; g < groups; ++g)
            for (std::size_t b = 0; b < e; ++b) {
                for (std::size_t r = 0; r < 8; ++r)
                    x[r] = in[(g * 8 + r) * e + b];
                const auto t = transpose8(x);
                for (std::size_t c = 0; c < 8; ++c)
                    out[(b * 8 + c) * groups + g] = t[c];
            }
        if (const std::size_t rem = in.size() - done; rem > 0)
            std::memcpy(out.data() + done, in.data() + done, rem);
    }
    void inverse(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const std::size_t e = static_cast<std::size_t>(p[0]);
        const std::size_t groups = in.size() / e / 8, done = groups * 8 * e;
        std::array<std::uint8_t, 8> x{};
        for (std::size_t g = 0; g < groups; ++g)
            for (std::size_t b = 0; b < e; ++b) {
                for (std::size_t c = 0; c < 8; ++c)
                    x[c] = in[(b * 8 + c) * groups + g];
                const auto t = transpose8(x); // the transpose is its own inverse
                for (std::size_t r = 0; r < 8; ++r)
                    out[(g * 8 + r) * e + b] = t[r];
            }
        if (const std::size_t rem = in.size() - done; rem > 0)
            std::memcpy(out.data() + done, in.data() + done, rem);
    }
};

// ---- branch converters (LZMA SDK Bra.c / Bra86.c)

using BranchFn = Byte* (*)(Byte*, SizeT, UInt32);

Byte* x86_enc(Byte* d, SizeT n, UInt32 pc) {
    UInt32 st = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
    return z7_BranchConvSt_X86_Enc(d, n, pc, &st);
}
Byte* x86_dec(Byte* d, SizeT n, UInt32 pc) {
    UInt32 st = Z7_BRANCH_CONV_ST_X86_STATE_INIT_VAL;
    return z7_BranchConvSt_X86_Dec(d, n, pc, &st);
}

class BranchFilter final : public SameSizeFilter {
public:
    BranchFilter(std::uint16_t id, std::string_view key, std::string_view name, std::string_view arch,
                 BranchFn enc, BranchFn dec)
        : info_(filter_info(id, key, name, "branch target conversion (relative to absolute)",
                            "LZMA SDK (Igor Pavlov)", "LicenseRef-Public-Domain", {}, arch,
                            "same as the xz/7z BCJ filter for this architecture (start offset 0)", true)),
          enc_(enc), dec_(dec) {}
    const MethodInfo& info() const override { return info_; }

protected:
    // One call over the whole block; the converters stop before a trailing
    // partial instruction, which stays unchanged in both directions.
    void forward(ByteSpan in, MutableByteSpan out, const ParamValues&) const override {
        if (in.empty())
            return;
        std::memcpy(out.data(), in.data(), in.size());
        enc_(out.data(), out.size(), 0);
    }
    void inverse(ByteSpan in, MutableByteSpan out, const ParamValues&) const override {
        if (in.empty())
            return;
        std::memcpy(out.data(), in.data(), in.size());
        dec_(out.data(), out.size(), 0);
    }

private:
    MethodInfo info_;
    BranchFn enc_, dec_;
};

// ---- RLE: packets of literals (control 0-127: 1-128 bytes follow) or runs
// (control 128-255: the next byte repeated 3-130 times).

class RleFilter final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i =
            filter_info(method_id::rle, "rle", "Run-length encoding", "byte runs (PackBits-style packets)",
                        "built-in", "LicenseRef-Packer-First-Party", {},
                        "bitmaps and sparse data with long byte runs", "docs/format/methods.md (rle)", false);
        return i;
    }
    Result<Bytes> encode(ByteSpan in, const ParamValues&, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "rle: block dependencies are not supported");
        if (in.size() > kMaxFilterInput)
            return make_error(ErrorCode::limit_exceeded, "rle: block too large");
        Bytes out;
        out.reserve(in.size() + in.size() / 128 + 1);
        std::size_t i = 0, lit = 0; // lit: start of pending literals
        auto flush = [&](std::size_t end) {
            while (lit < end) {
                const std::size_t n = std::min<std::size_t>(128, end - lit);
                out.push_back(static_cast<std::uint8_t>(n - 1));
                out.insert(out.end(), in.begin() + static_cast<std::ptrdiff_t>(lit),
                           in.begin() + static_cast<std::ptrdiff_t>(lit + n));
                lit += n;
            }
        };
        while (i < in.size()) {
            std::size_t run = 1;
            while (i + run < in.size() && run < 130 && in[i + run] == in[i])
                ++run;
            if (run >= 3) {
                flush(i);
                out.push_back(static_cast<std::uint8_t>(128 + run - 3));
                out.push_back(in[i]);
                i += run;
                lit = i;
            } else {
                i += run;
            }
        }
        flush(in.size());
        return out;
    }
    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues&,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "rle: unexpected block dependency");
        std::size_t i = 0, o = 0;
        while (i < in.size()) {
            const std::uint8_t c = in[i++];
            if (c < 128) {
                const std::size_t n = std::size_t{c} + 1;
                if (in.size() - i < n || out.size() - o < n)
                    return make_error(ErrorCode::corrupt, "rle: literal packet overruns the block");
                std::memcpy(out.data() + o, in.data() + i, n);
                i += n;
                o += n;
            } else {
                const std::size_t n = std::size_t{c} - 128 + 3;
                if (i >= in.size() || out.size() - o < n)
                    return make_error(ErrorCode::corrupt, "rle: run packet overruns the block");
                std::memset(out.data() + o, in[i++], n);
                o += n;
            }
        }
        if (o != out.size())
            return make_error(ErrorCode::corrupt, "rle: decoded size differs from the recorded size");
        return {};
    }
    std::uint64_t decode_memory(const ParamValues&, std::uint64_t) const override { return 4096; }
};

// ---- XOR delta: byte-wise XOR difference at a fixed distance (records, IEEE-754 floats)

constexpr ParamSpec kXorDeltaParams[] = {
    {"distance", "Distance", "Bytes between the values that are XORed (the record or element width).", 1, 64,
     4, true},
};

class XorDeltaFilter final : public SameSizeFilter {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = filter_info(
            method_id::xor_delta, "xor-delta", "XOR delta", "byte-wise XOR difference at a fixed distance",
            "built-in", "LicenseRef-Packer-First-Party", kXorDeltaParams,
            "floating-point arrays, vertex buffers, and fixed-stride binary structs",
            "docs/format/methods.md (xor-delta)", false);
        return i;
    }

protected:
    void forward(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const std::size_t d = static_cast<std::size_t>(p[0]);
        const std::size_t head = std::min(d, in.size());
        if (head > 0)
            std::memcpy(out.data(), in.data(), head);
        for (std::size_t i = head; i < in.size(); ++i)
            out[i] = static_cast<std::uint8_t>(in[i] ^ in[i - d]);
    }
    void inverse(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const std::size_t d = static_cast<std::size_t>(p[0]);
        const std::size_t head = std::min(d, in.size());
        if (head > 0)
            std::memcpy(out.data(), in.data(), head);
        for (std::size_t i = head; i < in.size(); ++i)
            out[i] = static_cast<std::uint8_t>(in[i] ^ out[i - d]);
    }
};

// ---- int-delta: ZigZag-encoded first difference of little-endian 2/4/8-byte integers

constexpr ParamSpec kIntDeltaParams[] = {
    {"width", "Integer width", "Bytes per little-endian integer: 2, 4, or 8.", 2, 8, 4, true},
};

class IntDeltaFilter final : public SameSizeFilter {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = filter_info(
            method_id::int_delta, "int-delta", "Wide integer delta",
            "ZigZag-encoded difference of fixed-width little-endian integers", "built-in",
            "LicenseRef-Packer-First-Party", kIntDeltaParams,
            "signed 16/32/64-bit audio, mesh indices, coordinates, and oscillating integer series",
            "docs/format/methods.md (int-delta)", false);
        return i;
    }
    Status check_params(const ParamValues& p) const override {
        if (p.empty() || (p[0] != 2 && p[0] != 4 && p[0] != 8))
            return make_error(ErrorCode::invalid_argument, "int-delta: width must be 2, 4, or 8");
        return {};
    }

protected:
    void forward(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const unsigned w = static_cast<unsigned>(p[0]);
        const std::uint64_t mask = w == 8 ? ~0ull : (1ull << (8 * w)) - 1;
        const unsigned sign_shift = 8 * w - 1;
        const std::size_t n = in.size() / w;
        std::uint64_t prev = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint64_t v = load_le(in.data() + i * w, w);
            const std::uint64_t d = (v - prev) & mask;
            const std::uint64_t sign = (d >> sign_shift) & 1ull;
            const std::uint64_t zz = ((d << 1) ^ (0ull - sign)) & mask;
            store_le(out.data() + i * w, w, zz);
            prev = v;
        }
        if (const std::size_t rem = in.size() - n * w; rem > 0)
            std::memcpy(out.data() + n * w, in.data() + n * w, rem);
    }
    void inverse(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        const unsigned w = static_cast<unsigned>(p[0]);
        const std::uint64_t mask = w == 8 ? ~0ull : (1ull << (8 * w)) - 1;
        const std::size_t n = in.size() / w;
        std::uint64_t prev = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint64_t zz = load_le(in.data() + i * w, w);
            const std::uint64_t d = ((zz >> 1) ^ (0ull - (zz & 1ull))) & mask;
            const std::uint64_t v = (prev + d) & mask;
            store_le(out.data() + i * w, w, v);
            prev = v;
        }
        if (const std::size_t rem = in.size() - n * w; rem > 0)
            std::memcpy(out.data() + n * w, in.data() + n * w, rem);
    }
};

// ---- endian-swap: reverses byte order of 2/4/8-byte words (self-inverse)

constexpr ParamSpec kEndianSwapParams[] = {
    {"width", "Word width", "Bytes per word whose byte order is reversed: 2, 4, or 8.", 2, 8, 2, true},
};

class EndianSwapFilter final : public SameSizeFilter {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = filter_info(
            method_id::endian_swap, "endian-swap", "Endian swap", "byte-order reversal of fixed-width words",
            "built-in", "LicenseRef-Packer-First-Party", kEndianSwapParams,
            "UTF-16BE text, big-endian audio/image samples, and big-endian numeric tables",
            "docs/format/methods.md (endian-swap); self-inverse", false);
        return i;
    }
    Status check_params(const ParamValues& p) const override {
        if (p.empty() || (p[0] != 2 && p[0] != 4 && p[0] != 8))
            return make_error(ErrorCode::invalid_argument, "endian-swap: width must be 2, 4, or 8");
        return {};
    }

protected:
    void forward(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        swap_words(in, out, p);
    }
    void inverse(ByteSpan in, MutableByteSpan out, const ParamValues& p) const override {
        swap_words(in, out, p);
    }

private:
    static void swap_words(ByteSpan in, MutableByteSpan out, const ParamValues& p) {
        const std::size_t w = static_cast<std::size_t>(p[0]);
        const std::size_t n = in.size() / w;
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t b = 0; b < w; ++b)
                out[i * w + b] = in[i * w + (w - 1 - b)];
        if (const std::size_t rem = in.size() - n * w; rem > 0)
            std::memcpy(out.data() + n * w, in.data() + n * w, rem);
    }
};

} // namespace

const BlockMethod& delta() {
    static const DeltaFilter f;
    return f;
}
const BlockMethod& delta_of_delta() {
    static const DeltaOfDeltaFilter f;
    return f;
}
const BlockMethod& byte_shuffle() {
    static const ByteShuffleFilter f;
    return f;
}
const BlockMethod& bit_shuffle() {
    static const BitShuffleFilter f;
    return f;
}
const BlockMethod& rle() {
    static const RleFilter f;
    return f;
}
const BlockMethod& bcj_x86() {
    static const BranchFilter f(method_id::bcj_x86, "bcj-x86", "BCJ x86",
                                "x86 and x86-64 executables (E8/E9 calls and jumps)", x86_enc, x86_dec);
    return f;
}
const BlockMethod& bcj_arm() {
    static const BranchFilter f(method_id::bcj_arm, "bcj-arm", "BCJ ARM",
                                "32-bit ARM executables (BL instructions)", z7_BranchConv_ARM_Enc,
                                z7_BranchConv_ARM_Dec);
    return f;
}
const BlockMethod& bcj_armthumb() {
    static const BranchFilter f(method_id::bcj_armthumb, "bcj-armthumb", "BCJ ARM-Thumb",
                                "ARM Thumb executables (BL instruction pairs)", z7_BranchConv_ARMT_Enc,
                                z7_BranchConv_ARMT_Dec);
    return f;
}
const BlockMethod& bcj_arm64() {
    static const BranchFilter f(method_id::bcj_arm64, "bcj-arm64", "BCJ ARM64",
                                "AArch64 executables (BL and ADRP)", z7_BranchConv_ARM64_Enc,
                                z7_BranchConv_ARM64_Dec);
    return f;
}
const BlockMethod& bcj_riscv() {
    static const BranchFilter f(method_id::bcj_riscv, "bcj-riscv", "BCJ RISC-V",
                                "RISC-V executables (JAL and AUIPC pairs)", z7_BranchConv_RISCV_Enc,
                                z7_BranchConv_RISCV_Dec);
    return f;
}
const BlockMethod& xor_delta() {
    static const XorDeltaFilter f;
    return f;
}
const BlockMethod& int_delta() {
    static const IntDeltaFilter f;
    return f;
}
const BlockMethod& bcj_ppc() {
    static const BranchFilter f(method_id::bcj_ppc, "bcj-ppc", "BCJ PowerPC",
                                "PowerPC big-endian executables (B and BL instructions)",
                                z7_BranchConv_PPC_Enc, z7_BranchConv_PPC_Dec);
    return f;
}
const BlockMethod& bcj_sparc() {
    static const BranchFilter f(method_id::bcj_sparc, "bcj-sparc", "BCJ SPARC",
                                "SPARC executables (CALL instructions)", z7_BranchConv_SPARC_Enc,
                                z7_BranchConv_SPARC_Dec);
    return f;
}
const BlockMethod& bcj_ia64() {
    static const BranchFilter f(method_id::bcj_ia64, "bcj-ia64", "BCJ IA-64",
                                "IA-64 executables (branch instructions in 16-byte bundles)",
                                z7_BranchConv_IA64_Enc, z7_BranchConv_IA64_Dec);
    return f;
}
const BlockMethod& endian_swap() {
    static const EndianSwapFilter f;
    return f;
}

} // namespace packer::codecs
