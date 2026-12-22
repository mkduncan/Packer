// ZPAQ block codec (one ZPAQ level-2 block holding one segment) via libzpaq,
// built with NOJIT so the model program runs in the portable interpreter.
//
// A ZPAQ block carries its own programs (HCOMP for the model, PCOMP for the
// postprocessor), and libzpaq's interpreter has no instruction limit, so a
// crafted block could loop forever. The encoder therefore writes explicit
// model strings that depend only on the level and the block-size argument,
// and the decoder accepts only blocks whose programs are byte-identical to
// the ones the encoder generates for that level and size: HCOMP is compared
// before any decoding and PCOMP before it processes any data. The number of
// bytes the model may decode before postprocessing is bounded as well.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <algorithm>
#include <iterator>
#include <libzpaq.h>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

// libzpaq reports every error (malformed input included) through this hook,
// which must not return; the adapter catches the exception.
void libzpaq::error(const char* msg) {
    throw std::runtime_error(msg);
}

namespace libzpaq {
// Defined with external linkage in libzpaq.cpp (pinned libzpaq 7.15).
std::string makeConfig(const char* method, int args[]);
} // namespace libzpaq

namespace packer::codecs {
namespace {

constexpr ParamSpec kParams[] = {
    {.key = "level",
     .label = "Level",
     .help =
         "1-5: 1-2 are LZ77 (fast decode), 3 is LZ77 with a small context model, 4-5 use increasingly large "
         "context-mixing models (slow in both directions, best ratio).",
     .min = 1,
     .max = 5,
     .def = 3,
     .stored = true},
};

// 13-byte locator tag written by libzpaq's compressBlock, then "zPQ".
constexpr std::uint8_t kBlockStart[] = {0x37, 0x6b, 0x53, 0x74, 0xa0, 0x31, 0x83, 0xd3,
                                        0x8c, 0xb2, 0x28, 0xb0, 0xd3, 'z',  'P',  'Q'};

// Model memory the levels request, as a multiple of the block-size argument
// (2^N1 MiB) plus a constant; measured bounds for libzpaq 7.x level methods.
std::uint64_t level_memory(std::int64_t level, std::uint64_t block_arg) {
    switch (level) {
    case 1:
    case 2:
        return 3 * block_arg + (8u << 20);
    case 3:
        return 6 * block_arg + (16u << 20);
    case 4:
        return 10 * block_arg + (64u << 20);
    default:
        return 16 * block_arg + (256u << 20);
    }
}

// Block-size argument (as libzpaq's compressBlock derives it from the input
// length): the smallest N1 with 2^N1 MiB - 4096 bytes >= the input.
int block_arg_log(std::uint64_t raw_size) {
    int n = 0;
    while (n < 11 && ((1ull << (20 + n)) - 4096) < raw_size)
        ++n;
    return n;
}

// Model string for a level and block-size argument: libzpaq 7.15
// compressBlock's expansion of a bare level digit (type 512, no E8E9), except
// that level 5 omits the periodic models compressBlock adds after analyzing
// the input, so the programs depend only on level and size.
std::string method_for(std::int64_t level, int a) {
    const std::string x = "x" + std::to_string(a);
    const std::string hash = "," + std::to_string(19 + a + (a <= 6));
    const std::string sa = "," + std::to_string(21 + a);
    switch (level) {
    case 1:
        return x + ",1,5,0,3" + hash;
    case 2:
        return x + ",1,4,0,7" + sa + ",1";
    case 3:
        return x + ",2,12,0,7" + sa + ",1c0,0,511i2";
    case 4:
        return x + ",0ci1,1,1,1,2am";
    default:
        return x + ",0w1i1c256ci1,1,1,1,1,1,2ac0,2,0,255i1c0,3,0,0,255i1c0,4,0,0,0,255i1mm16ts19t0";
    }
}

// Bytes the model may decode before postprocessing: LZ77 codes and the BWT
// stream are at most slightly larger than the output.
std::uint64_t max_model_bytes(std::uint64_t raw_size) {
    return 2 * raw_size + (64u << 10);
}

class SpanReader final : public libzpaq::Reader {
public:
    explicit SpanReader(ByteSpan s) : s_(s) {}
    int get() override { return pos_ < s_.size() ? s_[pos_++] : -1; }
    [[nodiscard]] std::size_t position() const { return pos_; }

private:
    ByteSpan s_;
    std::size_t pos_ = 0;
};

class SpanWriter final : public libzpaq::Writer {
public:
    explicit SpanWriter(MutableByteSpan s) : s_(s) {}
    void put(int c) override {
        if (pos_ == s_.size())
            throw std::length_error("output larger than the recorded size");
        s_[pos_++] = static_cast<std::uint8_t>(c);
    }
    [[nodiscard]] std::size_t position() const { return pos_; }

private:
    MutableByteSpan s_;
    std::size_t pos_ = 0;
};

class BytesWriter final : public libzpaq::Writer {
public:
    void put(int c) override { out.push_back(static_cast<std::uint8_t>(c)); }
    void write(const char* buf, int n) override { out.insert(out.end(), buf, buf + n); }
    Bytes out;
};

class BoundedStringWriter final : public libzpaq::Writer {
public:
    explicit BoundedStringWriter(std::size_t limit) : limit_(limit) {}
    void put(int c) override {
        if (out.size() >= limit_)
            throw std::length_error("segment header string exceeds limit");
        out.push_back(static_cast<char>(c));
    }
    std::string out;

private:
    std::size_t limit_;
};

// The programs a block carries: COMP/HCOMP header and PCOMP (empty when the
// block has no postprocessor).
struct Programs {
    Bytes hcomp, pcomp;
};

Programs header_programs(libzpaq::Decompresser& d) {
    Programs p;
    BytesWriter h;
    d.hcomp(&h);
    p.hcomp = std::move(h.out);
    return p;
}

Bytes postprocessor_program(libzpaq::Decompresser& d) {
    BytesWriter w;
    (void)d.pcomp(&w);
    return std::move(w.out);
}

// Programs the encoder writes for a level and size argument, compiled directly
// from makeConfig + libzpaq::Compiler without running the encoder or allocating
// any model/LZ77 tables (cached per (level, a)).
const Programs& reference_programs(std::int64_t level, int a) {
    static std::mutex mu;
    static std::map<std::pair<std::int64_t, int>, Programs> cache;
    const std::lock_guard lock(mu);
    if (auto it = cache.find({level, a}); it != cache.end())
        return it->second;
    const std::string method = method_for(level, a);
    int args[9] = {0};
    const std::string config = libzpaq::makeConfig(method.c_str(), args);
    libzpaq::ZPAQL hz, pz;
    const libzpaq::Compiler compiler(config.c_str(), args, hz, pz, nullptr);
    (void)compiler;
    Programs p;
    BytesWriter h, pp;
    if (!hz.write(&h, false))
        throw std::runtime_error("reference HCOMP generation failed");
    p.hcomp = std::move(h.out);
    if (pz.write(&pp, true))
        p.pcomp = std::move(pp.out);
    return cache.emplace(std::make_pair(level, a), std::move(p)).first->second;
}

class ZpaqCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::zpaq,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "zpaq",
            .display_name = "ZPAQ",
            .family = "configurable context mixing (ZPAQL model in the stream)",
            .library = "libzpaq (Matt Mahoney), NOJIT interpreter",
            .library_version = "7.15",
            .license = "Unlicense AND MIT",
            .tier = Tier::extended,
            .params = kParams,
            .speed_note = "levels 1-2: fast decode; levels 4-5: about 1-5 MB/s in both directions",
            .memory_note = "model memory grows with level and block size (up to ~16x the block for level 5)",
            .suitable_for = "maximum ratio on text and mixed data when time allows (Extreme profile)",
            .decoder_note = "ZPAQ level 2 block (ZPAQ specification 2.06); any ZPAQ decoder reads it",
            .stable_public_format = true,
            .max_input = (1ull << 31) - 4096,
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "zpaq: dictionaries are not supported");
        if (in.size() > info().max_input)
            return make_error(ErrorCode::limit_exceeded, "zpaq: block too large");
        try {
            libzpaq::StringBuffer sb(in.size());
            if (!in.empty())
                sb.write(reinterpret_cast<const char*>(in.data()), static_cast<int>(in.size()));
            const std::string method = method_for(p[0], block_arg_log(in.size()));
            BytesWriter w;
            libzpaq::compressBlock(&sb, &w, method.c_str(), nullptr, nullptr, false);
            return std::move(w.out);
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "zpaq: out of memory");
        } catch (const std::exception& e) {
            return make_error(ErrorCode::internal, std::string("zpaq: ") + e.what());
        }
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "zpaq: unexpected dictionary reference");
        // The block must start at offset 0 (libzpaq would otherwise scan past
        // leading bytes for the next locator tag).
        if (in.size() < sizeof kBlockStart + 2 ||
            !std::equal(std::begin(kBlockStart), std::end(kBlockStart), in.begin()))
            return make_error(ErrorCode::corrupt, "zpaq: not a ZPAQ block");
        try {
            const Programs& expected = reference_programs(p[0], block_arg_log(out.size()));
            // libzpaq writes ZPAQ level 2 when COMP has 0 components (levels 1-2)
            // and level 1 when it has components (levels 3-5), always type 1.
            const std::uint8_t expected_zpaq_level =
                (expected.hcomp.size() > 6 && expected.hcomp[6] == 0) ? 2 : 1;
            if (in[sizeof kBlockStart] != expected_zpaq_level)
                return make_error(ErrorCode::corrupt, "zpaq: unexpected ZPAQ block level");
            if (in[sizeof kBlockStart + 1] != 1)
                return make_error(ErrorCode::corrupt, "zpaq: unexpected ZPAQ block type");
            SpanReader r(in);
            SpanWriter w(out);
            libzpaq::Decompresser d;
            d.setInput(&r);
            double mem = 0;
            if (!d.findBlock(&mem))
                return make_error(ErrorCode::corrupt, "zpaq: no block");
            if (mem < 0 || mem > static_cast<double>(decode_memory(p, out.size()) - out.size()))
                return make_error(ErrorCode::corrupt, "zpaq: block model needs more memory than recorded");
            if (header_programs(d).hcomp != expected.hcomp)
                return make_error(ErrorCode::corrupt, "zpaq: block model differs from the recorded level");
            BoundedStringWriter filename(64);
            if (!d.findFilename(&filename))
                return make_error(ErrorCode::corrupt, "zpaq: block has no segment");
            if (!filename.out.empty())
                return make_error(ErrorCode::corrupt, "zpaq: unexpected segment filename");
            BoundedStringWriter comment(64);
            d.readComment(&comment);
            if (comment.out != std::to_string(out.size()))
                return make_error(ErrorCode::corrupt, "zpaq: segment comment differs from the recorded size");
            d.setOutput(&w);
            (void)d.decompress(0); // loads PCOMP without running it on data
            if (postprocessor_program(d) != expected.pcomp)
                return make_error(ErrorCode::corrupt, "zpaq: postprocessor differs from the recorded level");
            // Decode in slices so cancellation is honored and the model's
            // output before postprocessing stays strictly within max_model_bytes.
            const std::uint64_t limit = max_model_bytes(out.size());
            std::uint64_t decoded = 0;
            for (;;) {
                if (ctx.stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
                const std::uint64_t rem = limit - decoded;
                const int step = static_cast<int>(std::min<std::uint64_t>(1u << 16, rem + 1));
                if (!d.decompress(step))
                    break;
                decoded += static_cast<std::uint64_t>(step);
                if (decoded > limit)
                    return make_error(ErrorCode::corrupt, "zpaq: block decodes to more data than recorded");
            }
            char sha1[21] = {};
            d.readSegmentEnd(sha1);
            if (sha1[0] != 0)
                return make_error(ErrorCode::corrupt, "zpaq: unexpected segment SHA-1");
            if (d.findFilename())
                return make_error(ErrorCode::corrupt, "zpaq: more than one segment");
            if (w.position() != out.size())
                return make_error(ErrorCode::corrupt, "zpaq: block smaller than the recorded size");
            // The decoder reads ahead; what it has buffered but not used is trailing data.
            if (r.position() - static_cast<std::size_t>(d.buffered()) != in.size())
                return make_error(ErrorCode::corrupt, "zpaq: trailing data after the block");
            return {};
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "zpaq: out of memory");
        } catch (const std::exception& e) {
            return make_error(ErrorCode::corrupt, std::string("zpaq: ") + e.what());
        }
    }

    // Matches reach back over the whole block.
    std::uint64_t dictionary_size(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size;
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        return raw_size + level_memory(p[0], 1ull << (20 + block_arg_log(raw_size)));
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        return decode_memory(p, raw_size) + raw_size * 2;
    }

    std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw_size,
                                          std::uint64_t max_bytes) const override {
        if (encode_memory(p, raw_size) <= max_bytes)
            return p;
        ParamValues q = p;
        for (std::int64_t lv = p[0] - 1; lv >= 1; --lv) {
            q[0] = lv;
            if (encode_memory(q, raw_size) <= max_bytes)
                return q;
        }
        return std::nullopt;
    }
};

} // namespace

const BlockMethod& zpaq() {
    static const ZpaqCodec c;
    return c;
}

} // namespace packer::codecs
