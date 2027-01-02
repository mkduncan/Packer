// LZMA2 block codec via liblzma (XZ Utils). Payload: one dictionary-size
// property byte (the .xz LZMA2 filter-properties encoding), then a raw LZMA2
// stream. The decoder reads the dictionary size from that byte, checks it
// against the recorded parameters before allocating, and runs under an
// allocation cap. The stream can also be written by 7-Zip's encoder from the
// LZMA SDK (D-0066); liblzma decodes both.
#include "codecs/alloc.hpp"
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <cstring>
#include <lzma.h>
extern "C" {
#include <Lzma2Enc.h>
}

#include <algorithm>
#include <bit>
#include <cstdlib>

namespace packer::codecs {
namespace {

enum : std::size_t { p_preset, p_extreme, p_dict_log, p_mf, p_depth, p_nice, p_encoder, p_lc, p_lp, p_pb };

// Longest match LZMA can code (liblzma documents nice_len as 2..273).
constexpr std::int64_t kMaxNiceLen = 273;

constexpr std::string_view kMatchFinders[] = {"preset default",    "hc3 (hash chain)",  "hc4 (hash chain)",
                                              "bt2 (binary tree)", "bt3 (binary tree)", "bt4 (binary tree)"};
constexpr lzma_match_finder kMf[] = {LZMA_MF_BT4, LZMA_MF_HC3, LZMA_MF_HC4,
                                     LZMA_MF_BT2, LZMA_MF_BT3, LZMA_MF_BT4};
constexpr std::string_view kEncoders[] = {"liblzma (XZ Utils)", "LZMA SDK (7-Zip)"};

constexpr ParamSpec kParams[] = {
    {.key = "preset",
     .label = "Level (preset)",
     .help = "0-9 as in xz: sets dictionary size, match finder, and search effort. 6 is the xz default.",
     .min = 0,
     .max = 9,
     .def = 6,
     .stored = true},
    {.key = "extreme",
     .label = "Extreme",
     .help = "Spend much more time searching for matches (xz -e) for a slightly smaller result.",
     .min = 0,
     .max = 1,
     .def = 0,
     .stored = true},
    {.key = "dict_log",
     .label = "Dictionary size (log2)",
     .help = "0 = from the preset; otherwise 2^n bytes (12-30). The decoder needs the dictionary in memory; "
             "it is "
             "never larger than the block.",
     .min = 0,
     .max = 30,
     .def = 0,
     .stored = true},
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
     .help = "Stop searching when a match this long is found (2-273); 0 = from the preset. Higher is slower "
             "and smaller.",
     .min = 0,
     .max = kMaxNiceLen,
     .def = 0,
     .stored = false},
    {.key = "encoder",
     .label = "Encoder",
     .help = "Which encoder writes the stream: liblzma, or 7-Zip's from the LZMA SDK (often smaller on "
             "executables and "
             "source code). Both write the same format and liblzma decodes either; recorded to show which "
             "was used.",
     .min = 0,
     .max = 1,
     .def = 0,
     .stored = true,
     .choices = kEncoders},
    {.key = "lc",
     .label = "Literal context bits (lc)",
     .help =
         "High bits of the previous byte that help to predict the next one (0-4, with lc + lp <= 4). -1 = "
         "by content; 3 where that says nothing. Text gains from 4.",
     .min = -1,
     .max = 4,
     .def = -1,
     .stored = false,
     .general = 3},
    {.key = "lp",
     .label = "Literal position bits (lp)",
     .help = "Bytes are predicted apart for each place within units of 2^lp bytes (0-4, with lc + lp <= 4). "
             "-1 = by content; 0 where that says nothing. Machine code of 4-byte instructions and tables of "
             "numbers gain from 2 or 3.",
     .min = -1,
     .max = 4,
     .def = -1,
     .stored = false,
     .general = 0},
    {.key = "pb",
     .label = "Position bits (pb)",
     .help = "Matches are coded apart for each place within units of 2^pb bytes (0-4). -1 = by content; 2 "
             "where that says nothing. Text, which has no such units, gains from 0.",
     .min = -1,
     .max = 4,
     .def = -1,
     .stored = false,
     .general = 2},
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
    if (p[p_mf])
        o.mf = kMf[p[p_mf]];
    if (p[p_depth])
        o.depth = static_cast<std::uint32_t>(p[p_depth]);
    if (p[p_nice])
        o.nice_len = static_cast<std::uint32_t>(p[p_nice]);
    o.lc = static_cast<std::uint32_t>(settled(kParams[p_lc], p[p_lc]));
    o.lp = static_cast<std::uint32_t>(settled(kParams[p_lp], p[p_lp]));
    o.pb = static_cast<std::uint32_t>(settled(kParams[p_pb], p[p_pb]));
    return o;
}

// The dictionary actually used: never larger than the block (rounded up to a
// power of two), never below the format minimum.
std::uint32_t effective_dict(const ParamValues& p, std::uint64_t raw_size) {
    const std::uint32_t d = options_for(p).dict_size;
    const std::uint64_t fit = std::bit_ceil(std::max<std::uint64_t>(raw_size, kMinDict));
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(d, fit));
}

