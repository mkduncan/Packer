// bzip2 stream reconstruction (D-0058). Finds bzip2 streams (a "BZh1".."BZh9"
// header followed by a block header) anywhere in a file and keeps each stream
// that the pinned libbzip2 1.0.8 re-creates byte for byte from its
// decompressed data with the block size of its header, the only setting that
// changes libbzip2's output. The derived stream's parts are the residual (the
// input without those streams' bytes) and the concatenated decompressed data;
// its parameters are the stream table (docs/format/methods.md). Method
// version 1 is bound to libbzip2 1.0.8 (Section 2.8).
#include "codecs/codecs.hpp"
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <bzlib.h>
#include <cstring>
#include <format>
#include <optional>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 64; // smaller streams do not repay their table entry
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxParams = 65536; // derived-stream parameter limit (format-v1)
constexpr std::size_t kChunk = 65536;     // output granularity, forward and inverse
constexpr std::size_t kFeed = 1u << 30;   // input bytes handed to libbzip2 per call
constexpr int kWorkFactor = 30;           // the library default; it does not change the output

constexpr std::uint8_t kBlockMagic[] = {0x31, 0x41, 0x59, 0x26, 0x53, 0x59};

struct Stream {
    std::uint64_t offset = 0, length = 0; // in the input
    int level = 9;                        // block size digit of the header
    Bytes data;
};

struct Unpacked {
    std::size_t body = 0;
    Bytes data;
};

// Decompresses the bzip2 stream at the start of `in`: its length and output,
// or nothing when it is not a complete stream or would decompress to more
// than `max_out` bytes. `produced` is set to the bytes decompressed either
// way.
std::optional<Unpacked> decompress(ByteSpan in, std::uint64_t max_out, std::uint64_t& produced) {
    bz_stream s{};
    if (BZ2_bzDecompressInit(&s, 0, 0) != BZ_OK)
        return std::nullopt;
    codecs::bzip2_take_internal_error();
    Unpacked r;
    std::array<char, kChunk> buf;
    std::size_t fed = 0;
    int ret = BZ_OK;
    while (true) {
        if (s.avail_in == 0 && fed < in.size()) {
            const std::size_t n = std::min(in.size() - fed, kFeed);
            s.next_in = const_cast<char*>(reinterpret_cast<const char*>(in.data() + fed));
            s.avail_in = static_cast<unsigned>(n);
            fed += n;
        }
        const unsigned in_before = s.avail_in;
        s.next_out = buf.data();
        s.avail_out = static_cast<unsigned>(buf.size());
        ret = BZ2_bzDecompress(&s);
        const std::size_t got = buf.size() - s.avail_out;
        if (got > max_out - r.data.size()) {
            ret = BZ_MEM_ERROR;
            break;
        }
        r.data.insert(r.data.end(), buf.data(), buf.data() + got);
        if (ret != BZ_OK)
            break; // BZ_STREAM_END or an error
        if (got == 0 && s.avail_in == in_before && fed == in.size())
            break; // truncated
    }
    const std::size_t left = s.avail_in;
    produced = r.data.size();
    BZ2_bzDecompressEnd(&s);
    if (ret != BZ_STREAM_END || codecs::bzip2_take_internal_error())
        return std::nullopt;
    r.body = fed - left;
    return r;
}

// Runs the pinned encoder over `data` at block size `level`, handing each
// output chunk to `sink`, which returns false to stop. True when the stream
// completed with every chunk accepted. Input and output are fed identically
// in both directions.
template <typename Sink>
bool run_bzip2(ByteSpan data, int level, Sink&& sink) {
    bz_stream s{};
    if (BZ2_bzCompressInit(&s, level, 0, kWorkFactor) != BZ_OK)
        return false;
    codecs::bzip2_take_internal_error();
    std::array<char, kChunk> buf;
    std::size_t fed = 0;
    bool ok = false;
    while (true) {
        if (s.avail_in == 0 && fed < data.size()) {
            const std::size_t n = std::min(data.size() - fed, kFeed);
            s.next_in = const_cast<char*>(reinterpret_cast<const char*>(data.data() + fed));
            s.avail_in = static_cast<unsigned>(n);
            fed += n;
        }
        s.next_out = buf.data();
        s.avail_out = static_cast<unsigned>(buf.size());
        const int ret = BZ2_bzCompress(&s, fed == data.size() ? BZ_FINISH : BZ_RUN);
        const std::size_t got = buf.size() - s.avail_out;
        if (ret != BZ_RUN_OK && ret != BZ_FINISH_OK && ret != BZ_STREAM_END)
            break;
        if (got && !sink(ByteSpan(reinterpret_cast<const std::uint8_t*>(buf.data()), got)))
            break;
        if (ret == BZ_STREAM_END) {
            ok = true;
            break;
        }
    }
    BZ2_bzCompressEnd(&s);
    return !codecs::bzip2_take_internal_error() && ok;
}

