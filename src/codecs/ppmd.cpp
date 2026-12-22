// PPMd variant H block codec (as used by 7-Zip: PPMdH model with the 7z range
// coder) from the LZMA SDK. The stream ends with the PPMd end marker, so a
// recorded size that differs from the stream is detected. Stored parameters:
// model order and memory, both required to decode. The model memory actually
// used is reduced for small blocks by a fixed rule, so encoder and decoder
// always agree.
#include "codecs/alloc.hpp"
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

extern "C" {
#include <Ppmd7.h>
// Exported by cmake/deps/ppmd7enc_endmark.c (the SDK's encoder for symbol -1).
void Packer_Ppmd7z_EncodeEndMarker(CPpmd7* p);
}

#include <algorithm>

namespace packer::codecs {
namespace {

enum : std::size_t { p_order, p_mem };

constexpr ParamSpec kParams[] = {
    {.key = "order",
     .label = "Model order",
     .help =
         "How many preceding bytes form a context (2-64). Higher orders model text better and run slower.",
     .min = PPMD7_MIN_ORDER,
     .max = PPMD7_MAX_ORDER,
     .def = 6,
     .stored = true},
    {.key = "memory_mib",
     .label = "Model memory (MiB)",
     .help =
         "Memory for the context model (1-2048 MiB); the decoder needs the same amount. Small blocks use at "
         "most 4x their size (at least 1 MiB).",
     .min = 1,
     .max = 2048,
     .def = 16,
     .stored = true},
};

std::uint32_t model_memory(const ParamValues& p, std::uint64_t raw_size) {
    const std::uint64_t want = static_cast<std::uint64_t>(p[p_mem]) << 20;
    const std::uint64_t cap = std::max<std::uint64_t>(1u << 20, raw_size * 4);
    return static_cast<std::uint32_t>(std::min<std::uint64_t>({want, cap, PPMD7_MAX_MEM_SIZE}));
}

struct Writer {
    IByteOut vt;
    Bytes* out;
};
void write_byte(IByteOutPtr p, Byte b) {
    reinterpret_cast<Writer*>(const_cast<IByteOut*>(p))->out->push_back(b);
}

struct Reader {
    IByteIn vt;
    const std::uint8_t* cur;
    const std::uint8_t* end;
    bool overrun;
};
Byte read_byte(IByteInPtr p) {
    auto* r = reinterpret_cast<Reader*>(const_cast<IByteIn*>(p));
    if (r->cur == r->end) {
        r->overrun = true;
        return 0;
    }
    return *r->cur++;
}

struct Alloc {
    ISzAlloc vt;
    CappedAllocator* cap;
};
void* alloc_fn(ISzAllocPtr p, size_t n) {
    return reinterpret_cast<const Alloc*>(p)->cap->allocate(n);
}
void free_fn(ISzAllocPtr p, void* a) {
    reinterpret_cast<const Alloc*>(p)->cap->release(a);
}

class Model {
public:
    Model(std::uint64_t cap) : cap_(cap), alloc_{{alloc_fn, free_fn}, &cap_} { Ppmd7_Construct(&p_); }
    ~Model() { Ppmd7_Free(&p_, &alloc_.vt); }
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;
    bool allocate(std::uint32_t size) { return Ppmd7_Alloc(&p_, size, &alloc_.vt) != 0; }
    CPpmd7* get() { return &p_; }
    [[nodiscard]] bool exceeded() const { return cap_.exceeded(); }

private:
    CappedAllocator cap_;
    Alloc alloc_;
    CPpmd7 p_{};
};

class PpmdCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::ppmd,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "ppmd",
            .display_name = "PPMd (variant H)",
            .family = "prediction by partial matching (context modeling) + range coding",
            .library = "LZMA SDK (Igor Pavlov)",
            .library_version = "25.01",
            .license = "LicenseRef-Public-Domain",
            .tier = Tier::extended,
            .params = kParams,
            .speed_note = "symmetric: encode and decode ~5-30 MB/s depending on order",
            .memory_note = "encoder and decoder: the model memory (up to memory_mib)",
            .suitable_for = "text, source code, and other natural-language or symbolic data",
            .decoder_note =
                "PPMdH with the 7z range coder and end marker (7-Zip's PPMd method); decodable with "
                "7-Zip's PPMd decoder given order and memory",
            .stable_public_format = true,
            .max_input = 1ull << 32,
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "ppmd: dictionaries are not supported");
        const std::uint32_t mem = model_memory(p, in.size());
        Model m(static_cast<std::uint64_t>(mem) + (1u << 20));
        if (!m.allocate(mem))
            return make_error(ErrorCode::out_of_memory, "ppmd: cannot allocate the model");
        Bytes out;
        out.reserve(in.size() / 2 + 64);
        Writer w{{write_byte}, &out};
        m.get()->rc.enc.Stream = &w.vt;
        Ppmd7z_Init_RangeEnc(m.get());
        Ppmd7_Init(m.get(), static_cast<unsigned>(p[p_order]));
        Ppmd7z_EncodeSymbols(m.get(), in.data(), in.data() + in.size());
        Packer_Ppmd7z_EncodeEndMarker(m.get());
        Ppmd7z_Flush_RangeEnc(m.get());
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "ppmd: unexpected dictionary reference");
        const std::uint32_t mem = model_memory(p, out.size());
        Model m(static_cast<std::uint64_t>(mem) + (1u << 20));
        if (!m.allocate(mem))
            return make_error(ErrorCode::out_of_memory, "ppmd: cannot allocate the model");
        Reader r{{read_byte}, in.data(), in.data() + in.size(), false};
        m.get()->rc.dec.Stream = &r.vt;
        if (!Ppmd7z_RangeDec_Init(&m.get()->rc.dec) || r.overrun)
            return make_error(ErrorCode::corrupt, "ppmd: invalid stream start");
        Ppmd7_Init(m.get(), static_cast<unsigned>(p[p_order]));
        for (std::size_t i = 0; i < out.size(); ++i) {
            if ((i & 0xFFFF) == 0 && ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const int c = Ppmd7z_DecodeSymbol(m.get());
            if (c == PPMD7_SYM_END)
                return make_error(ErrorCode::corrupt, "ppmd: stream smaller than the recorded size");
            if (c < 0 || r.overrun)
                return make_error(ErrorCode::corrupt, "ppmd: malformed or truncated stream");
            out[i] = static_cast<std::uint8_t>(c);
        }
        const int end = Ppmd7z_DecodeSymbol(m.get());
        if (end >= 0)
            return make_error(ErrorCode::corrupt, "ppmd: stream larger than the recorded size");
        if (end != PPMD7_SYM_END || r.overrun)
            return make_error(ErrorCode::corrupt, "ppmd: malformed stream end");
        if (!Ppmd7z_RangeDec_IsFinishedOK(&m.get()->rc.dec))
            return make_error(ErrorCode::corrupt, "ppmd: stream does not end where the recorded size ends");
        if (r.cur != r.end)
            return make_error(ErrorCode::corrupt, "ppmd: trailing data after the stream");
        return {};
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        return raw_size + model_memory(p, raw_size) + (1u << 20);
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        return raw_size * 2 + model_memory(p, raw_size) + (2u << 20);
    }

    std::uint64_t dictionary_size(const ParamValues& p, std::uint64_t raw_size) const override {
        return model_memory(p, raw_size);
    }

    std::optional<ParamValues> limit_dictionary(const ParamValues& p, std::uint64_t raw_size,
                                                std::uint64_t max_bytes) const override {
        if (dictionary_size(p, raw_size) <= max_bytes)
            return p;
        if (max_bytes < (1u << 20))
            return std::nullopt;
        ParamValues q = p;
        q[p_mem] = static_cast<std::int64_t>(max_bytes >> 20);
        return q;
    }

    std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw_size,
                                          std::uint64_t max_bytes) const override {
        if (encode_memory(p, raw_size) <= max_bytes)
            return p;
        const std::uint64_t overhead = raw_size * 2 + (2u << 20);
        if (max_bytes < overhead + (1u << 20))
            return std::nullopt;
        const std::int64_t avail_mib =
            std::clamp<std::int64_t>(static_cast<std::int64_t>((max_bytes - overhead) >> 20), 1, p[p_mem]);
        ParamValues q = p;
        q[p_mem] = avail_mib;
        if (encode_memory(q, raw_size) <= max_bytes)
            return q;
        return std::nullopt;
    }
};

} // namespace

const BlockMethod& ppmd() {
    static const PpmdCodec c;
    return c;
}

} // namespace packer::codecs
