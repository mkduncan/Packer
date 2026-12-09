// LZ4 block codec (raw LZ4 block format, no frame) via the reference library.
// Level 1 uses the fast compressor with an acceleration factor; levels 2-12
// use LZ4HC (2 = "mid", 3-9 hash chain, 10-12 optimal parsing). Both produce
// the same block format, decoded by LZ4_decompress_safe*. Dictionaries /
// delta bases are passed as a prefix (the last 64 KiB are referenced).
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#define LZ4_HC_STATIC_LINKING_ONLY
#include <limits>
#include <lz4.h>
#include <lz4hc.h>
#include <memory>

namespace packer::codecs {
namespace {

enum : std::size_t { p_level, p_acceleration };

constexpr ParamSpec kParams[] = {
    {.key = "level",
     .label = "Level",
     .help = "1 = fast mode (LZ4 default compressor); 2-12 = high-compression mode (LZ4HC): 2 mid, 3-9 hash "
             "chain, "
             "10-12 optimal parsing. Decoding speed is the same for every level.",
     .min = 1,
     .max = LZ4HC_CLEVEL_MAX,
     .def = 1,
     .stored = true},
    {.key = "acceleration",
     .label = "Fast-mode acceleration",
     .help = "Fast mode only: higher values compress faster and less (1 = default).",
     .min = 1,
     .max = 65537,
     .def = 1,
     .stored = false},
};

struct StreamDeleter {
    void operator()(LZ4_stream_t* s) const noexcept { LZ4_freeStream(s); }
};
struct StreamHCDeleter {
    void operator()(LZ4_streamHC_t* s) const noexcept { LZ4_freeStreamHC(s); }
};

int as_int(std::size_t n) {
    return static_cast<int>(n);
}

class Lz4Codec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::lz4,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "lz4",
            .display_name = "LZ4",
            .family = "LZ77 (byte-oriented, no entropy coding)",
            .library = "lz4 (reference implementation)",
            .library_version = LZ4_VERSION_STRING,
            .license = "BSD-2-Clause",
            .tier = Tier::core,
            .params = kParams,
            .speed_note =
                "fastest decode (several GB/s); fast mode encodes at hundreds of MB/s, HC levels much slower",
            .memory_note = "decoder: output buffer only (64 KiB window)",
            .suitable_for = "speed-critical data, Fast Extraction profile, already-structured binary data",
            .decoder_note = "raw LZ4 block format (lz4 block spec); any LZ4 block decoder reads the payload",
            .stable_public_format = true,
            .raw_dictionary = true,
            .max_input = LZ4_MAX_INPUT_SIZE,
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (in.size() > LZ4_MAX_INPUT_SIZE)
            return make_error(ErrorCode::limit_exceeded, "lz4: block too large");
        Bytes out(static_cast<std::size_t>(LZ4_compressBound(as_int(in.size()))));
        static constexpr char kEmpty = 0;
        const char* src = in.empty() ? &kEmpty : reinterpret_cast<const char*>(in.data());
        char* dst = reinterpret_cast<char*>(out.data());
        const int level = static_cast<int>(p[p_level]);
        const char* dict =
            ctx.dependencies.empty() ? nullptr : reinterpret_cast<const char*>(ctx.dependencies[0].data());
        const int dict_size = ctx.dependencies.empty() ? 0 : dict_tail(ctx.dependencies[0].size());
        int n = 0;
        if (level <= 1) {
            std::unique_ptr<LZ4_stream_t, StreamDeleter> s(LZ4_createStream());
            if (!s)
                return make_error(ErrorCode::out_of_memory, "lz4: cannot create stream");
            if (dict_size)
                LZ4_loadDict(s.get(),
                             dict + (ctx.dependencies[0].size() - static_cast<std::size_t>(dict_size)),
                             dict_size);
            n = LZ4_compress_fast_continue(s.get(), src, dst, as_int(in.size()), as_int(out.size()),
                                           static_cast<int>(p[p_acceleration]));
        } else {
            std::unique_ptr<LZ4_streamHC_t, StreamHCDeleter> s(LZ4_createStreamHC());
            if (!s)
                return make_error(ErrorCode::out_of_memory, "lz4: cannot create HC stream");
            LZ4_resetStreamHC_fast(s.get(), level);
            if (dict_size)
                LZ4_loadDictHC(s.get(),
                               dict + (ctx.dependencies[0].size() - static_cast<std::size_t>(dict_size)),
                               dict_size);
            n = LZ4_compress_HC_continue(s.get(), src, dst, as_int(in.size()), as_int(out.size()));
        }
        if (n <= 0 && !in.empty())
            return make_error(ErrorCode::internal, "lz4: compression failed");
        out.resize(static_cast<std::size_t>(n));
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues&,
                  const BlockContext& ctx) const override {
        if (out.size() > LZ4_MAX_INPUT_SIZE ||
            in.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            return make_error(ErrorCode::corrupt, "lz4: block larger than the format allows");
        if (out.empty()) {
            // The encoder emits a single zero token for empty input.
            if (in.size() == 1 && in[0] == 0)
                return {};
            return make_error(ErrorCode::corrupt, "lz4: invalid empty block");
        }
        static constexpr char kEmpty = 0;
        const char* src = in.empty() ? &kEmpty : reinterpret_cast<const char*>(in.data());
        char* dst = reinterpret_cast<char*>(out.data());
        int n = 0;
        if (ctx.dependencies.empty()) {
            n = LZ4_decompress_safe(src, dst, as_int(in.size()), as_int(out.size()));
        } else {
            const auto& d = ctx.dependencies[0];
            const int ds = dict_tail(d.size());
            const char* dp =
                ds ? reinterpret_cast<const char*>(d.data()) + (d.size() - static_cast<std::size_t>(ds))
                   : &kEmpty;
            n = LZ4_decompress_safe_usingDict(src, dst, as_int(in.size()), as_int(out.size()), dp, ds);
        }
        if (n < 0)
            return make_error(ErrorCode::corrupt, "lz4: malformed block");
        if (static_cast<std::size_t>(n) != out.size())
            return make_error(ErrorCode::corrupt, "lz4: block smaller than the recorded size");
        return {};
    }

    std::uint64_t decode_memory(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size + 4096;
    }

private:
    // LZ4 references at most the last 64 KiB of a dictionary.
    static int dict_tail(std::size_t n) { return static_cast<int>(std::min<std::size_t>(n, 64u << 10)); }
};

} // namespace

const BlockMethod& lz4() {
    static const Lz4Codec c;
    return c;
}

} // namespace packer::codecs
