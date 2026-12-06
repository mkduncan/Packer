// LZFSE block codec: Apple's LZFSE format (LZ77 with finite-state entropy
// coding; LZVN for inputs under 4 KiB, raw blocks when nothing is gained),
// via the reference library. The payload is a complete LZFSE stream, as
// lzfse_encode_buffer() writes it and Apple's Compression framework reads it.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <limits>
#include <lzfse/lzfse.h>

extern "C" int packer_lzfse_decode(std::uint8_t* dst, std::size_t dst_size, const std::uint8_t* src,
                                   std::size_t src_size, void* scratch, std::size_t* written,
                                   std::size_t* read);

namespace packer::codecs {
namespace {

// The status lzfse_decode() returns after the end-of-stream block
// (LZFSE_STATUS_OK in lzfse_internal.h).
constexpr int kDecodedToTheEnd = 0;

class LzfseCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::lzfse,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "lzfse",
            .display_name = "LZFSE",
            .family = "LZ77 + finite-state entropy",
            .library = "lzfse (Apple)",
            .library_version = "1.0",
            .license = "BSD-3-Clause",
            .tier = Tier::extended,
            .params = {},
            .speed_note = "fast encode and decode, between LZ4 and zstd's middle levels",
            .memory_note = "decoder: output buffer plus about 50 KiB of state",
            .suitable_for = "fast compression with a ratio near zlib's, data exchanged with Apple platforms",
            .decoder_note = "LZFSE stream (reference implementation, Apple Compression framework)",
            // Apple's library is the only implementation; the format has no
            // published specification.
            .stable_public_format = false,
            .max_input = std::numeric_limits<std::uint32_t>::max() - 1,
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues&, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "lzfse: dictionaries are not supported");
        if (in.size() >= std::numeric_limits<std::uint32_t>::max())
            return make_error(ErrorCode::limit_exceeded, "lzfse: block too large");
        Bytes scratch(lzfse_encode_scratch_size());
        // Room for the encoder's fallback, one raw block: 8 header bytes,
        // the data, and the 4-byte end-of-stream marker.
        Bytes out(in.size() + 12);
        const std::uint8_t none = 0;
        const std::size_t n = lzfse_encode_buffer(out.data(), out.size(), in.empty() ? &none : in.data(),
                                                  in.size(), scratch.data());
        if (n == 0)
            return make_error(ErrorCode::internal, "lzfse: compression failed");
        out.resize(n);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues&,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "lzfse: unexpected dictionary reference");
        Bytes scratch(lzfse_decode_scratch_size());
        // Never null pointers, which the library would offset.
        std::uint8_t none_out = 0;
        const std::uint8_t none_in = 0;
        std::size_t written = 0, read = 0;
        const int status = packer_lzfse_decode(out.empty() ? &none_out : out.data(), out.size(),
                                               in.empty() ? &none_in : in.data(), in.size(), scratch.data(),
                                               &written, &read);
        if (status != kDecodedToTheEnd) {
            if (written == out.size())
                return make_error(ErrorCode::corrupt, "lzfse: stream larger than the recorded size");
            return make_error(ErrorCode::corrupt, "lzfse: malformed or truncated stream");
        }
        if (written != out.size())
            return make_error(ErrorCode::corrupt, "lzfse: stream smaller than the recorded size");
        if (read != in.size())
            return make_error(ErrorCode::corrupt, "lzfse: trailing data after the stream");
        return {};
    }

    // A fixed bound, so the recorded value does not depend on the build's
    // layout of the library's decoder state (47368 bytes on x64).
    std::uint64_t decode_memory(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size + (64u << 10);
    }
};

} // namespace

const BlockMethod& lzfse() {
    static const LzfseCodec c;
    return c;
}

} // namespace packer::codecs
