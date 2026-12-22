// libbsc block codec (block-sorting: optional LZP, BWT or Schindler sort
// transform, QLFC entropy coding). The payload is one libbsc block (28-byte
// header with sizes and Adler-32 checksums, then data); an empty input is an
// empty payload. Multithreading and fast mode are not used, so the output
// depends only on the input and the parameters.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <libbsc/libbsc.h>
#include <mutex>

namespace packer::codecs {
namespace {

enum : std::size_t { p_sorter, p_coder, p_lzp_hash, p_lzp_min };

// ST7 and ST8 encoding exist only in libbsc's CUDA build, so they are not offered.
constexpr std::string_view kSorters[] = {"BWT (Burrows-Wheeler)", "ST3", "ST4", "ST5", "ST6"};
constexpr int kSorterIds[] = {LIBBSC_BLOCKSORTER_BWT, LIBBSC_BLOCKSORTER_ST3, LIBBSC_BLOCKSORTER_ST4,
                              LIBBSC_BLOCKSORTER_ST5, LIBBSC_BLOCKSORTER_ST6};
constexpr std::string_view kCoders[] = {"QLFC static", "QLFC adaptive", "QLFC fast"};
constexpr int kCoderIds[] = {LIBBSC_CODER_QLFC_STATIC, LIBBSC_CODER_QLFC_ADAPTIVE, LIBBSC_CODER_QLFC_FAST};

constexpr ParamSpec kParams[] = {
    {.key = "sorter",
     .label = "Block sorter",
     .help = "BWT sorts whole contexts (best ratio, slower encode); STn sorts by n preceding bytes (faster "
             "encode, "
             "slower decode for higher n).",
     .min = 0,
     .max = 4,
     .def = 0,
     .stored = true,
     .choices = kSorters},
    {.key = "coder",
     .label = "Entropy coder",
     .help = "Quantized local frequency coding: static (default), adaptive (better ratio, slower), or fast.",
     .min = 0,
     .max = 2,
     .def = 0,
     .stored = true,
     .choices = kCoders},
    {.key = "lzp_hash",
     .label = "LZP hash size (log2)",
     .help =
         "0 disables the LZP preprocessing pass; 10-28 enables it with a 2^n-entry hash table (removes long "
         "repeats before sorting).",
     .min = 0,
     .max = 28,
     .def = LIBBSC_DEFAULT_LZPHASHSIZE,
     .stored = true},
    {.key = "lzp_min_len",
     .label = "LZP minimum match",
     .help = "Shortest repeat the LZP pass replaces (4-255); ignored when LZP is disabled.",
     .min = 4,
     .max = 255,
     .def = LIBBSC_DEFAULT_LZPMINLEN,
     .stored = true},
};

constexpr int kFeatures = LIBBSC_FEATURE_NONE;

void init_once() {
    static std::once_flag once;
    std::call_once(once, [] { bsc_init(kFeatures); });
}

std::string bsc_error(int code) {
    switch (code) {
    case LIBBSC_BAD_PARAMETER:
        return "bad parameter";
    case LIBBSC_NOT_ENOUGH_MEMORY:
        return "not enough memory";
    case LIBBSC_NOT_SUPPORTED:
        return "not supported";
    case LIBBSC_UNEXPECTED_EOB:
        return "unexpected end of block";
    case LIBBSC_DATA_CORRUPT:
        return "data corrupt";
    default:
        return "error " + std::to_string(code);
    }
}

class BscCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::bsc,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "bsc",
            .display_name = "BSC",
            .family = "LZP + Burrows-Wheeler / sort transform + QLFC",
            .library = "libbsc",
            .library_version = LIBBSC_VERSION_STRING,
            .license = "Apache-2.0",
            .tier = Tier::core,
            .params = kParams,
            .speed_note = "encode ~20-60 MB/s, decode similar (symmetric); ST sorters encode faster",
            .memory_note = "about 6x the block size for encoding and decoding",
            .suitable_for = "large text, logs, source code, genomic and other highly redundant data",
            .decoder_note = "libbsc block format (28-byte header); requires libbsc 3.x to decode",
            .stable_public_format = false,
            .max_input = (1ull << 30),
        };
        return i;
    }

    Status check_params(const ParamValues& p) const override {
        if (p[p_lzp_hash] != 0 && p[p_lzp_hash] < 10)
            return make_error(ErrorCode::invalid_argument, "lzp_hash must be 0 (disabled) or 10..28");
        return {};
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "bsc: dictionaries are not supported");
        PACKER_TRY_STATUS(check_params(p));
        if (in.empty())
            return Bytes{};
        if (in.size() > info().max_input)
            return make_error(ErrorCode::limit_exceeded, "bsc: block too large");
        init_once();
        Bytes out(in.size() + LIBBSC_HEADER_SIZE);
        // libbsc disables LZP only when both values are zero.
        const int lzp_hash = static_cast<int>(p[p_lzp_hash]);
        const int lzp_min = lzp_hash ? static_cast<int>(p[p_lzp_min]) : 0;
        const int n = bsc_compress(in.data(), out.data(), static_cast<int>(in.size()), lzp_hash, lzp_min,
                                   kSorterIds[p[p_sorter]], kCoderIds[p[p_coder]], kFeatures);
        if (n < 0)
            return make_error(n == LIBBSC_NOT_ENOUGH_MEMORY ? ErrorCode::out_of_memory : ErrorCode::internal,
                              "bsc: " + bsc_error(n));
        out.resize(static_cast<std::size_t>(n));
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "bsc: unexpected dictionary reference");
        if (auto st = check_params(p); !st)
            return make_error(ErrorCode::corrupt, st.error().message);
        if (out.empty()) {
            if (in.empty())
                return {};
            return make_error(ErrorCode::corrupt, "bsc: data for an empty block");
        }
        if (in.size() < LIBBSC_HEADER_SIZE || in.size() > static_cast<std::size_t>(INT32_MAX) ||
            out.size() > info().max_input)
            return make_error(ErrorCode::corrupt, "bsc: invalid block size");
        init_once();
        int block_size = 0, data_size = 0;
        const int info_r = bsc_block_info(in.data(), LIBBSC_HEADER_SIZE, &block_size, &data_size, kFeatures);
        if (info_r != LIBBSC_NO_ERROR)
            return make_error(ErrorCode::corrupt, "bsc: " + bsc_error(info_r));
        if (static_cast<std::size_t>(block_size) != in.size())
            return make_error(ErrorCode::corrupt, "bsc: block length differs from the payload");
        if (static_cast<std::size_t>(data_size) != out.size())
            return make_error(ErrorCode::corrupt, "bsc: data size differs from the recorded size");
        // Bound LZP table allocation against the stored parameter before libbsc
        // allocates (4 << lzpHashSize) bytes (mode word sits at header offset 8).
        const std::uint32_t mode =
            static_cast<std::uint32_t>(in[8]) | (static_cast<std::uint32_t>(in[9]) << 8) |
            (static_cast<std::uint32_t>(in[10]) << 16) | (static_cast<std::uint32_t>(in[11]) << 24);
        const unsigned hdr_lzp_hash = (mode >> 16) & 0xFFu;
        const unsigned hdr_lzp_min = (mode >> 8) & 0xFFu;
        const auto stored_lzp_hash = static_cast<unsigned>(p[p_lzp_hash]);
        if (stored_lzp_hash == 0 ? (hdr_lzp_hash != 0 || hdr_lzp_min != 0) : (hdr_lzp_hash > stored_lzp_hash))
            return make_error(ErrorCode::corrupt,
                              "bsc: block LZP hash size exceeds the recorded lzp_hash parameter");
        const int r = bsc_decompress(in.data(), static_cast<int>(in.size()), out.data(),
                                     static_cast<int>(out.size()), kFeatures);
        if (r != LIBBSC_NO_ERROR)
            return make_error(r == LIBBSC_NOT_ENOUGH_MEMORY ? ErrorCode::out_of_memory : ErrorCode::corrupt,
                              "bsc: " + bsc_error(r));
        return {};
    }

    // The block transform covers the whole block.
    std::uint64_t dictionary_size(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size;
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        // Inverse transform and coder buffers (~5x block), LZP hash table when enabled.
        const std::uint64_t lzp = p[p_lzp_hash] ? (4ull << p[p_lzp_hash]) : 0;
        return raw_size + 6 * raw_size + lzp + (1u << 20);
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        const std::uint64_t lzp = p[p_lzp_hash] ? (4ull << p[p_lzp_hash]) : 0;
        return 7 * raw_size + lzp + (4u << 20);
    }

    std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw_size,
                                          std::uint64_t max_bytes) const override {
        if (encode_memory(p, raw_size) <= max_bytes)
            return p;
        if (p[p_lzp_hash] > 0) {
            ParamValues q = p;
            for (std::int64_t h = p[p_lzp_hash] - 1; h >= 10; --h) {
                q[p_lzp_hash] = h;
                if (encode_memory(q, raw_size) <= max_bytes)
                    return q;
            }
            q[p_lzp_hash] = 0;
            if (encode_memory(q, raw_size) <= max_bytes)
                return q;
        }
        return std::nullopt;
    }
};

} // namespace

const BlockMethod& bsc() {
    static const BscCodec c;
    return c;
}

} // namespace packer::codecs
