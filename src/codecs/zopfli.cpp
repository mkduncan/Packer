// Zopfli block codec: raw DEFLATE (RFC 1951) written by Google's Zopfli
// encoder, which searches far longer than zlib or libdeflate for a smaller
// stream. The payload is ordinary DEFLATE, decoded here by libdeflate like the
// deflate codec's; any inflater reads it.
#include "codecs/codecs.hpp"
#include "codecs/zopfli_oom.h"
#include "registry/method_ids.hpp"

#include <cstdlib>
#include <libdeflate.h>
#include <limits>
#include <memory>
#include <zopfli/deflate.h>

namespace packer::codecs {
namespace {

// Up to this size the input is written as one DEFLATE block: Zopfli's search
// for block boundaries costs a near-fixed 0.1-0.7 s there for 0-0.7% (D-0059).
constexpr std::size_t kMaxUnsplit = 16u << 10;

constexpr ParamSpec kParams[] = {
    {.key = "iterations",
     .label = "Iterations",
     .help = "Optimization passes per block (Zopfli's default 15, the maximum): time grows with the count; "
             "more than 15 saved 0.01-0.2%.",
     .min = 1,
     .max = 15,
     .def = 15,
     .stored = true},
};

struct DecompressorDeleter {
    void operator()(libdeflate_decompressor* d) const noexcept { libdeflate_free_decompressor(d); }
};

class ZopfliCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::zopfli,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "zopfli",
            .display_name = "Zopfli (DEFLATE)",
            .family = "LZ77 + Huffman (exhaustive DEFLATE encoder)",
            .library = "Zopfli; libdeflate decodes",
            .library_version = "1.0.3",
            .license = "Apache-2.0",
            .tier = Tier::extended,
            .params = kParams,
            .speed_note = "very slow encode (about 1 MB/s or less); decode as fast as DEFLATE",
            .memory_note = "decoder: 32 KiB window plus tables (~10 KiB); encoder: 20-40 MB per thread",
            .suitable_for = "DEFLATE output a few percent smaller than zlib level 9, read by every inflater",
            .decoder_note = "raw DEFLATE (RFC 1951); every inflater reads the payload",
            .stable_public_format = true,
            .max_input = std::numeric_limits<std::uint32_t>::max(),
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "zopfli: dictionaries are not supported");
        ZopfliOptions o;
        ZopfliInitOptions(&o);
        o.numiterations = static_cast<int>(p[0]);
        o.blocksplitting = in.size() > kMaxUnsplit;
        unsigned char bp = 0;
        unsigned char* out = nullptr;
        std::size_t size = 0;
        static constexpr unsigned char kEmpty = 0;
        if (packer_zopfli_deflate(&o, 2, 1, in.empty() ? &kEmpty : in.data(), in.size(), &bp, &out, &size,
                                  nullptr, nullptr) != 1)
            return make_error(ErrorCode::out_of_memory, "zopfli: out of memory");
        const std::unique_ptr<unsigned char, decltype(&std::free)> owned(out, &std::free);
        if (!out)
            return make_error(ErrorCode::internal, "zopfli: compression failed");
        return Bytes(out, out + size);
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues&,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "zopfli: unexpected dictionary reference");
        std::unique_ptr<libdeflate_decompressor, DecompressorDeleter> d(libdeflate_alloc_decompressor());
        if (!d)
            return make_error(ErrorCode::out_of_memory, "zopfli: cannot create decompressor");
        std::size_t used = 0, produced = 0;
        static constexpr std::uint8_t kEmpty = 0;
        std::uint8_t dummy_out = 0;
        const void* src = in.empty() ? &kEmpty : in.data();
        void* dst = out.empty() ? &dummy_out : out.data();
        const auto r =
            libdeflate_deflate_decompress_ex(d.get(), src, in.size(), dst, out.size(), &used, &produced);
        if (r == LIBDEFLATE_INSUFFICIENT_SPACE)
            return make_error(ErrorCode::corrupt, "zopfli: stream larger than the recorded size");
        if (r != LIBDEFLATE_SUCCESS)
            return make_error(ErrorCode::corrupt, "zopfli: malformed stream");
        if (produced != out.size())
            return make_error(ErrorCode::corrupt, "zopfli: stream smaller than the recorded size");
        if (used != in.size())
            return make_error(ErrorCode::corrupt, "zopfli: trailing data after the stream");
        return {};
    }

    std::uint64_t decode_memory(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size + (64u << 10);
    }
};

} // namespace

const BlockMethod& zopfli() {
    static const ZopfliCodec c = [] {
        init_libdeflate_dispatch();
        return ZopfliCodec{};
    }();
    return c;
}

} // namespace packer::codecs
