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

class NullWriter final : public libzpaq::Writer {
public:
    void put(int) override {}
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

// Programs the encoder writes for a level and size argument, taken from a
// one-byte block encoded with the same model string (cached).
const Programs& reference_programs(std::int64_t level, int a) {
    static std::mutex mu;
    static std::map<std::pair<std::int64_t, int>, Programs> cache;
    const std::lock_guard lock(mu);
    if (auto it = cache.find({level, a}); it != cache.end())
        return it->second;
    libzpaq::StringBuffer in(1);
    in.put('a');
    BytesWriter block;
    libzpaq::compressBlock(&in, &block, method_for(level, a).c_str(), nullptr, nullptr, false);
    SpanReader r(block.out);
    libzpaq::Decompresser d;
    d.setInput(&r);
    if (!d.findBlock())
        throw std::runtime_error("reference block not found");
    Programs p = header_programs(d);
    if (!d.findFilename())
        throw std::runtime_error("reference segment not found");
    d.readComment();
    NullWriter sink;
    d.setOutput(&sink);
    (void)d.decompress(0); // loads PCOMP; decodes no data
    p.pcomp = postprocessor_program(d);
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
        if (in.size() < sizeof kBlockStart ||
            !std::equal(std::begin(kBlockStart), std::end(kBlockStart), in.begin()))
            return make_error(ErrorCode::corrupt, "zpaq: not a ZPAQ block");
        try {
            const Programs& expected = reference_programs(p[0], block_arg_log(out.size()));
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
            if (!d.findFilename())
                return make_error(ErrorCode::corrupt, "zpaq: block has no segment");
            d.readComment();
            d.setOutput(&w);
            (void)d.decompress(0); // loads PCOMP without running it on data
            if (postprocessor_program(d) != expected.pcomp)
                return make_error(ErrorCode::corrupt, "zpaq: postprocessor differs from the recorded level");
            // Decode in slices so cancellation is honored and the model's
            // output before postprocessing stays bounded.
            std::uint64_t decoded = 0;
            while (d.decompress(1 << 16)) {
                if (ctx.stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
                decoded += 1u << 16;
                if (decoded > max_model_bytes(out.size()))
                    return make_error(ErrorCode::corrupt, "zpaq: block decodes to more data than recorded");
            }
            d.readSegmentEnd();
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
};

} // namespace

const BlockMethod& zpaq() {
    static const ZpaqCodec c;
    return c;
}

} // namespace packer::codecs
