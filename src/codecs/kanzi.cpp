// Kanzi block codec: one Kanzi stream (bitstream version 7) with the
// transforms and entropy coder of a Kanzi compression level, via the
// reference C++ library. The decoder reads the stream header first and
// accepts only the version, transforms, entropy coder, block size, and size
// that the stored parameters and the block's raw size imply, so a payload
// cannot make the library allocate more than decode_memory() declared.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <algorithm>
#include <array>
#include <istream>
#include <kanzi/entropy/EntropyEncoderFactory.hpp>
#include <kanzi/io/CompressedInputStream.hpp>
#include <kanzi/io/CompressedOutputStream.hpp>
#include <kanzi/transform/TransformFactory.hpp>
#include <limits>
#include <new>
#include <optional>
#include <ostream>
#include <streambuf>
#include <string>

namespace packer::codecs {
namespace {

// Kanzi 2.6.0's compression levels (BlockCompressor::getTransformAndCodec)
// and their default block sizes in MiB.
constexpr std::array<const char*, 10> kTransforms = {"NONE",
                                                     "LZX",
                                                     "DNA+LZ",
                                                     "TEXT+UTF+PACK+MM+LZX",
                                                     "TEXT+UTF+EXE+PACK+MM+ROLZ",
                                                     "TEXT+UTF+BWT+RANK+ZRLT",
                                                     "TEXT+UTF+BWT+SRT+ZRLT",
                                                     "LZP+TEXT+UTF+BWT+LZP",
                                                     "EXE+RLT+TEXT+UTF+DNA",
                                                     "EXE+RLT+TEXT+UTF+DNA"};

// The transforms for kinds of content (D-0117), in the order of kContents, where they differ from those of
// the level. A new chain is a new method version: readers compare it with the stream's.
struct Chain {
    std::int64_t content, level;
    const char* transforms;
};
constexpr std::int64_t kGeneral = 1, kText = 2, kProgram = 3, kSamples = 4, kDna = 5, kBinary = 6;
constexpr std::string_view kContents[] = {"by content",
                                          "general",
                                          "text",
                                          "programs",
                                          "samples (numbers, sound, pictures)",
                                          "DNA",
                                          "binary (fonts, filtered programs, 64-bit numbers)"};
constexpr Chain kChains[] = {
    {kText, 1, "TEXT+UTF+PACK+LZX"},
    {kText, 2, "TEXT+UTF+PACK+LZ"},
    {kText, 5, "LZP+TEXT+UTF+BWT+RANK+ZRLT"},
    {kText, 6, "LZP+TEXT+UTF+BWT+SRT+ZRLT"},
    {kText, 7, "LZP+TEXT+UTF+BWT"},
    {kProgram, 1, "EXE+LZX"},
    {kProgram, 2, "EXE+LZ"},
    {kProgram, 3, "EXE+LZX"},
    {kProgram, 5, "EXE+LZP+BWT+RANK+ZRLT"},
    {kProgram, 6, "EXE+LZP+BWT+SRT+ZRLT"},
    {kProgram, 7, "EXE+LZP+BWT"},
    {kSamples, 1, "MM+RLT+LZX"},
    {kSamples, 2, "MM+LZP+LZ"},
    {kSamples, 3, "MM+LZX"},
    {kSamples, 4, "MM+ROLZ"},
    {kSamples, 5, "MM+LZP+BWT+RANK+ZRLT"},
    {kSamples, 6, "MM+LZP+BWT+SRT+ZRLT"},
    {kSamples, 7, "MM+LZP+BWT"},
    {kDna, 1, "DNA+PACK+LZX"},
    {kDna, 5, "DNA+BWT+RANK+ZRLT"},
    {kDna, 6, "DNA+PACK+BWT+SRT+ZRLT"},
    {kDna, 7, "DNA+BWT"},
    {kBinary, 3, "LZX"},
    {kBinary, 4, "ROLZ"},
    {kBinary, 5, "LZP+BWT+RANK+ZRLT"},
    {kBinary, 6, "LZP+BWT+SRT+ZRLT"},
    {kBinary, 7, "LZP+BWT"},
};

constexpr std::array<const char*, 10> kEntropy = {"NONE", "NONE", "HUFFMAN", "HUFFMAN", "NONE",
                                                  "ANS0", "FPAQ", "CM",      "TPAQ",    "TPAQX"};
constexpr std::array<std::uint32_t, 10> kDefaultBlockMiB = {4, 4, 4, 4, 4, 4, 8, 16, 16, 32};

constexpr std::uint32_t kStreamType = 0x4B414E5A; // "KANZ"
constexpr std::uint32_t kStreamVersion = 7;
constexpr std::uint64_t kMiB = 1u << 20;

constexpr ParamSpec kParams[] = {
    {.key = "level",
     .label = "Level",
     .help = "Kanzi's levels: 1-4 LZ variants, 5-7 BWT with ANS, FPAQ, or CM, 8-9 TPAQ context mixing (slow, "
             "large models).",
     .min = 0,
     .max = 9,
     .def = 3,
     .stored = true},
    {.key = "block_mib",
     .label = "Kanzi block (MiB)",
     .help =
         "Kanzi's own block size; 0 = the level's default (4 MiB, 8 at level 6, 16 at 7-8, 32 at 9). Never "
         "larger than the data.",
     .min = 0,
     .max = 256,
     .def = 0,
     .stored = true},
    {.key = "content",
     .label = "Transforms for",
     .help =
         "What the data is, which decides what Kanzi does with it before it compresses. By content: what a "
         "block holds, where that makes it smaller. Levels 0, 8, and 9 have one chain for everything. An "
         "archive with another value than 'general' needs Packer 0.10.0.",
     .min = 0,
     .max = 6,
     .def = 0,
     .stored = true,
     .choices = kContents,
     .general = kGeneral,
     .since = 2},
};

const char* transforms_of(const ParamValues& p) {
    const std::int64_t content = settled(kParams[2], p[2]);
    for (const Chain& c : kChains)
        if (c.content == content && c.level == p[0])
            return c.transforms;
    return kTransforms[static_cast<std::size_t>(p[0])];
}

// The Kanzi block size: the parameter (or the level's default), at most the
// data rounded up to Kanzi's granularity of 16 bytes and at least its
// minimum of 1024 bytes.
std::uint32_t block_size(const ParamValues& p, std::uint64_t raw) {
    const std::uint64_t level = static_cast<std::uint64_t>(p[0]);
    const std::uint64_t want = (p[1] ? static_cast<std::uint64_t>(p[1]) : kDefaultBlockMiB[level]) * kMiB;
    const std::uint64_t fit = std::max<std::uint64_t>(1024, (raw + 15) & ~std::uint64_t{15});
    return static_cast<std::uint32_t>(std::min(want, fit));
}

// TPAQ's state table for a requested block size (TPAQPredictor's constructor).
std::uint64_t tpaq_states(std::uint64_t b) {
    if (b >= 64 * kMiB)
        return 1u << 28;
    if (b >= 16 * kMiB)
        return 1u << 27;
    if (b >= 4 * kMiB)
        return 1u << 26;
    return b >= kMiB ? 1u << 24 : 1u << 22;
}

// Appends written bytes to a Bytes buffer.
class AppendBuf final : public std::streambuf {
public:
    explicit AppendBuf(Bytes& out) : out_(out) {}

protected:
    int_type overflow(int_type c) override {
        if (traits_type::eq_int_type(c, traits_type::eof()))
            return traits_type::not_eof(c);
        out_.push_back(static_cast<std::uint8_t>(c));
        return c;
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        const auto* b = reinterpret_cast<const std::uint8_t*>(s);
        out_.insert(out_.end(), b, b + n);
        return n;
    }

private:
    Bytes& out_;
};

// Reads from a byte span.
class SpanBuf final : public std::streambuf {
public:
    explicit SpanBuf(ByteSpan in) {
        if (in.empty())
            return;
        // The get area is only read.
        char* p = const_cast<char*>(reinterpret_cast<const char*>(in.data()));
        setg(p, p, p + in.size());
    }
};

// Most-significant-bit-first reader for the header (Kanzi's bit order).
class Bits {
public:
    explicit Bits(ByteSpan in) : in_(in) {}
    std::optional<std::uint64_t> take(unsigned n) {
        std::uint64_t v = 0;
        for (unsigned i = 0; i < n; ++i, ++pos_) {
            if (pos_ / 8 >= in_.size())
                return std::nullopt;
            v = (v << 1) | ((in_[pos_ / 8] >> (7 - pos_ % 8)) & 1u);
        }
        return v;
    }

private:
    ByteSpan in_;
    std::uint64_t pos_ = 0;
};

Status check_header(ByteSpan in, const ParamValues& p, std::uint64_t raw) {
    const auto bad = [](const char* what) {
        return make_error(ErrorCode::corrupt, std::string("kanzi: ") + what);
    };
    Bits b(in);
    const auto type = b.take(32), version = b.take(4), checksum = b.take(2), entropy = b.take(5),
               transform = b.take(48), block = b.take(28), size_mask = b.take(2);
    if (!type || !version || !checksum || !entropy || !transform || !block || !size_mask)
        return bad("truncated stream header");
    if (*type != kStreamType)
        return bad("not a Kanzi stream");
    if (*version != kStreamVersion)
        return bad("unsupported bitstream version");
    if (*checksum != 0)
        return bad("unexpected block checksums");
    const auto level = static_cast<std::size_t>(p[0]);
    if (*entropy != static_cast<std::uint64_t>(kanzi::EntropyEncoderFactory::getType(kEntropy[level])))
        return bad("entropy coder differs from the stored level");
    if (*transform != kanzi::TransformFactory<kanzi::byte>::getType(transforms_of(p)))
        return bad("transforms differ from the stored parameters");
    if ((*block << 4) != block_size(p, raw))
        return bad("block size differs from the stored parameters");
    std::uint64_t size = 0;
    if (*size_mask != 0) {
        const auto s = b.take(16 * static_cast<unsigned>(*size_mask));
        if (!s)
            return bad("truncated stream header");
        size = *s;
    }
    if (size != raw)
        return bad("declared size differs from the recorded size");
    const auto padding = b.take(15);
    if (!padding)
        return bad("truncated stream header");
    if (*padding != 0)
        return bad("non-zero header padding bits");
    return {};
}

class KanziCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::kanzi,
            .version = 2,
            .kind = MethodKind::codec,
            .key = "kanzi",
            .display_name = "Kanzi",
            .family = "LZ / BWT / context mixing, by level",
            .library = "Kanzi (kanzi-cpp)",
            .library_version = "2.6.0",
            .license = "Apache-2.0",
            .tier = Tier::extended,
            .params = kParams,
            .speed_note = "levels 1-4 fast, 5-7 moderate, 8-9 slow in both directions (context mixing)",
            .memory_note = "decoder: about 7 times the Kanzi block plus tables; levels 8-9 add models of "
                           "up to about 1.3 GiB",
            .suitable_for = "text and mixed data at levels 5-9; executables (EXE transform) at 4 and 8-9",
            .decoder_note = "Kanzi bitstream version 7 (kanzi-cpp 2.6.0; Kanzi's Java and Go ports read it)",
            // Kanzi's bitstream is specified by its implementation.
            .stable_public_format = false,
            .max_input = std::numeric_limits<std::uint32_t>::max(),
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "kanzi: dictionaries are not supported");
        const auto level = static_cast<std::size_t>(p[0]);
        Bytes out;
        AppendBuf buf(out);
        std::ostream os(&buf);
        try {
            kanzi::CompressedOutputStream cos(os, std::clamp(ctx.threads, 1, 64), kEntropy[level],
                                              transforms_of(p), static_cast<int>(block_size(p, in.size())), 0,
                                              in.size());
            for (std::size_t done = 0; done < in.size();) {
                const std::size_t n = std::min<std::size_t>(in.size() - done, 1u << 30);
                cos.write(reinterpret_cast<const char*>(in.data() + done), static_cast<std::streamsize>(n));
                done += n;
            }
            cos.close();
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "kanzi: out of memory");
        } catch (const std::exception& e) {
            return make_error(ErrorCode::internal, std::string("kanzi: ") + e.what());
        }
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "kanzi: unexpected dictionary reference");
        PACKER_TRY_STATUS(check_header(in, p, out.size()));
        SpanBuf buf(in);
        std::istream is(&buf);
        try {
            // One job: blocks are decoded one after the other, which bounds
            // the memory to one block's buffers and models.
            kanzi::CompressedInputStream cis(is, 1);
            for (std::size_t done = 0; done < out.size();) {
                const std::size_t n = std::min<std::size_t>(out.size() - done, 1u << 30);
                cis.read(reinterpret_cast<char*>(out.data() + done), static_cast<std::streamsize>(n));
                if (cis.gcount() <= 0)
                    return make_error(ErrorCode::corrupt, "kanzi: stream smaller than the recorded size");
                done += static_cast<std::size_t>(cis.gcount());
            }
            char extra = 0;
            cis.read(&extra, 1);
            if (cis.gcount() != 0)
                return make_error(ErrorCode::corrupt, "kanzi: stream larger than the recorded size");
            if (cis.getRead() != in.size())
                return make_error(ErrorCode::corrupt, "kanzi: trailing data after the stream");
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "kanzi: out of memory");
        } catch (const std::exception& e) {
            return make_error(ErrorCode::corrupt, std::string("kanzi: ") + e.what());
        }
        return {};
    }

    // The decoder keeps one Kanzi block: repeats farther apart are not seen.
    std::uint64_t dictionary_size(const ParamValues& p, std::uint64_t raw) const override {
        return block_size(p, raw);
    }

    std::optional<ParamValues> limit_dictionary(const ParamValues& p, std::uint64_t raw,
                                                std::uint64_t max_bytes) const override {
        if (dictionary_size(p, raw) <= max_bytes)
            return p;
        if (max_bytes < kMiB)
            return std::nullopt;
        ParamValues q = p;
        q[1] = static_cast<std::int64_t>(std::min<std::uint64_t>(256, max_bytes / kMiB));
        return q;
    }

    // The output, Kanzi's input and output buffers (3 blocks), the transforms'
    // working arrays (BWT's inverse index takes 4 bytes per byte), 16 MiB of
    // tables (ROLZ matches, LZ hashes, text dictionaries), and the TPAQ
    // models of levels 8 and 9 (TPAQPredictor's sizes; level 9 quadruples
    // them).
    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw) const override {
        const std::uint64_t b = block_size(p, raw);
        std::uint64_t m = raw + 7 * b + 16 * kMiB;
        if (p[0] >= 8) {
            const std::uint64_t x = p[0] == 9 ? 4 : 1;
            const std::uint64_t hashes = 4 * x * std::min<std::uint64_t>(1u << 24, 16 * b);
            m += x * tpaq_states(b) + hashes + x * (1u << 16) * 76 + (1u << 24) + (1u << 16) +
                 std::min<std::uint64_t>(b, 64 * kMiB);
        }
        return m;
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw) const override {
        return decode_memory(p, raw) + raw;
    }

    std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw,
                                          std::uint64_t max_bytes) const override {
        if (encode_memory(p, raw) <= max_bytes)
            return p;
        const std::int64_t cur_block_mib = std::clamp<std::int64_t>(
            static_cast<std::int64_t>((block_size(p, raw) + kMiB - 1) / kMiB), 1, 256);
        auto scan_b = [&](ParamValues q) -> std::optional<ParamValues> {
            for (std::int64_t bm = cur_block_mib; bm >= 1; --bm) {
                q[1] = bm;
                if (encode_memory(q, raw) <= max_bytes)
                    return q;
            }
            return std::nullopt;
        };
        if (auto q = scan_b(p))
            return q;
        if (p[0] >= 8) {
            constexpr std::int64_t kLevels[] = {7, 6, 5, 4};
            for (const std::int64_t lv : kLevels) {
                ParamValues q = p;
                q[0] = lv;
                if (auto r = scan_b(q))
                    return r;
            }
        }
        return std::nullopt;
    }
};

} // namespace

const BlockMethod& kanzi() {
    static const KanziCodec c;
    return c;
}

} // namespace packer::codecs