bool reproduces(ByteSpan data, ByteSpan body, int level, const std::stop_token& stop) {
    std::size_t pos = 0;
    const bool done = run_bzip2(data, level, [&](ByteSpan out) {
        if (stop.stop_requested())
            return false;
        if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0)
            return false;
        pos += out.size();
        return true;
    });
    return done && pos == body.size();
}

bool stream_header(ByteSpan in, std::size_t pos) {
    return in.size() - pos >= 10 && in[pos] == 'B' && in[pos + 1] == 'Z' && in[pos + 2] == 'h' &&
           in[pos + 3] >= '1' && in[pos + 3] <= '9' &&
           std::memcmp(in.data() + pos + 4, kBlockMagic, sizeof kBlockMagic) == 0;
}

class Finder {
public:
    Finder(ByteSpan in, const TransformContext& ctx) : in_(in), stop_(ctx.stop) {
        budget_ =
            ctx.max_expansion > in.size() ? ctx.max_expansion - in.size() : (ctx.max_expansion ? 0 : ~0ull);
    }

    void run() {
        for (std::size_t pos = 0; pos + 10 <= in_.size() && streams.size() < kMaxStreams;) {
            if (stop_.stop_requested())
                return;
            const void* b = std::memchr(in_.data() + pos, 'B', in_.size() - pos);
            if (!b)
                return;
            pos = static_cast<std::size_t>(static_cast<const std::uint8_t*>(b) - in_.data());
            if (!stream_header(in_, pos)) {
                ++pos;
                continue;
            }
            // Every byte decompressed counts, whether or not libbzip2
            // reproduces the stream (D-0062).
            std::uint64_t produced = 0;
            auto u = decompress(in_.subspan(pos), budget_, produced);
            budget_ -= produced;
            if (!u) {
                ++pos;
                continue;
            }
            const ByteSpan body = in_.subspan(pos, u->body);
            const int level = in_[pos + 3] - '0';
            if (body.size() >= kMinBody && table_bytes_ + 32 <= kMaxParams &&
                reproduces(u->data, body, level, stop_)) {
                table_bytes_ += 32;
                streams.push_back({pos, body.size(), level, std::move(u->data)});
            } else if (!stop_.stop_requested() && body.size() >= kMinBody) {
                ++unmatched;
            }
            pos += u->body;
        }
    }

    std::vector<Stream> streams;
    std::size_t unmatched = 0;

private:
    ByteSpan in_;
    std::stop_token stop_;
    std::uint64_t budget_ = 0;
    std::size_t table_bytes_ = 8;
};

