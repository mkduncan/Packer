// Brotli block codec (RFC 7932 stream) via the reference library.
// Stored parameters: quality (diagnostic), lgwin (bounds decoder memory),
// mode (diagnostic). The decoder checks the stream's window against the
// recorded one before decoding and runs under an allocation cap. The library
// is built with BROTLI_ENCODER_CLEANUP_ON_OOM (cmake/deps/brotli.cmake); when
// an allocation fails, the encoder can still report a finished stream, so the
// encoder's allocations are watched and any failure fails the encoding.
#include "codecs/alloc.hpp"
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <brotli/decode.h>
#include <brotli/encode.h>

#include <algorithm>
#include <bit>
#include <memory>
#include <string>

namespace packer::codecs {
namespace {

enum : std::size_t { p_quality, p_lgwin, p_mode };

constexpr std::string_view kModes[] = {"generic", "text (UTF-8)", "font (WOFF 2.0)"};

constexpr ParamSpec kParams[] = {
    {.key = "quality",
     .label = "Quality",
     .help = "0-11: higher is smaller and much slower to compress; decoding speed barely changes.",
     .min = BROTLI_MIN_QUALITY,
     .max = BROTLI_MAX_QUALITY,
     .def = 9,
     .stored = true},
    {.key = "lgwin",
     .label = "Window (log2)",
     .help = "Sliding window as a power of two (10-24). Larger windows find distant matches; the decoder needs up to "
             "this much memory. Qualities 0 and 1 always use at least 18.",
     .min = BROTLI_MIN_WINDOW_BITS,
     .max = BROTLI_MAX_WINDOW_BITS,
     .def = BROTLI_DEFAULT_WINDOW,
     .stored = true},
    {.key = "mode",
     .label = "Input mode",
     .help = "Tunes the encoder for the expected input: generic, UTF-8 text, or WOFF 2.0 font data.",
     .min = 0,
     .max = 2,
     .def = 0,
     .stored = true,
     .choices = kModes},
};

struct EncoderDeleter {
    void operator()(BrotliEncoderState* s) const noexcept { BrotliEncoderDestroyInstance(s); }
};
struct DecoderDeleter {
    void operator()(BrotliDecoderState* s) const noexcept { BrotliDecoderDestroyInstance(s); }
};

int effective_window(const ParamValues& p) {
    const int w = static_cast<int>(p[p_lgwin]);
    return p[p_quality] <= 1 ? std::max(w, 18) : w;
}

// Window bits declared by a stream header (RFC 7932 section 9.1), or -1.
int stream_window(ByteSpan in) {
    if (in.empty()) return -1;
    const unsigned b = in[0];
    if ((b & 1u) == 0) return 16;
    if (const unsigned n = (b >> 1) & 7u; n != 0) return static_cast<int>(17 + n);
    const unsigned m = (b >> 4) & 7u;
    if (m == 1) return -1; // large-window extension: not produced, not accepted
    return m != 0 ? static_cast<int>(8 + m) : 17;
}

class BrotliCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const std::string version = [] {
            const std::uint32_t v = BrotliDecoderVersion(); // 0xMMMmmmppp
            return std::to_string(v >> 24) + "." + std::to_string((v >> 12) & 0xFFF) + "." + std::to_string(v & 0xFFF);
        }();
        static const MethodInfo i{
            .id = method_id::brotli,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "brotli",
            .display_name = "Brotli",
            .family = "LZ77 + context-modeled Huffman, static dictionary",
            .library = "brotli (Google)",
            .library_version = version,
            .license = "MIT",
            .tier = Tier::core,
            .params = kParams,
            .speed_note = "fast decode (hundreds of MB/s); quality 10-11 encode is slow (around 1 MB/s)",
            .memory_note = "decoder: up to 2^lgwin window plus up to ~4 MiB of tables",
            .suitable_for = "text, markup, source code, JSON, web assets, fonts",
            .decoder_note = "RFC 7932 stream; any Brotli decoder reads the payload",
            .stable_public_format = true,
            .max_input = 1ull << 31,
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty()) return make_error(ErrorCode::invalid_argument, "brotli: dictionaries are not supported");
        CappedAllocator mem(UINT64_MAX);
        std::unique_ptr<BrotliEncoderState, EncoderDeleter> s(
            BrotliEncoderCreateInstance(&CappedAllocator::alloc_cb, &CappedAllocator::free_cb, &mem));
        if (!s) return make_error(ErrorCode::out_of_memory, "brotli: cannot create encoder");
        const BrotliEncoderMode modes[] = {BROTLI_MODE_GENERIC, BROTLI_MODE_TEXT, BROTLI_MODE_FONT};
        if (!BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_QUALITY, static_cast<std::uint32_t>(p[p_quality])) ||
            !BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_LGWIN, static_cast<std::uint32_t>(p[p_lgwin])) ||
            !BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_MODE, modes[p[p_mode]]) ||
            !BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_SIZE_HINT,
                                       static_cast<std::uint32_t>(std::min<std::size_t>(in.size(), 1u << 30))))
            return make_error(ErrorCode::invalid_argument, "brotli: invalid parameters");
        Bytes out(BrotliEncoderMaxCompressedSize(in.size()) + 1024);
        std::size_t avail_in = in.size(), avail_out = out.size();
        const std::uint8_t* next_in = in.data();
        std::uint8_t* next_out = out.data();
        const bool finished = BrotliEncoderCompressStream(s.get(), BROTLI_OPERATION_FINISH, &avail_in, &next_in,
                                                          &avail_out, &next_out, nullptr) &&
                              BrotliEncoderIsFinished(s.get());
        if (mem.out_of_memory()) return make_error(ErrorCode::out_of_memory, "brotli: out of memory");
        if (!finished) return make_error(ErrorCode::internal, "brotli: compression failed");
        out.resize(out.size() - avail_out);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty()) return make_error(ErrorCode::corrupt, "brotli: unexpected dictionary reference");
        const int w = stream_window(in);
        if (w < 0 || w > effective_window(p))
            return make_error(ErrorCode::corrupt, "brotli: stream window differs from the recorded parameters");
        CappedAllocator cap(decode_memory(p, out.size()) - out.size());
        std::unique_ptr<BrotliDecoderState, DecoderDeleter> s(
            BrotliDecoderCreateInstance(&CappedAllocator::alloc_cb, &CappedAllocator::free_cb, &cap));
        if (!s) return make_error(ErrorCode::out_of_memory, "brotli: cannot create decoder");
        std::size_t avail_in = in.size(), avail_out = out.size();
        const std::uint8_t* next_in = in.data();
        std::uint8_t* next_out = out.data();
        const auto r = BrotliDecoderDecompressStream(s.get(), &avail_in, &next_in, &avail_out, &next_out, nullptr);
        if (cap.exceeded()) return make_error(ErrorCode::corrupt, "brotli: stream needs more memory than recorded");
        if (cap.out_of_memory()) return make_error(ErrorCode::out_of_memory, "brotli: out of memory");
        switch (r) {
        case BROTLI_DECODER_RESULT_SUCCESS:
            if (avail_out != 0) return make_error(ErrorCode::corrupt, "brotli: stream smaller than the recorded size");
            if (avail_in != 0) return make_error(ErrorCode::corrupt, "brotli: trailing data after the stream");
            return {};
        case BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT:
            return make_error(ErrorCode::corrupt, "brotli: stream larger than the recorded size");
        case BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT:
            return make_error(ErrorCode::corrupt, "brotli: truncated stream");
        default:
            return make_error(ErrorCode::corrupt,
                              std::string("brotli: ") + BrotliDecoderErrorString(BrotliDecoderGetErrorCode(s.get())));
        }
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        return raw_size + (1ull << effective_window(p)) + (4u << 20);
    }

    std::uint64_t dictionary_size(const ParamValues& p, std::uint64_t) const override {
        return 1ull << effective_window(p);
    }

    std::optional<ParamValues> limit_dictionary(const ParamValues& p, std::uint64_t raw_size,
                                                std::uint64_t max_bytes) const override {
        if (dictionary_size(p, raw_size) <= max_bytes) return p;
        ParamValues q = p;
        q[p_lgwin] = std::clamp<std::int64_t>(std::bit_width(max_bytes) - 1, BROTLI_MIN_WINDOW_BITS, BROTLI_MAX_WINDOW_BITS);
        if (dictionary_size(q, raw_size) > max_bytes) return std::nullopt; // qualities 0-1 need 2^18
        return q;
    }
};

} // namespace

const BlockMethod& brotli() {
    static const BrotliCodec c;
    return c;
}

} // namespace packer::codecs
