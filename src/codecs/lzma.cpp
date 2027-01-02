// Raw LZMA1 block codec via liblzma (XZ Utils) and the LZMA SDK (7-Zip).
// Payload: 5 property bytes (standard LZMA properties: 1 byte encoding lc, lp,
// and pb as (pb * 5 + lp) * 9 + lc, followed by the 32-bit little-endian
// dictionary size), then a raw LZMA1 stream terminated by its end-of-payload
// marker (EOPM). Unlike LZMA2, LZMA1 exposes independent literal-context (lc),
// literal-position (lp), and position (pb) modeling bits (lc + lp <= 4) with
// zero chunk-framing overhead, which often compresses structured binary, RISC
// machine code, and game asset tables more tightly when (lc=0, lp=2, pb=2) is
// explored.
#include "codecs/alloc.hpp"
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <cstring>
#include <lzma.h>
extern "C" {
#include <LzmaEnc.h>
}

#include <algorithm>
#include <bit>
#include <cstdlib>

namespace packer::codecs {
namespace {

enum : std::size_t { p_preset, p_extreme, p_dict_log, p_lc, p_lp, p_pb, p_mf, p_depth, p_nice, p_encoder };

constexpr std::int64_t kMaxNiceLen = 273;

constexpr std::string_view kMatchFinders[] = {"preset default",    "hc3 (hash chain)",  "hc4 (hash chain)",
                                              "bt2 (binary tree)", "bt3 (binary tree)", "bt4 (binary tree)"};
constexpr lzma_match_finder kMf[] = {LZMA_MF_BT4, LZMA_MF_HC3, LZMA_MF_HC4,
                                     LZMA_MF_BT2, LZMA_MF_BT3, LZMA_MF_BT4};
constexpr std::string_view kEncoders[] = {"liblzma (XZ Utils)", "LZMA SDK (7-Zip)"};

constexpr ParamSpec kParams[] = {
    {.key = "preset",
     .label = "Level (preset)",
     .help = "0-9 as in xz: sets dictionary size, match finder, and search effort. 6 is the default.",
     .min = 0,
     .max = 9,
     .def = 6,
     .stored = true},
    {.key = "extreme",
     .label = "Extreme",
     .help = "Spend more time searching for matches (xz -e) for a smaller result.",
     .min = 0,
     .max = 1,
     .def = 0,
     .stored = true},
    {.key = "dict_log",
     .label = "Dictionary size (log2)",
     .help = "0 = from the preset; otherwise 2^n bytes (12-30), capped to the block size.",
     .min = 0,
     .max = 30,
     .def = 0,
     .stored = true},
    {.key = "lc",
     .label = "Literal context bits (lc)",
     .help =
         "High bits of the previous byte that help to predict the next one (0-4, with lc + lp <= 4). -1 = "
         "by content; 3 where that says nothing. Text gains from 4.",
     .min = -1,
     .max = 4,
     .def = -1,
     .stored = true,
     .general = 3},
    {.key = "lp",
     .label = "Literal position bits (lp)",
     .help = "Bytes are predicted apart for each place within units of 2^lp bytes (0-4, with lc + lp <= 4). "
             "-1 = by content; 0 where that says nothing. Machine code of 4-byte instructions and tables of "
             "numbers gain from 2 or 3.",
     .min = -1,
     .max = 4,
     .def = -1,
     .stored = true,
     .general = 0},
    {.key = "pb",
     .label = "Position bits (pb)",
     .help = "Matches are coded apart for each place within units of 2^pb bytes (0-4). -1 = by content; 2 "
             "where that says nothing. Text, which has no such units, gains from 0.",
     .min = -1,
     .max = 4,
     .def = -1,
     .stored = true,
     .general = 2},
    {.key = "match_finder",
     .label = "Match finder",
     .help = "Hash chains are faster; binary trees find better matches. 'preset default' keeps the preset's "
             "choice.",
     .min = 0,
     .max = 5,
     .def = 0,
     .stored = false,
     .choices = kMatchFinders},
    {.key = "depth",
     .label = "Search depth",
     .help = "Maximum match-finder search depth; 0 = automatic from the match finder and nice length.",
     .min = 0,
     .max = 1000,
     .def = 0,
     .stored = false},
    {.key = "nice_len",
     .label = "Nice match length",
     .help = "Stop searching when a match this long is found (2-273); 0 = from the preset.",
     .min = 0,
     .max = kMaxNiceLen,
     .def = 0,
     .stored = false},
    {.key = "encoder",
     .label = "Encoder",
     .help =
         "Which encoder writes the stream: liblzma, or 7-Zip's from the LZMA SDK. Both write the same 5-byte "
         "properties + LZMA1 bitstream and liblzma decodes either.",
     .min = 0,
     .max = 1,
     .def = 0,
     .stored = true,
     .choices = kEncoders},
};

constexpr std::uint32_t kMinDict = LZMA_DICT_SIZE_MIN;

lzma_options_lzma options_for(const ParamValues& p) {
    lzma_options_lzma o;
    std::memset(&o, 0, sizeof(o));
    std::uint32_t preset = static_cast<std::uint32_t>(p[p_preset]);
    if (p[p_extreme])
        preset |= LZMA_PRESET_EXTREME;
    lzma_lzma_preset(&o, preset);
    if (p[p_dict_log])
        o.dict_size = 1u << p[p_dict_log];
    o.lc = static_cast<std::uint32_t>(settled(kParams[p_lc], p[p_lc]));
    o.lp = static_cast<std::uint32_t>(settled(kParams[p_lp], p[p_lp]));
    o.pb = static_cast<std::uint32_t>(settled(kParams[p_pb], p[p_pb]));
    if (p[p_mf])
        o.mf = kMf[p[p_mf]];
    if (p[p_depth])
        o.depth = static_cast<std::uint32_t>(p[p_depth]);
    if (p[p_nice])
        o.nice_len = static_cast<std::uint32_t>(p[p_nice]);
    return o;
}

std::uint32_t effective_dict(const ParamValues& p, std::uint64_t raw_size) {
    const std::uint32_t d = options_for(p).dict_size;
    const std::uint64_t fit = std::bit_ceil(std::max<std::uint64_t>(raw_size, kMinDict));
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(d, std::min<std::uint64_t>(fit, 1ull << 30)));
}

void* sdk_alloc(ISzAllocPtr, std::size_t n) {
    return std::malloc(n);
}
void sdk_free(ISzAllocPtr, void* p) {
    std::free(p);
}
const ISzAlloc kSdkAlloc = {sdk_alloc, sdk_free};

Result<Bytes> sdk_encode(ByteSpan in, const lzma_options_lzma& o) {
    CLzmaEncProps props;
    LzmaEncProps_Init(&props);
    props.dictSize = o.dict_size;
    props.lc = static_cast<int>(o.lc);
    props.lp = static_cast<int>(o.lp);
    props.pb = static_cast<int>(o.pb);
    props.algo = o.mode == LZMA_MODE_NORMAL ? 1 : 0;
    props.fb = static_cast<int>(o.nice_len);
    props.btMode = (o.mf & 0x10) ? 1 : 0;
    props.numHashBytes = static_cast<int>(o.mf & 0x0F);
    props.mc = o.depth;
    props.numThreads = 1;
    props.writeEndMark = 1;
    Bytes out(LZMA_PROPS_SIZE + in.size() + in.size() / 8 + 1024);
    SizeT props_size = LZMA_PROPS_SIZE;
    SizeT dest_len = out.size() - LZMA_PROPS_SIZE;
    const Byte none = 0;
    const SRes r =
        LzmaEncode(out.data() + LZMA_PROPS_SIZE, &dest_len, in.empty() ? &none : in.data(), in.size(), &props,
                   out.data(), &props_size, /*writeEndMark=*/1, nullptr, &kSdkAlloc, &kSdkAlloc);
    if (r == SZ_ERROR_MEM)
        return make_error(ErrorCode::out_of_memory, "lzma: out of memory");
    if (r != SZ_OK || props_size != LZMA_PROPS_SIZE)
        return make_error(ErrorCode::internal,
                          "lzma: compression failed (LZMA SDK " + std::to_string(r) + ")");
    out.resize(LZMA_PROPS_SIZE + dest_len);
    return out;
}

std::uint32_t read_le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

class LzmaCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::lzma,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "lzma",
            .display_name = "LZMA",
            .family = "LZ77 + range coding with tunable lc/lp/pb context models (LZMA1)",
            .library = "liblzma (XZ Utils); encoder also from the LZMA SDK (Igor Pavlov) 25.01",
            .library_version = LZMA_VERSION_STRING,
            .license = "0BSD AND LicenseRef-Public-Domain",
            .tier = Tier::core,
            .params = kParams,
            .speed_note = "decode ~50-140 MB/s; encode from ~20 MB/s (preset 0) to ~1-3 MB/s (preset 9e)",
            .memory_note = "decoder: dictionary size (up to 2^dict_log, at most the block) plus ~128 KiB",
            .suitable_for = "structured binary assets, RISC machine code, tables (with lc=0, lp=2), general "
                            "high-ratio blocks",
            .decoder_note =
                "5-byte LZMA properties header (lc/lp/pb + 32-bit LE dictionary size) + raw LZMA1 with EOPM",
            .stable_public_format = true,
            .max_input = 1ull << 30,
        };
        return i;
    }

    Status check_params(const ParamValues& p) const override {
        if (p[p_dict_log] != 0 && p[p_dict_log] < 12)
            return make_error(ErrorCode::invalid_argument, "dict_log must be 0 (from the preset) or 12..30");
        if (p[p_nice] == 1)
            return make_error(ErrorCode::invalid_argument, "nice_len must be 0 (from the preset) or 2..273");
        const lzma_options_lzma o = options_for(p);
        if (o.lc + o.lp > LZMA_LCLP_MAX)
            return make_error(ErrorCode::invalid_argument,
                              "lc + lp must be at most 4 (liblzma decoder limit)");
        const std::uint32_t need = o.mf == LZMA_MF_HC3 || o.mf == LZMA_MF_BT3 ? 3
                                   : o.mf == LZMA_MF_BT2                      ? 2
                                                                              : 4;
        if (o.nice_len < need)
            return make_error(ErrorCode::invalid_argument, "nice_len " + std::to_string(o.nice_len) +
                                                               " is below the match finder's minimum of " +
                                                               std::to_string(need));
        if (p[p_encoder] == 1 && o.nice_len < 5)
            return make_error(ErrorCode::invalid_argument, "the LZMA SDK encoder needs nice_len 5..273");
        return {};
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "lzma: dictionaries are not supported");
        PACKER_TRY_STATUS(check_params(p));
        lzma_options_lzma o = options_for(p);
        o.dict_size = effective_dict(p, in.size());
        if (p[p_encoder] == 1)
            return sdk_encode(in, o);
        lzma_filter filters[] = {{LZMA_FILTER_LZMA1, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
        std::uint32_t props_size = 0;
        if (lzma_properties_size(&props_size, filters) != LZMA_OK || props_size != 5)
            return make_error(ErrorCode::internal, "lzma: unexpected property size");
        Bytes out(5 + in.size() + in.size() / 8 + 1024);
        if (lzma_properties_encode(filters, out.data()) != LZMA_OK)
            return make_error(ErrorCode::internal, "lzma: cannot encode properties");
        std::size_t pos = 5;
        const std::uint8_t none = 0;
        const lzma_ret r = lzma_raw_buffer_encode(filters, nullptr, in.empty() ? &none : in.data(), in.size(),
                                                  out.data(), &pos, out.size());
        if (r != LZMA_OK)
            return make_error((r == LZMA_MEM_ERROR || r == LZMA_MEMLIMIT_ERROR) ? ErrorCode::out_of_memory
                                                                                : ErrorCode::internal,
                              "lzma: compression failed (" + std::to_string(r) + ")");
        out.resize(pos);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "lzma: unexpected dictionary reference");
        if (in.size() < 5)
            return make_error(ErrorCode::corrupt, "lzma: missing 5-byte property header");
        if (in[0] >= 9 * 5 * 5)
            return make_error(ErrorCode::corrupt, "lzma: invalid lc/lp/pb property byte");
        const unsigned lc = in[0] % 9;
        const unsigned lp = (in[0] / 9) % 5;
        const unsigned pb = in[0] / 45;
        const lzma_options_lzma recorded = options_for(p);
        if (lc + lp > 4 || lc != recorded.lc || lp != recorded.lp || pb != recorded.pb)
            return make_error(ErrorCode::corrupt,
                              "lzma: lc/lp/pb properties differ from the recorded parameters");
        const std::uint32_t dict = read_le32(in.data() + 1);
        const std::uint32_t expected = effective_dict(p, out.size());
        if (dict < kMinDict || dict < expected || dict > (static_cast<std::uint64_t>(expected) * 3) / 2 + 1)
            return make_error(ErrorCode::corrupt,
                              "lzma: dictionary size differs from the recorded parameters");
        CappedAllocator cap(decode_memory(p, out.size()) - out.size());
        const lzma_allocator alloc{&CappedAllocator::calloc_cb, &CappedAllocator::free_cb, &cap};
        lzma_filter filters[] = {{LZMA_FILTER_LZMA1, nullptr}, {LZMA_VLI_UNKNOWN, nullptr}};
        if (lzma_properties_decode(&filters[0], &alloc, in.data(), 5) != LZMA_OK) {
            if (cap.out_of_memory())
                return make_error(ErrorCode::out_of_memory, "lzma: out of memory");
            return make_error(ErrorCode::corrupt, "lzma: invalid property header");
        }
        auto* opts = static_cast<lzma_options_lzma*>(filters[0].options);
        std::size_t in_pos = 5, out_pos = 0;
        std::uint8_t none = 0;
        const lzma_ret r = lzma_raw_buffer_decode(filters, &alloc, in.data(), &in_pos, in.size(),
                                                  out.empty() ? &none : out.data(), &out_pos, out.size());
        alloc.free(alloc.opaque, opts);
        if (cap.exceeded())
            return make_error(ErrorCode::corrupt, "lzma: stream needs more memory than recorded");
        if (cap.out_of_memory())
            return make_error(ErrorCode::out_of_memory, "lzma: out of memory");
        if (r == LZMA_BUF_ERROR && out_pos == out.size())
            return make_error(ErrorCode::corrupt, "lzma: stream larger than the recorded size");
        if (r != LZMA_OK)
            return make_error(ErrorCode::corrupt, "lzma: malformed stream (" + std::to_string(r) + ")");
        if (out_pos != out.size())
            return make_error(ErrorCode::corrupt, "lzma: stream smaller than the recorded size");
        if (in_pos != in.size())
            return make_error(ErrorCode::corrupt, "lzma: trailing data after the stream");
        return {};
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        return raw_size + (static_cast<std::uint64_t>(effective_dict(p, raw_size)) * 3) / 2 + (512u << 10);
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        lzma_options_lzma o = options_for(p);
        o.dict_size = effective_dict(p, raw_size);
        std::uint64_t enc = 0;
        if (p[p_encoder] == 1) {
            const std::uint64_t mult = (o.mf & 0x10) ? 12u : 8u;
            enc = static_cast<std::uint64_t>(o.dict_size) * mult + (16u << 20);
        } else {
            lzma_filter filters[] = {{LZMA_FILTER_LZMA1, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
            const std::uint64_t u = lzma_raw_encoder_memusage(filters);
            enc = u == UINT64_MAX ? static_cast<std::uint64_t>(o.dict_size) * 12u + (16u << 20) : u;
        }
        return enc + raw_size * 2 + raw_size / 8;
    }

    std::uint64_t dictionary_size(const ParamValues& p, std::uint64_t raw_size) const override {
        return effective_dict(p, raw_size);
    }

    std::optional<ParamValues> limit_dictionary(const ParamValues& p, std::uint64_t raw_size,
                                                std::uint64_t max_bytes) const override {
        if (dictionary_size(p, raw_size) <= max_bytes)
            return p;
        ParamValues q = p;
        q[p_dict_log] = std::clamp<std::int64_t>(std::bit_width(max_bytes) - 1, 12, 30);
        return q;
    }

    std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw_size,
                                          std::uint64_t max_bytes) const override {
        if (encode_memory(p, raw_size) <= max_bytes)
            return p;
        const std::int64_t d0 =
            std::clamp<std::int64_t>(static_cast<std::int64_t>(std::bit_width(
                                         static_cast<std::uint64_t>(effective_dict(p, raw_size)))),
                                     12, 30);
        auto scan_d = [&](ParamValues q, std::int64_t lo) -> std::optional<ParamValues> {
            for (std::int64_t d = d0; d >= lo; --d) {
                q[p_dict_log] = d;
                if (check_params(q) && encode_memory(q, raw_size) <= max_bytes)
                    return q;
            }
            return std::nullopt;
        };
        if (auto q = scan_d(p, 18))
            return q;
        {
            ParamValues q = p;
            q[p_mf] = 2; // hc4
            q[p_preset] = std::min<std::int64_t>(p[p_preset], 3);
            if (auto r = scan_d(q, 12))
                return r;
        }
        {
            ParamValues q = p;
            q[p_preset] = 0;
            q[p_mf] = 1; // hc3
            if (auto r = scan_d(q, 12))
                return r;
        }
        return std::nullopt;
    }

    std::vector<ParamValues> alternatives(const ParamValues& p) const override {
        std::vector<ParamValues> out;
        ParamValues sdk = p;
        sdk[p_encoder] = 1 - p[p_encoder];
        if (sdk[p_encoder] == 1)
            sdk[p_extreme] = 1;
        out.push_back(std::move(sdk));
        // Word-aligned literal position coding (lc=0, lp=2, pb=2) often beats
        // byte-context (lc=3, lp=0) on 4-byte-aligned RISC instructions, floats,
        // and structured binary asset tables.
        if (const auto o = options_for(p); o.lc == 3 && o.lp == 0) {
            ParamValues aligned = p;
            aligned[p_lc] = 0;
            aligned[p_lp] = 2;
            aligned[p_pb] = 2;
            out.push_back(std::move(aligned));
        }
        return out;
    }
};

} // namespace

const BlockMethod& lzma() {
    static const LzmaCodec c;
    return c;
}

} // namespace packer::codecs
