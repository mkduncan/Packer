// DEFLATE block codec (raw RFC 1951 stream, no zlib/gzip wrapper) via
// libdeflate. Levels 0-12: 1-9 match zlib's range, 10-12 use optimal parsing.
// The payload is ordinary DEFLATE, so any inflater (zlib, libdeflate) decodes it.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <libdeflate.h>
#include <limits>
#include <memory>

namespace packer::codecs {
namespace {

constexpr ParamSpec kParams[] = {
    {.key = "level",
     .label = "Level",
     .help = "0 = stored blocks, 1-9 = zlib-like levels, 10-12 = optimal parsing (much slower, slightly "
             "smaller).",
     .min = 0,
     .max = 12,
     .def = 6,
     .stored = true},
};

struct CompressorDeleter {
    void operator()(libdeflate_compressor* c) const noexcept { libdeflate_free_compressor(c); }
};
struct DecompressorDeleter {
    void operator()(libdeflate_decompressor* d) const noexcept { libdeflate_free_decompressor(d); }
};

class DeflateCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::deflate,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "deflate",
            .display_name = "DEFLATE",
            .family = "LZ77 + Huffman",
            .library = "libdeflate",
            .library_version = LIBDEFLATE_VERSION_STRING,
            .license = "MIT",
            .tier = Tier::core,
            .params = kParams,
            .speed_note =
                "fast decode (~1 GB/s); encode from hundreds of MB/s (level 1) to a few MB/s (level 12)",
            .memory_note = "decoder: 32 KiB window plus tables (~10 KiB)",
            .suitable_for = "maximum decoder compatibility; text and structured data",
            .decoder_note = "raw DEFLATE (RFC 1951); every inflater reads the payload",
            .stable_public_format = true,
            .max_input = std::numeric_limits<std::uint32_t>::max(),
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "deflate: dictionaries are not supported");
        std::unique_ptr<libdeflate_compressor, CompressorDeleter> c(
            libdeflate_alloc_compressor(static_cast<int>(p[0])));
        if (!c)
            return make_error(ErrorCode::out_of_memory, "deflate: cannot create compressor");
        Bytes out(libdeflate_deflate_compress_bound(c.get(), in.size()));
        static constexpr std::uint8_t kEmpty = 0;
        const void* src = in.empty() ? &kEmpty : in.data();
        const std::size_t n = libdeflate_deflate_compress(c.get(), src, in.size(), out.data(), out.size());
        if (n == 0)
            return make_error(ErrorCode::internal, "deflate: compression failed");
        out.resize(n);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues&,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "deflate: unexpected dictionary reference");
        std::unique_ptr<libdeflate_decompressor, DecompressorDeleter> d(libdeflate_alloc_decompressor());
        if (!d)
            return make_error(ErrorCode::out_of_memory, "deflate: cannot create decompressor");
        std::size_t used = 0, produced = 0;
        static constexpr std::uint8_t kEmpty = 0;
        std::uint8_t dummy_out = 0;
        const void* src = in.empty() ? &kEmpty : in.data();
        void* dst = out.empty() ? &dummy_out : out.data();
        const auto r =
            libdeflate_deflate_decompress_ex(d.get(), src, in.size(), dst, out.size(), &used, &produced);
        if (r == LIBDEFLATE_INSUFFICIENT_SPACE)
            return make_error(ErrorCode::corrupt, "deflate: stream larger than the recorded size");
        if (r != LIBDEFLATE_SUCCESS)
            return make_error(ErrorCode::corrupt, "deflate: malformed stream");
        if (produced != out.size())
            return make_error(ErrorCode::corrupt, "deflate: stream smaller than the recorded size");
        if (used != in.size())
            return make_error(ErrorCode::corrupt, "deflate: trailing data after the stream");
        return {};
    }

    std::uint64_t decode_memory(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size + (64u << 10);
    }
};

} // namespace

void init_libdeflate_dispatch() noexcept {
    // libdeflate resolves decompress_impl, crc32_impl, adler32_impl, and
    // libdeflate_*_cpu_features lazily via non-atomic volatile globals on the
    // first call. Warm them once under C++11 thread-safe static initialization
    // before any worker threads decode concurrently.
    static const bool initialized = [] {
        static constexpr std::uint8_t kZero = 0;
        static constexpr std::uint8_t kEmptyDeflate[2] = {0x03, 0x00};
        (void)libdeflate_crc32(0, &kZero, 1);
        (void)libdeflate_adler32(1, &kZero, 1);
        if (std::unique_ptr<libdeflate_decompressor, DecompressorDeleter> d(libdeflate_alloc_decompressor());
            d) {
            std::uint8_t dummy_out = 0;
            std::size_t used = 0, produced = 0;
            (void)libdeflate_deflate_decompress_ex(d.get(), kEmptyDeflate, sizeof(kEmptyDeflate), &dummy_out,
                                                   0, &used, &produced);
        }
        return true;
    }();
    (void)initialized;
}

const BlockMethod& deflate() {
    static const DeflateCodec c = [] {
        init_libdeflate_dispatch();
        return DeflateCodec{};
    }();
    return c;
}

} // namespace packer::codecs
