// bzip2 block codec (a complete .bz2 stream) via libbzip2 1.0.8. Stored
// parameter: block size (bounds decoder memory). The decoder checks the
// stream header's block size against it and runs under an allocation cap.
#include "codecs/alloc.hpp"
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <algorithm>
#include <bzlib.h>
#include <limits>
#include <utility>

// libbzip2 reports internal consistency failures (never caused by input data;
// the decoder returns BZ_DATA_ERROR for malformed streams) through this hook.
// Recording the failure and returning lets the adapter fail the call instead
// of terminating the process.
namespace {
thread_local bool g_bz_internal_error = false;
}
extern "C" void bz_internal_error(int) {
    g_bz_internal_error = true;
}

namespace packer::codecs {

bool bzip2_take_internal_error() noexcept {
    return std::exchange(g_bz_internal_error, false);
}

namespace {

enum : std::size_t { p_block, p_work };

constexpr ParamSpec kParams[] = {
    {.key = "block_size",
     .label = "Block size (x100 KB)",
     .help = "1-9: larger blocks compress better and need more memory (decoder about 4x the block size).",
     .min = 1,
     .max = 9,
     .def = 9,
     .stored = true},
    {.key = "work_factor",
     .label = "Work factor",
     .help = "Effort before falling back to the slower sort on highly repetitive input (1-250; 0 = library "
             "default "
             "30). Does not change the output format.",
     .min = 0,
     .max = 250,
     .def = 0,
     .stored = false},
};

void* bz_alloc(void* self, int n, int m) {
    if (n < 0 || m < 0)
        return nullptr;
    return CappedAllocator::calloc_cb(self, static_cast<std::size_t>(n), static_cast<std::size_t>(m));
}
void bz_free(void* self, void* p) {
    CappedAllocator::free_cb(self, p);
}

class Bzip2Codec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::bzip2,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "bzip2",
            .display_name = "bzip2",
            .family = "Burrows-Wheeler transform + MTF + Huffman",
            .library = "libbzip2",
            .library_version = "1.0.8",
            .license = "bzip2-1.0.6",
            .tier = Tier::extended,
            .params = kParams,
            .speed_note = "encode ~10-20 MB/s, decode ~30-60 MB/s",
            .memory_note = "decoder: about 100 KB + 4 x block size (up to ~3.7 MB)",
            .suitable_for = "text and source code; compatibility with bzip2 tooling",
            .decoder_note = "complete .bz2 stream; bzip2/libbzip2 reads the payload",
            .stable_public_format = true,
            .max_input = std::numeric_limits<unsigned int>::max(),
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "bzip2: dictionaries are not supported");
        if (in.size() > std::numeric_limits<unsigned int>::max())
            return make_error(ErrorCode::limit_exceeded, "bzip2: block too large");
        // Worst case from the bzip2 documentation: 1% + 600 bytes.
        Bytes out(in.size() + in.size() / 100 + 601);
        unsigned int n = static_cast<unsigned int>(out.size());
        g_bz_internal_error = false;
        char none = 0; // libbzip2 rejects a null source pointer even for zero bytes
        const int r = BZ2_bzBuffToBuffCompress(
            reinterpret_cast<char*>(out.data()), &n,
            in.empty() ? &none : const_cast<char*>(reinterpret_cast<const char*>(in.data())),
            static_cast<unsigned int>(in.size()), static_cast<int>(p[p_block]), 0,
            static_cast<int>(p[p_work]));
        if (g_bz_internal_error)
            return make_error(ErrorCode::internal, "bzip2: internal error");
        if (r != BZ_OK)
            return make_error(r == BZ_MEM_ERROR ? ErrorCode::out_of_memory : ErrorCode::internal,
                              "bzip2: compression failed (" + std::to_string(r) + ")");
        out.resize(n);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "bzip2: unexpected dictionary reference");
        // Header "BZh" + block size digit; it must not exceed the recorded size.
        if (in.size() < 4 || in[0] != 'B' || in[1] != 'Z' || in[2] != 'h' || in[3] < '1' || in[3] > '9')
            return make_error(ErrorCode::corrupt, "bzip2: not a bzip2 stream");
        if (in[3] - '0' > p[p_block])
            return make_error(ErrorCode::corrupt, "bzip2: stream block size exceeds the recorded parameters");
        if (in.size() > std::numeric_limits<unsigned int>::max() ||
            out.size() > std::numeric_limits<unsigned int>::max())
            return make_error(ErrorCode::corrupt, "bzip2: block larger than supported");
        CappedAllocator cap(decode_memory(p, out.size()) - out.size());
        bz_stream s{};
        s.bzalloc = bz_alloc;
        s.bzfree = bz_free;
        s.opaque = &cap;
        if (BZ2_bzDecompressInit(&s, 0, 0) != BZ_OK)
            return make_error(ErrorCode::out_of_memory, "bzip2: cannot initialize");
        s.next_in = const_cast<char*>(reinterpret_cast<const char*>(in.data()));
        s.avail_in = static_cast<unsigned int>(in.size());
        s.next_out = reinterpret_cast<char*>(out.data());
        s.avail_out = static_cast<unsigned int>(out.size());
        g_bz_internal_error = false;
        int r = BZ_OK;
        // An empty output buffer makes the library report BZ_OK without progress.
        char spare = 0;
        if (out.empty()) {
            s.next_out = &spare;
            s.avail_out = 1;
        }
        while (r == BZ_OK) {
            const unsigned in_before = s.avail_in, out_before = s.avail_out;
            r = BZ2_bzDecompress(&s);
            if (r == BZ_OK && s.avail_in == in_before && s.avail_out == out_before)
                break;
        }
        const unsigned produced =
            static_cast<unsigned>(out.size()) - (out.empty() ? s.avail_out - 1 : s.avail_out);
        const unsigned left = s.avail_in;
        BZ2_bzDecompressEnd(&s);
        if (g_bz_internal_error)
            return make_error(ErrorCode::corrupt, "bzip2: internal error while decoding");
        if (cap.exceeded())
            return make_error(ErrorCode::corrupt, "bzip2: stream needs more memory than recorded");
        if (cap.out_of_memory())
            return make_error(ErrorCode::out_of_memory, "bzip2: out of memory");
        if (r != BZ_STREAM_END) {
            if (r == BZ_OK && produced >= out.size() && !out.empty())
                return make_error(ErrorCode::corrupt, "bzip2: stream larger than the recorded size");
            if (r == BZ_OK)
                return make_error(ErrorCode::corrupt, "bzip2: truncated stream");
            return make_error(ErrorCode::corrupt, "bzip2: malformed stream (" + std::to_string(r) + ")");
        }
        if (produced != out.size())
            return make_error(ErrorCode::corrupt, "bzip2: stream size differs from the recorded size");
        if (left != 0)
            return make_error(ErrorCode::corrupt, "bzip2: trailing data after the stream");
        return {};
    }

    std::uint64_t dictionary_size(const ParamValues& p, std::uint64_t) const override {
        return 100000ull * static_cast<std::uint64_t>(p[p_block]);
    }

    std::optional<ParamValues> limit_dictionary(const ParamValues& p, std::uint64_t raw_size,
                                                std::uint64_t max_bytes) const override {
        if (dictionary_size(p, raw_size) <= max_bytes)
            return p;
        if (max_bytes < 100000)
            return std::nullopt;
        ParamValues q = p;
        q[p_block] = static_cast<std::int64_t>(std::min<std::uint64_t>(9, max_bytes / 100000));
        return q;
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        // libbzip2: 100 KB + 4 x (block size x 100,000) for the fast decoder.
        return raw_size + (128u << 10) + 4ull * 100000ull * static_cast<std::uint64_t>(p[p_block]) +
               (64u << 10);
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        return raw_size * 2 + 8ull * 100000ull * static_cast<std::uint64_t>(p[p_block]) + (512u << 10);
    }

    std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw_size,
                                          std::uint64_t max_bytes) const override {
        if (encode_memory(p, raw_size) <= max_bytes)
            return p;
        ParamValues q = p;
        for (std::int64_t b = p[p_block] - 1; b >= 1; --b) {
            q[p_block] = b;
            if (encode_memory(q, raw_size) <= max_bytes)
                return q;
        }
        return std::nullopt;
    }
};

} // namespace

const BlockMethod& bzip2() {
    static const Bzip2Codec c;
    return c;
}

} // namespace packer::codecs