void* sdk_alloc(ISzAllocPtr, std::size_t n) {
    return std::malloc(n);
}
void sdk_free(ISzAllocPtr, void* p) {
    std::free(p);
}
const ISzAlloc kSdkAlloc = {sdk_alloc, sdk_free};

// 7-Zip's encoder asks after each chunk of at most 2 MiB whether to go on.
struct SdkProgress {
    ICompressProgress vt;
    const std::stop_token* stop;
};
SRes sdk_progress(ICompressProgressPtr p, UInt64, UInt64) {
    return reinterpret_cast<const SdkProgress*>(p)->stop->stop_requested() ? SZ_ERROR_PROGRESS : SZ_OK;
}

// The same settings for 7-Zip's encoder: match length (fb), search depth (mc;
// 0 = its default), match finder, literal and position bits, and one solid
// stream with the dictionary as given. With two threads the second looks for
// the matches, which changes no byte of the stream (D-0113).
Result<Bytes> sdk_encode(ByteSpan in, const lzma_options_lzma& o, int threads, const std::stop_token& stop) {
    CLzma2EncProps p;
    Lzma2EncProps_Init(&p);
    p.lzmaProps.dictSize = o.dict_size;
    p.lzmaProps.lc = static_cast<int>(o.lc);
    p.lzmaProps.lp = static_cast<int>(o.lp);
    p.lzmaProps.pb = static_cast<int>(o.pb);
    p.lzmaProps.algo = o.mode == LZMA_MODE_NORMAL ? 1 : 0;
    p.lzmaProps.fb = static_cast<int>(o.nice_len);
    p.lzmaProps.btMode = (o.mf & 0x10) ? 1 : 0;
    p.lzmaProps.numHashBytes = static_cast<int>(o.mf & 0x0F);
    p.lzmaProps.mc = o.depth;
    p.lzmaProps.numThreads = threads;
    p.blockSize = LZMA2_ENC_PROPS_BLOCK_SIZE_SOLID;
    p.numBlockThreads_Reduced = 1;
    p.numBlockThreads_Max = 1;
    p.numTotalThreads = threads;
    CLzma2EncHandle h = Lzma2Enc_Create(&kSdkAlloc, &kSdkAlloc);
    if (!h)
        return make_error(ErrorCode::out_of_memory, "lzma2: out of memory");
    SRes r = Lzma2Enc_SetProps(h, &p);
    Bytes out(1 + in.size() + in.size() / 16 + 1024);
    std::size_t n = out.size() - 1;
    if (r == SZ_OK) {
        out[0] = Lzma2Enc_WriteProperties(h);
        const SdkProgress progress{{sdk_progress}, &stop};
        r = Lzma2Enc_Encode2(h, nullptr, out.data() + 1, &n, nullptr, in.data(), in.size(), &progress.vt);
    }
    Lzma2Enc_Destroy(h);
    if (r == SZ_ERROR_THREAD && threads > 1) // the system starts no more threads
        return sdk_encode(in, o, 1, stop);
    if (r == SZ_ERROR_PROGRESS)
        return make_error(ErrorCode::cancelled, "cancelled");
    if (r == SZ_ERROR_MEM)
        return make_error(ErrorCode::out_of_memory, "lzma2: out of memory");
    if (r != SZ_OK)
        return make_error(ErrorCode::internal,
                          "lzma2: compression failed (LZMA SDK " + std::to_string(r) + ")");
    out.resize(1 + n);
    return out;
}

