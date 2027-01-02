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

#include <algorithm>
#include <bit>
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <memory>
#include <string>

namespace packer::codecs {
namespace {

enum : std::size_t { p_quality, p_lgwin, p_mode, p_npostfix, p_ndirect };

constexpr std::string_view kModes[] = {"generic", "text (UTF-8)", "font (WOFF 2.0)", "by content"};
constexpr std::int64_t kMaxPostfix = 3; // BROTLI_MAX_NPOSTFIX, which no public header has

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
     .help = "Sliding window as a power of two (10-30). Windows 10-24 write standard RFC 7932 streams; 25-30 "
             "enable "
             "Large Window Brotli (up to 1 GiB). Qualities 0 and 1 always use at least 18.",
     .min = BROTLI_MIN_WINDOW_BITS,
     .max = BROTLI_LARGE_MAX_WINDOW_BITS,
     .def = BROTLI_DEFAULT_WINDOW,
     .stored = true},
    {.key = "mode",
     .label = "Input mode",
     .help =
         "What the encoder is told of its input. By content: 'font' for fonts, else 'generic'. 'font' sets "
         "how distances are coded, from quality 4 on. 'text' changes nothing in this version of Brotli: "
         "it finds out by itself whether its input is text.",
     .min = 0,
     .max = 3,
     .def = 3,
     .stored = true,
     .choices = kModes,
     .general = 0},
    {.key = "npostfix",
     .label = "Distance postfix bits",
     .help =
         "Codes apart the lowest 0-3 bits of a distance, for data made of units of 2, 4, or 8 bytes. -1 = "
         "by content. Qualities 4-9 use it; 10 and 11 find the best value themselves, and so does 'font'.",
     .min = -1,
     .max = kMaxPostfix,
     .def = -1,
     .stored = false,
     .general = 0},
    {.key = "ndirect",
     .label = "Direct distances",
     .help =
         "So many of the shortest distances get a code of their own: a multiple of 2^n, at most 15 x 2^n, "
         "with n distance postfix bits. -1 = by content. Qualities 4-9 use it, as with the postfix bits.",
     .min = -1,
     .max = 15 << kMaxPostfix,
     .def = -1,
     .stored = false,
     .general = 0},
};

struct EncoderDeleter {
    void operator()(BrotliEncoderState* s) const noexcept { BrotliEncoderDestroyInstance(s); }
};
struct PreparedDictDeleter {
    void operator()(BrotliEncoderPreparedDictionary* d) const noexcept {
        BrotliEncoderDestroyPreparedDictionary(d);
    }
};
struct DecoderDeleter {
    void operator()(BrotliDecoderState* s) const noexcept { BrotliDecoderDestroyInstance(s); }
};

int effective_window(const ParamValues& p) {
    int w = static_cast<int>(p[p_lgwin]);
    if (p[p_quality] <= 2 && w > BROTLI_MAX_WINDOW_BITS)
        w = BROTLI_MAX_WINDOW_BITS;
    return p[p_quality] <= 1 ? std::max(w, 18) : w;
}

// Window bits declared by a stream header (RFC 7932 section 9.1, or Large
// Window Brotli 0x11 + 6-bit WBITS), or -1.
int stream_window(ByteSpan in, bool& large) {
    large = false;
    if (in.empty())
        return -1;
    const unsigned b = in[0];
    if ((b & 1u) == 0)
        return 16;
    if (const unsigned n = (b >> 1) & 7u; n != 0)
        return static_cast<int>(17 + n);
    const unsigned m = (b >> 4) & 7u;
    if (m == 1) {
        if ((b & 0x80u) != 0 || in.size() < 2)
            return -1;
        const int w = static_cast<int>(in[1] & 0x3Fu);
        if (w < BROTLI_MIN_WINDOW_BITS || w > BROTLI_LARGE_MAX_WINDOW_BITS)
            return -1;
        large = true;
        return w;
    }
    return m != 0 ? static_cast<int>(8 + m) : 17;
}

class BrotliCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const std::string version = [] {
            const std::uint32_t v = BrotliDecoderVersion(); // 0xMMMmmmppp
            return std::to_string(v >> 24) + "." + std::to_string((v >> 12) & 0xFFF) + "." +
                   std::to_string(v & 0xFFF);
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
            .memory_note = "decoder: up to 1.5 x 2^lgwin during ring-buffer growth plus ~4 MiB of tables",
            .suitable_for = "text, markup, source code, JSON, web assets, fonts",
            .decoder_note =
                "RFC 7932 stream (lgwin <= 24) or Large Window Brotli (lgwin 25-30); raw prefix dictionary "
                "when a block dependency is recorded",
            .stable_public_format = true,
            .raw_dictionary = true,
            .max_input = 1ull << 31,
        };
        return i;
    }

    Status check_params(const ParamValues& p) const override {
        const auto postfix = settled(kParams[p_npostfix], p[p_npostfix]);
        const auto direct = settled(kParams[p_ndirect], p[p_ndirect]);
        const auto step = std::int64_t{1} << postfix;
        if (direct > 15 * step || direct % step != 0)
            return make_error(ErrorCode::invalid_argument,
                              "ndirect must be a multiple of 2^npostfix and at most 15 x 2^npostfix");
        return {};
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        PACKER_TRY_STATUS(check_params(p));
        if (ctx.dependencies.size() > 1)
            return make_error(ErrorCode::invalid_argument,
                              "brotli: at most one raw dictionary dependency is supported");
        constexpr std::size_t kMaxDictBytes = (std::size_t{1} << 30) - 1;
        if (!ctx.dependencies.empty() && ctx.dependencies[0].size() > kMaxDictBytes)
            return make_error(ErrorCode::invalid_argument,
                              "brotli: raw dictionary exceeds 2^30 - 1 byte limit");
        CappedAllocator mem(UINT64_MAX);
        std::unique_ptr<BrotliEncoderState, EncoderDeleter> s(
            BrotliEncoderCreateInstance(&CappedAllocator::alloc_cb, &CappedAllocator::free_cb, &mem));
        if (!s)
            return make_error(ErrorCode::out_of_memory, "brotli: cannot create encoder");
        const BrotliEncoderMode modes[] = {BROTLI_MODE_GENERIC, BROTLI_MODE_TEXT, BROTLI_MODE_FONT};
        const bool has_dict = !ctx.dependencies.empty() && !ctx.dependencies[0].empty();
        // Brotli's compound-dictionary matchers run at quality >= 5; quality is
        // encoder-only and does not change the RFC 7932 decoder contract.
        const std::uint32_t quality =
            has_dict ? std::max<std::uint32_t>(5u, static_cast<std::uint32_t>(p[p_quality]))
                     : static_cast<std::uint32_t>(p[p_quality]);
        const std::uint32_t lgwin = static_cast<std::uint32_t>(effective_window(p));
        if (lgwin > BROTLI_MAX_WINDOW_BITS &&
            !BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_LARGE_WINDOW, 1u))
            return make_error(ErrorCode::invalid_argument, "brotli: cannot enable large window");
        if (!BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_QUALITY, quality) ||
            !BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_LGWIN, lgwin) ||
            !BrotliEncoderSetParameter(s.get(), BROTLI_PARAM_MODE,
                                       modes[settled(kParams[p_mode], p[p_mode])]) ||
            !BrotliEncoderSetParameter(
                s.get(), BROTLI_PARAM_NPOSTFIX,
                static_cast<std::uint32_t>(settled(kParams[p_npostfix], p[p_npostfix]))) ||
            !BrotliEncoderSetParameter(
                s.get(), BROTLI_PARAM_NDIRECT,
                static_cast<std::uint32_t>(settled(kParams[p_ndirect], p[p_ndirect]))) ||
            !BrotliEncoderSetParameter(
                s.get(), BROTLI_PARAM_SIZE_HINT,
                static_cast<std::uint32_t>(std::min<std::size_t>(in.size(), 1u << 30))))
            return make_error(ErrorCode::invalid_argument, "brotli: invalid parameters");
        std::unique_ptr<BrotliEncoderPreparedDictionary, PreparedDictDeleter> dict;
        if (has_dict) {
            const ByteSpan dep = ctx.dependencies[0];
            dict.reset(BrotliEncoderPrepareDictionary(BROTLI_SHARED_DICTIONARY_RAW, dep.size(), dep.data(),
                                                      static_cast<int>(quality), &CappedAllocator::alloc_cb,
                                                      &CappedAllocator::free_cb, &mem));
            if (mem.out_of_memory())
                return make_error(ErrorCode::out_of_memory, "brotli: out of memory");
            if (!dict || !BrotliEncoderAttachPreparedDictionary(s.get(), dict.get()))
                return make_error(ErrorCode::internal, "brotli: cannot attach dictionary");
        }
        Bytes out(BrotliEncoderMaxCompressedSize(in.size()) + 1024);
        std::size_t avail_in = in.size(), avail_out = out.size();
        const std::uint8_t* next_in = in.data();
        std::uint8_t* next_out = out.data();
        const bool finished = BrotliEncoderCompressStream(s.get(), BROTLI_OPERATION_FINISH, &avail_in,
                                                          &next_in, &avail_out, &next_out, nullptr) &&
                              BrotliEncoderIsFinished(s.get());
        if (mem.out_of_memory())
            return make_error(ErrorCode::out_of_memory, "brotli: out of memory");
        if (!finished)
            return make_error(ErrorCode::internal, "brotli: compression failed");
        out.resize(out.size() - avail_out);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (ctx.dependencies.size() > 1)
            return make_error(ErrorCode::corrupt, "brotli: too many dictionary references");
        constexpr std::size_t kMaxDictBytes = (std::size_t{1} << 30) - 1;
        if (!ctx.dependencies.empty() && ctx.dependencies[0].size() > kMaxDictBytes)
            return make_error(ErrorCode::corrupt, "brotli: raw dictionary exceeds 2^30 - 1 byte limit");
        bool large = false;
        const int w = stream_window(in, large);
        if (w < 0 || w > effective_window(p) || (large && effective_window(p) <= BROTLI_MAX_WINDOW_BITS))
            return make_error(ErrorCode::corrupt,
                              "brotli: stream window differs from the recorded parameters");
        CappedAllocator cap(decode_memory(p, out.size()) - out.size());
        std::unique_ptr<BrotliDecoderState, DecoderDeleter> s(
            BrotliDecoderCreateInstance(&CappedAllocator::alloc_cb, &CappedAllocator::free_cb, &cap));
        if (!s)
            return make_error(ErrorCode::out_of_memory, "brotli: cannot create decoder");
        if (large && !BrotliDecoderSetParameter(s.get(), BROTLI_DECODER_PARAM_LARGE_WINDOW, 1u))
            return make_error(ErrorCode::corrupt, "brotli: cannot enable large-window decoder");
        if (!ctx.dependencies.empty() && !ctx.dependencies[0].empty()) {
            const ByteSpan dep = ctx.dependencies[0];
            if (!BrotliDecoderAttachDictionary(s.get(), BROTLI_SHARED_DICTIONARY_RAW, dep.size(), dep.data()))
                return make_error(cap.out_of_memory() ? ErrorCode::out_of_memory : ErrorCode::corrupt,
                                  "brotli: cannot attach dictionary");
        }
        std::size_t avail_in = in.size(), avail_out = out.size();
        const std::uint8_t* next_in = in.data();
        std::uint8_t* next_out = out.data();
        const auto r =
            BrotliDecoderDecompressStream(s.get(), &avail_in, &next_in, &avail_out, &next_out, nullptr);
        if (cap.exceeded())
            return make_error(ErrorCode::corrupt, "brotli: stream needs more memory than recorded");
        if (cap.out_of_memory())
            return make_error(ErrorCode::out_of_memory, "brotli: out of memory");
        switch (r) {
        case BROTLI_DECODER_RESULT_SUCCESS:
            if (avail_out != 0)
                return make_error(ErrorCode::corrupt, "brotli: stream smaller than the recorded size");
            if (avail_in != 0)
                return make_error(ErrorCode::corrupt, "brotli: trailing data after the stream");
            return {};
        case BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT:
            return make_error(ErrorCode::corrupt, "brotli: stream larger than the recorded size");
        case BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT:
            return make_error(ErrorCode::corrupt, "brotli: truncated stream");
        default:
            return make_error(ErrorCode::corrupt,
                              std::string("brotli: ") +
                                  BrotliDecoderErrorString(BrotliDecoderGetErrorCode(s.get())));
        }
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        // BrotliEnsureRingBuffer allocates the 2^w ring buffer before freeing
        // the previous 2^(w-1) meta-block ring buffer, peaking at 1.5 x 2^w.
        const std::uint64_t win = 1ull << effective_window(p);
        return raw_size + win + (win >> 1) + (4u << 20);
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        const std::uint64_t win = 1ull << effective_window(p);
        const std::uint64_t q = static_cast<std::uint64_t>(p[p_quality]);
        if (q >= 10) {
            // H10 binary-tree forest (8*win) + ring buffer (2*win) + input/output
            // buffers (2*raw_size) + metablock working set (commands/storage/Zopfli,
            // capped at Brotli's 16 MiB MaxMetablockSize).
            const std::uint64_t metablock = std::min<std::uint64_t>(raw_size, 16ull << 20);
            return win * 10 + raw_size * 2 + metablock * 2 + (24u << 20);
        }
        const std::uint64_t mult = q >= 5 ? 5u : 2u;
        return win * mult + raw_size * 2 + (8u << 20);
    }

    std::uint64_t dictionary_size(const ParamValues& p, std::uint64_t) const override {
        return 1ull << effective_window(p);
    }

    std::optional<ParamValues> limit_dictionary(const ParamValues& p, std::uint64_t raw_size,
                                                std::uint64_t max_bytes) const override {
        if (dictionary_size(p, raw_size) <= max_bytes)
            return p;
        ParamValues q = p;
        q[p_lgwin] = std::clamp<std::int64_t>(std::bit_width(max_bytes) - 1, BROTLI_MIN_WINDOW_BITS,
                                              BROTLI_LARGE_MAX_WINDOW_BITS);
        if (dictionary_size(q, raw_size) > max_bytes)
            return std::nullopt; // qualities 0-1 need 2^18
        return q;
    }

    std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw_size,
                                          std::uint64_t max_bytes) const override {
        if (encode_memory(p, raw_size) <= max_bytes)
            return p;
        const std::int64_t cur_w = effective_window(p);
        auto scan_w = [&](ParamValues q, std::int64_t lo) -> std::optional<ParamValues> {
            for (std::int64_t w = cur_w; w >= lo; --w) {
                q[p_lgwin] = w;
                if (encode_memory(q, raw_size) <= max_bytes)
                    return q;
            }
            return std::nullopt;
        };
        const std::int64_t orig_lo = p[p_quality] <= 1 ? 18 : BROTLI_MIN_WINDOW_BITS;
        if (auto q = scan_w(p, std::max<std::int64_t>(20, orig_lo)))
            return q;
        if (p[p_quality] > 9) {
            ParamValues q = p;
            q[p_quality] = 9;
            if (auto r = scan_w(q, 18))
                return r;
        }
        if (p[p_quality] > 4) {
            ParamValues q = p;
            q[p_quality] = 4;
            if (auto r = scan_w(q, BROTLI_MIN_WINDOW_BITS))
                return r;
        }
        if (auto q = scan_w(p, orig_lo))
            return q;
        return std::nullopt;
    }

    ParamValues reach_dependency(const ParamValues& p, std::uint64_t raw_size,
                                 std::uint64_t dep_size) const override {
        ParamValues q = p;
        const std::uint64_t span = raw_size + dep_size + 16;
        const std::int64_t need = std::clamp<std::int64_t>(
            span <= 1 ? BROTLI_MIN_WINDOW_BITS : static_cast<std::int64_t>(std::bit_width(span - 1)),
            BROTLI_MIN_WINDOW_BITS, BROTLI_LARGE_MAX_WINDOW_BITS);
        if (q[p_lgwin] < need)
            q[p_lgwin] = need;
        return q;
    }
};

} // namespace

const BlockMethod& brotli() {
    static const BrotliCodec c;
    return c;
}

} // namespace packer::codecs
