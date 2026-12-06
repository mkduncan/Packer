// Snappy block codec (raw Snappy format: varint length + elements) via the
// reference library. Snappy has no tuning parameters in its raw API.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <limits>
#include <snappy.h>

namespace packer::codecs {
namespace {

#define PACKER_STR2(x) #x
#define PACKER_STR(x) PACKER_STR2(x)

class SnappyCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::snappy,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "snappy",
            .display_name = "Snappy",
            .family = "LZ77 (byte-oriented, no entropy coding)",
            .library = "snappy (Google)",
            .library_version =
                PACKER_STR(SNAPPY_MAJOR) "." PACKER_STR(SNAPPY_MINOR) "." PACKER_STR(SNAPPY_PATCHLEVEL),
            .license = "BSD-3-Clause",
            .tier = Tier::core,
            .params = {},
            .speed_note = "very fast encode and decode; lower ratio than LZ4 HC or zstd",
            .memory_note = "decoder: output buffer only",
            .suitable_for = "low-latency compression of moderately compressible data",
            .decoder_note =
                "raw Snappy format (format_description.txt); any Snappy decoder reads the payload",
            .stable_public_format = true,
            .max_input = std::numeric_limits<std::uint32_t>::max(),
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues&, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "snappy: dictionaries are not supported");
        if (in.size() > std::numeric_limits<std::uint32_t>::max())
            return make_error(ErrorCode::limit_exceeded, "snappy: block too large");
        Bytes out(snappy::MaxCompressedLength(in.size()));
        std::size_t n = 0;
        snappy::RawCompress(reinterpret_cast<const char*>(in.data()), in.size(),
                            reinterpret_cast<char*>(out.data()), &n);
        out.resize(n);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues&,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "snappy: unexpected dictionary reference");
        const char* src = reinterpret_cast<const char*>(in.data());
        std::size_t n = 0;
        if (!snappy::GetUncompressedLength(src, in.size(), &n))
            return make_error(ErrorCode::corrupt, "snappy: malformed length header");
        if (n != out.size())
            return make_error(ErrorCode::corrupt, "snappy: length differs from the recorded size");
        // An empty block is the one-byte length header alone, as the encoder
        // writes it. Snappy is not called for it: with no output buffer, its
        // writer computes offsets from a null pointer for any tags that
        // follow (UndefinedBehaviorSanitizer, D-0052).
        if (n == 0) {
            if (in.size() != 1)
                return make_error(ErrorCode::corrupt, "snappy: malformed data");
            return {};
        }
        if (!snappy::RawUncompress(src, in.size(), reinterpret_cast<char*>(out.data())))
            return make_error(ErrorCode::corrupt, "snappy: malformed data");
        return {};
    }

    std::uint64_t decode_memory(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size + 4096;
    }
};

} // namespace

const BlockMethod& snappy() {
    static const SnappyCodec c;
    return c;
}

} // namespace packer::codecs