// Dictionary size a property byte declares (.xz LZMA2 properties), or 0.
std::uint64_t dict_of_property(std::uint8_t b) {
    if (b > 40)
        return 0;
    if (b == 40)
        return 0xFFFFFFFFull;
    return (2ull | (b & 1u)) << (b / 2 + 11);
}

class Lzma2Codec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::lzma2,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "lzma2",
            .display_name = "LZMA2",
            .family = "LZ77 + range coding with context models (LZMA)",
            .library = "liblzma (XZ Utils); encoder also from the LZMA SDK (Igor Pavlov) 25.01",
            .library_version = LZMA_VERSION_STRING,
            .license = "0BSD AND LicenseRef-Public-Domain",
            .tier = Tier::core,
            .params = kParams,
            .speed_note = "decode ~50-150 MB/s; encode from ~20 MB/s (preset 0) to ~1-3 MB/s (preset 9e)",
            .memory_note =
                "decoder: dictionary size (up to 2^dict_log, at most the block) plus ~100 KiB; encoder: "
                "about 10x the dictionary for binary-tree match finders",
            .suitable_for = "high ratio on general data, executables (with BCJ), large text",
            .decoder_note =
                "1 property byte + raw LZMA2 (as in the .xz LZMA2 filter); any liblzma/7-Zip LZMA2 "
                "decoder reads it",
            .stable_public_format = true,
            .max_input = 1ull << 32,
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
            return make_error(ErrorCode::invalid_argument, "lzma2: dictionaries are not supported");
        PACKER_TRY_STATUS(check_params(p));
        lzma_options_lzma o = options_for(p);
        o.dict_size = effective_dict(p, in.size());
        if (p[p_encoder] == 1)
            return sdk_encode(in, o, ctx.second_thread ? 2 : 1, ctx.stop);
        lzma_filter filters[] = {{LZMA_FILTER_LZMA2, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
        std::uint32_t props_size = 0;
        if (lzma_properties_size(&props_size, filters) != LZMA_OK || props_size != 1)
            return make_error(ErrorCode::internal, "lzma2: unexpected property size");
        Bytes out(1 + in.size() + in.size() / 16 + 1024);
        if (lzma_properties_encode(filters, out.data()) != LZMA_OK)
            return make_error(ErrorCode::internal, "lzma2: cannot encode properties");
        std::size_t pos = 1;
        const std::uint8_t none = 0;
        const lzma_ret r = lzma_raw_buffer_encode(filters, nullptr, in.empty() ? &none : in.data(), in.size(),
                                                  out.data(), &pos, out.size());
        if (r != LZMA_OK)
            return make_error((r == LZMA_MEM_ERROR || r == LZMA_MEMLIMIT_ERROR) ? ErrorCode::out_of_memory
                                                                                : ErrorCode::internal,
                              "lzma2: compression failed (" + std::to_string(r) + ")");
        out.resize(pos);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "lzma2: unexpected dictionary reference");
        if (in.empty())
            return make_error(ErrorCode::corrupt, "lzma2: missing property byte");
        const std::uint64_t dict = dict_of_property(in[0]);
        const std::uint32_t expected = effective_dict(p, out.size());
        // The property encoding rounds up to 2^n or 3*2^(n-1); allow exactly that rounding.
        if (dict == 0 || dict < expected || dict > (static_cast<std::uint64_t>(expected) * 3) / 2 + 1)
            return make_error(ErrorCode::corrupt,
                              "lzma2: dictionary size differs from the recorded parameters");
        CappedAllocator cap(decode_memory(p, out.size()) - out.size());
        const lzma_allocator alloc{&CappedAllocator::calloc_cb, &CappedAllocator::free_cb, &cap};
        lzma_options_lzma* opts = nullptr;
        lzma_filter filters[] = {{LZMA_FILTER_LZMA2, nullptr}, {LZMA_VLI_UNKNOWN, nullptr}};
        if (lzma_properties_decode(&filters[0], &alloc, in.data(), 1) != LZMA_OK) {
            if (cap.out_of_memory())
                return make_error(ErrorCode::out_of_memory, "lzma2: out of memory");
            return make_error(ErrorCode::corrupt, "lzma2: invalid property byte");
        }
        opts = static_cast<lzma_options_lzma*>(filters[0].options);
        std::size_t in_pos = 1, out_pos = 0;
        std::uint8_t none = 0; // liblzma rejects a null output pointer even for zero bytes
        const lzma_ret r = lzma_raw_buffer_decode(filters, &alloc, in.data(), &in_pos, in.size(),
                                                  out.empty() ? &none : out.data(), &out_pos, out.size());
        alloc.free(alloc.opaque, opts);
        if (cap.exceeded())
            return make_error(ErrorCode::corrupt, "lzma2: stream needs more memory than recorded");
        if (cap.out_of_memory())
            return make_error(ErrorCode::out_of_memory, "lzma2: out of memory");
        if (r == LZMA_BUF_ERROR && out_pos == out.size())
            return make_error(ErrorCode::corrupt, "lzma2: stream larger than the recorded size");
        if (r != LZMA_OK)
            return make_error(ErrorCode::corrupt, "lzma2: malformed stream (" + std::to_string(r) + ")");
        if (out_pos != out.size())
            return make_error(ErrorCode::corrupt, "lzma2: stream smaller than the recorded size");
        if (in_pos != in.size())
            return make_error(ErrorCode::corrupt, "lzma2: trailing data after the stream");
        return {};
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        // Dictionary (with the property rounding) + decoder state.
        return raw_size + (static_cast<std::uint64_t>(effective_dict(p, raw_size)) * 3) / 2 + (256u << 10);
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        lzma_options_lzma o = options_for(p);
        o.dict_size = effective_dict(p, raw_size);
        std::uint64_t enc = 0;
        if (p[p_encoder] == 1) {
            const std::uint64_t mult = (o.mf & 0x10) ? 12u : 8u;
            enc = static_cast<std::uint64_t>(o.dict_size) * mult + (16u << 20);
        } else {
            lzma_filter filters[] = {{LZMA_FILTER_LZMA2, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
            const std::uint64_t u = lzma_raw_encoder_memusage(filters);
            enc = u == UINT64_MAX ? static_cast<std::uint64_t>(o.dict_size) * 12u + (16u << 20) : u;
        }
        return enc + raw_size * 2 + raw_size / 16;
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

    void read_from_data(ByteSpan start, ParamValues& p) const override {
        // The dictionary's byte, then the first chunk. One that is packed and brings lc, lp, and pb (always,
        // unless stored chunks come before it) has them in its sixth byte.
        if (start.size() < 7 || start[1] < 0xC0 || start[6] >= 9 * 5 * 5)
            return;
        p[p_lc] = start[6] % 9;
        p[p_lp] = start[6] / 9 % 5;
        p[p_pb] = start[6] / 45;
    }

    // Beside liblzma's encoder 7-Zip's, with the extreme preset's longest matches
    // and deeper search, which paid on executables and source code (D-0066).
    // liblzma's is no alternative to it: it made no block smaller (D-0113).
    std::vector<ParamValues> alternatives(const ParamValues& p) const override {
        if (p[p_encoder] == 1)
            return {};
        ParamValues q = p;
        q[p_encoder] = 1;
        q[p_extreme] = 1;
        return {q};
    }
};

} // namespace

const BlockMethod& lzma2() {
    static const Lzma2Codec c;
    return c;
}

} // namespace packer::codecs