class Bzip2Rebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::bzip2_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "bzip2-rebuild";
            m.display_name = "bzip2 reconstruction (libbzip2 1.0.8)";
            m.family = "precompression: decompress, then exact re-compress";
            m.library = "libbzip2";
            m.library_version = "1.0.8";
            m.license = "bzip2-1.0.6";
            m.tier = Tier::core;
            m.speed_note =
                "forward: decompress plus one re-compression that stops at the first differing byte; "
                "inverse: one compression per stream";
            m.memory_note = "whole stream in memory: input, residual, and decompressed data";
            m.suitable_for =
                "bzip2 files and bzip2 streams inside files, written by bzip2/libbzip2 or pbzip2";
            m.decoder_note =
                "re-runs the pinned libbzip2 1.0.8 compressor; stream table in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = true;
            m.stable_public_format = false;
            m.max_input = 2ull << 30;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() > info().max_input)
            return std::optional<TransformOutput>{};
        Finder f(input, ctx);
        f.run();
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (f.streams.empty())
            return std::optional<TransformOutput>{};
        TransformOutput out;
        Writer w;
        w.varint(f.streams.size());
        Bytes residual, data;
        std::vector<std::uint64_t> starts; // of each stream's decompressed data
        std::uint64_t at = 0, body = 0;
        for (const auto& s : f.streams) {
            starts.push_back(data.size());
            w.u8(static_cast<std::uint8_t>(s.level));
            w.varint(s.data.size());
            w.varint(s.offset - at);
            w.varint(s.length);
            residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                            input.begin() + static_cast<std::ptrdiff_t>(s.offset));
            at = s.offset + s.length;
            body += s.length;
            data.insert(data.end(), s.data.begin(), s.data.end());
        }
        residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at), input.end());
        out.note =
            std::format("{} bzip2 stream{} rebuilt with libbzip2 1.0.8: {} compressed bytes, {} decompressed",
                        f.streams.size(), f.streams.size() == 1 ? "" : "s", body, data.size());
        if (f.unmatched)
            out.note += std::format("; {} stream{} not reproducible by libbzip2 1.0.8 kept as is",
                                    f.unmatched, f.unmatched == 1 ? "" : "s");
        out.params = w.take();
        out.parts.push_back(std::move(residual));
        out.parts.push_back(std::move(data));
        if (starts.size() > 1)
            out.part_boundaries = {{}, std::move(starts)};
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](std::string what) {
            return make_error(ErrorCode::corrupt, "bzip2-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], data = parts[1];
        Reader r(params, "bzip2-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0)
            return corrupt("empty stream table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, dp = 0, total_blk = 0;
        const std::uint64_t max_total_blk = std::max<std::uint64_t>(128ull << 20, data.size() * 32);
        auto copy_residual = [&](std::uint64_t n) -> Status {
            if (n > residual.size() - rp || n > expected_size - out.size())
                return corrupt("residual out of range");
            out.insert(out.end(), residual.begin() + static_cast<std::ptrdiff_t>(rp),
                       residual.begin() + static_cast<std::ptrdiff_t>(rp + n));
            rp += n;
            return {};
        };
        for (std::uint64_t k = 0; k < count; ++k) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint8_t level, r.u8());
            if (level < 1 || level > 9)
                return corrupt("invalid block size");
            const std::uint64_t blk_cost = std::uint64_t{level} * 900000ull;
            if (blk_cost > max_total_blk - total_blk)
                return corrupt("cumulative bzip2 block budget exceeded");
            total_blk += blk_cost;
            PACKER_TRY_ASSIGN(const std::uint64_t dsize, r.varint());
            if (dsize > data.size() - dp)
                return corrupt("decompressed data out of range");
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t len, r.varint());
            PACKER_TRY_STATUS(copy_residual(gap));
            if (len == 0 || len > expected_size - out.size())
                return corrupt("stream out of range");
            const std::size_t start = out.size();
            const bool done =
                run_bzip2(data.subspan(static_cast<std::size_t>(dp), static_cast<std::size_t>(dsize)), level,
                          [&](ByteSpan c) {
                              if (c.size() > len - (out.size() - start))
                                  return false;
                              out.insert(out.end(), c.begin(), c.end());
                              return true;
                          });
            if (!done || out.size() - start != len)
                return corrupt("re-compressed stream differs in size from the recorded stream");
            dp += dsize;
        }
        PACKER_TRY_STATUS(r.expect_end());
        if (dp != data.size())
            return corrupt("unused decompressed data");
        PACKER_TRY_STATUS(copy_residual(residual.size() - rp));
        if (out.size() != expected_size)
            return corrupt("reconstructed size differs from the recorded size");
        return out;
    }
};

} // namespace

const StreamTransform& bzip2_rebuild() {
    static const Bzip2Rebuild t;
    return t;
}

} // namespace packer::transforms
