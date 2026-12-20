// DEFLATE reconstruction (D-0027). Finds DEFLATE streams
// in gzip members, ZIP entries (method 8), PNG image data, and zlib streams
// anywhere in a file, and keeps each stream that the pinned reference zlib
// 1.3.1 re-creates byte for byte from its inflated data with some setting of
// level, memLevel, window size, and strategy. The derived stream's parts are
// the residual (the input without those streams' bytes) and the concatenated
// inflated data; its parameters are the stream table (docs/format/methods.md).
// Method version 1 is bound to zlib 1.3.1: another encoder version needs a
// new method version, and version 1 must stay decodable.
#include "codecs/codecs.hpp"
#include "codecs/zopfli_oom.h"
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/batch_pool.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <libdeflate.h>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <zlib.h>
#include <zopfli/deflate.h>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 64; // smaller streams do not repay their table entry
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxSegments = 1u << 16;     // per stream (PNG image data chunks)
constexpr std::size_t kMaxParams = 65536;          // derived-stream parameter limit (format-v1)
constexpr std::size_t kChunk = 16384;              // deflate output granularity, forward and inverse
constexpr std::size_t kFeed = 1u << 30;            // input bytes handed to zlib per call
constexpr std::size_t kMaxZopfli = 64u << 10;      // upper bound per Zopfli stream (forward and inverse)
constexpr std::size_t kMaxZopfliTotal = 64u << 10; // upper bound on matched Zopfli bytes per record

// strategy >> 4 selects the pinned encoder family in method version 2:
//   0x00..0x04  zlib 1.3.1 (level 1-9, mem_level 1-9, window_bits 9-15, strategy 0-4)
//   0x10        libdeflate 1.24 (level 1-12, mem_level 15, window_bits 15)
//   0x20, 0x21  Zopfli 1.0.3 (level = iterations 1-15, mem_level 15, window_bits 15,
//               bit 0 = blocksplitting; inflated size <= 64 KiB)
struct ZParams {
    int level = 6, mem_level = 8, window_bits = 15, strategy = Z_DEFAULT_STRATEGY;
    bool operator==(const ZParams&) const = default;
};

bool valid_v1(const ZParams& p) {
    return p.level >= 1 && p.level <= 9 && p.mem_level >= 1 && p.mem_level <= 9 && p.window_bits >= 9 &&
           p.window_bits <= 15 && p.strategy >= 0 && p.strategy <= 4;
}

bool valid(const ZParams& p, std::uint64_t isize = 0, std::uint16_t method_version = 2) {
    if (method_version == 1 || (p.strategy & 0xF0) == 0)
        return valid_v1(p);
    if (p.strategy == 0x10)
        return p.level >= 1 && p.level <= 12 && p.mem_level == 15 && p.window_bits == 15;
    if (p.strategy == 0x20 || p.strategy == 0x21)
        return p.level >= 1 && p.level <= 15 && p.mem_level == 15 && p.window_bits == 15 &&
               isize <= kMaxZopfli;
    return false;
}

struct Segment {
    std::uint64_t offset = 0, length = 0; // in the input
};

struct Stream {
    std::vector<Segment> segments;
    ZParams p;
    Bytes inflated;
};

struct Inflated {
    std::size_t body = 0;
    Bytes data;
};

// Inflates the raw DEFLATE stream at the start of `in`: its length and
// output, or nothing when it is not a complete stream or would inflate to
// more than `max_out` bytes. `produced` is set to the bytes inflated either
// way.
std::optional<Inflated> inflate_raw(ByteSpan in, std::uint64_t max_out, std::uint64_t& produced) {
    z_stream z{};
    if (inflateInit2(&z, -15) != Z_OK)
        return std::nullopt;
    Inflated r;
    std::array<Bytef, 65536> buf{};
    std::size_t fed = 0;
    int ret = Z_OK;
    while (true) {
        if (z.avail_in == 0 && fed < in.size()) {
            const std::size_t n = std::min(in.size() - fed, kFeed);
            z.next_in = const_cast<Bytef*>(in.data() + fed);
            z.avail_in = static_cast<uInt>(n);
            fed += n;
        }
        z.next_out = buf.data();
        z.avail_out = static_cast<uInt>(buf.size());
        ret = inflate(&z, Z_NO_FLUSH);
        const std::size_t got = buf.size() - z.avail_out;
        if (got > max_out - r.data.size()) {
            ret = Z_MEM_ERROR;
            break;
        }
        r.data.insert(r.data.end(), buf.data(), buf.data() + got);
        if (ret != Z_OK)
            break; // Z_STREAM_END, an error, or Z_BUF_ERROR (truncated)
    }
    if (ret == Z_STREAM_END)
        r.body = static_cast<std::size_t>(z.next_in - in.data());
    produced = r.data.size();
    inflateEnd(&z);
    if (ret != Z_STREAM_END)
        return std::nullopt;
    return r;
}

// Runs the pinned encoder over `data`, handing each output chunk to `sink`,
// which returns false to stop. True when the stream completed with every
// chunk accepted. Input and output are fed identically in both directions.
template <typename Sink>
bool run_deflate(ByteSpan data, const ZParams& p, Sink&& sink, std::size_t max_body = ~std::size_t{0},
                 bool* oom = nullptr) {
    if (p.strategy == 0x10) {
        libdeflate_compressor* c = libdeflate_alloc_compressor(p.level);
        if (!c) {
            if (oom)
                *oom = true;
            return false;
        }
        const std::size_t cap =
            max_body != ~std::size_t{0} ? max_body : libdeflate_deflate_compress_bound(c, data.size());
        Bytes out(cap);
        static constexpr std::uint8_t kEmpty = 0;
        std::uint8_t dummy_out = 0;
        const std::size_t n =
            out.empty() && !data.empty()
                ? 0
                : libdeflate_deflate_compress(c, data.empty() ? &kEmpty : data.data(), data.size(),
                                              out.empty() ? &dummy_out : out.data(), out.size());
        libdeflate_free_compressor(c);
        if (n == 0)
            return false;
        return sink(ByteSpan(out.data(), n));
    }
    if (p.strategy == 0x20 || p.strategy == 0x21) {
        if (data.size() > kMaxZopfli)
            return false;
        ZopfliOptions zo;
        ZopfliInitOptions(&zo);
        zo.numiterations = p.level;
        zo.blocksplitting = (p.strategy & 1) != 0 ? 1 : 0;
        unsigned char bp = 0;
        unsigned char* out = nullptr;
        std::size_t size = 0;
        if (!packer_zopfli_deflate(&zo, 2, 1, data.data(), data.size(), &bp, &out, &size)) {
            if (oom)
                *oom = true;
            return false;
        }
        const std::unique_ptr<unsigned char, decltype(&std::free)> owned(out, &std::free);
        if (!out)
            return false;
        return sink(ByteSpan(out, size));
    }
    z_stream z{};
    const int init_rc = deflateInit2(&z, p.level, Z_DEFLATED, -p.window_bits, p.mem_level, p.strategy);
    if (init_rc != Z_OK) {
        if (init_rc == Z_MEM_ERROR && oom)
            *oom = true;
        return false;
    }
    std::array<Bytef, kChunk> buf{};
    std::size_t fed = 0;
    bool ok = false;
    while (true) {
        if (z.avail_in == 0 && fed < data.size()) {
            const std::size_t n = std::min(data.size() - fed, kFeed);
            z.next_in = const_cast<Bytef*>(data.data() + fed);
            z.avail_in = static_cast<uInt>(n);
            fed += n;
        }
        z.next_out = buf.data();
        z.avail_out = static_cast<uInt>(buf.size());
        const int ret = deflate(&z, fed == data.size() ? Z_FINISH : Z_NO_FLUSH);
        const std::size_t got = buf.size() - z.avail_out;
        if (ret == Z_STREAM_ERROR || (ret == Z_BUF_ERROR && got == 0))
            break;
        if (got && !sink(ByteSpan(buf.data(), got)))
            break;
        if (ret == Z_STREAM_END) {
            ok = true;
            break;
        }
    }
    deflateEnd(&z);
    return ok;
}

// `give_up` is polled between output chunks: a try stops once it returns true.
bool reproduces(ByteSpan inflated, ByteSpan body, const ZParams& p, const std::function<bool()>& give_up = {},
                bool* oom = nullptr) {
    if (give_up && give_up())
        return false;
    std::size_t pos = 0;
    const bool done = run_deflate(
        inflated, p,
        [&](ByteSpan out) {
            if (give_up && give_up())
                return false;
            if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0)
                return false;
            pos += out.size();
            return true;
        },
        body.size(), oom);
    return done && pos == body.size();
}

// Settings to try, most likely first. `level_class` is the zlib header's
// FLEVEL or the gzip XFL hint (-1: none). Z_FILTERED changes the output only
// at levels 4-9. In v2, also searches Z_RLE / Z_FIXED / Z_HUFFMAN_ONLY,
// libdeflate 1.24 (levels 1-12), and Zopfli 1.0.3 (for streams <= 64 KiB).
std::vector<ZParams> search_order(int level_class, int window_bits, bool filtered_first,
                                  std::uint8_t first_byte, std::size_t inflated_size,
                                  const std::optional<ZParams>& last) {
    std::vector<int> levels;
    switch (level_class) {
    case 0:
        levels = {1};
        break;
    case 1:
        levels = {5, 4, 3, 2};
        break;
    case 2:
        levels = {6};
        break;
    case 3:
        levels = {9, 8, 7};
        break;
    default:
        break;
    }
    for (int l : {6, 9, 1, 5, 4, 3, 2, 7, 8})
        if (std::find(levels.begin(), levels.end(), l) == levels.end())
            levels.push_back(l);
    std::vector<ZParams> v;
    auto push = [&](const ZParams& p) {
        if (std::find_if(v.begin(), v.end(), [&](const ZParams& q) { return q == p; }) == v.end())
            v.push_back(p);
    };
    const bool single_block = (first_byte & 1u) != 0;
    if (last && last->window_bits == window_bits &&
        (last->strategy < 0x20 ||
         (inflated_size <= kMaxZopfli && ((last->strategy & 1) == 0) == single_block)))
        push(*last);
    if (((first_byte >> 1) & 3u) == 1u) { // fixed-Huffman first block
        for (const int l : {6, 9, 1})
            push({l, 8, window_bits, Z_FIXED});
    }
    const std::array<int, 2> strategies = filtered_first ? std::array<int, 2>{Z_FILTERED, Z_DEFAULT_STRATEGY}
                                                         : std::array<int, 2>{Z_DEFAULT_STRATEGY, Z_FILTERED};
    for (const int s : strategies)
        for (const int l : levels) {
            if (s == Z_FILTERED && l < 4)
                continue;
            for (const int m : {8, 9})
                push({l, m, window_bits, s});
        }
    for (const int l : {6, 9, 1})
        push({l, 8, window_bits, Z_RLE});
    push({1, 8, window_bits, Z_HUFFMAN_ONLY});
    if (((first_byte >> 1) & 3u) != 1u)
        push({6, 8, window_bits, Z_FIXED});
    if (window_bits == 15) {
        for (const int l : {6, 12, 9, 1, 5, 7, 3, 2, 4, 8, 10, 11})
            push({l, 15, 15, 0x10});
        if (inflated_size <= kMaxZopfli) {
            // For streams <= kMaxZopfli (64 KiB << ZOPFLI_MASTER_BLOCK_SIZE)
            // with compressed size < inflated size (ruling out uncompressed
            // splits), blocksplitting=0 (0x20) always emits a single DEFLATE
            // block (BFINAL=1, bit 0 of first_byte). Only multi-block streams
            // (BFINAL=0) need blocksplitting=1 (0x21), avoiding Zopfli's O(N^2)
            // FindMinimum scan on small single-block inputs (D-0059).
            const int split = single_block ? 0 : 1;
            push({15, 15, 15, 0x20 | split});
            push({5, 15, 15, 0x20 | split});
        }
    }
    return v;
}

bool zlib_header(std::uint8_t cmf, std::uint8_t flg) {
    return (cmf & 0x0F) == 8 && (cmf >> 4) >= 1 && (cmf >> 4) <= 7 && (flg & 0x20) == 0 &&
           ((static_cast<unsigned>(cmf) << 8) | flg) % 31 == 0;
}

struct Range {
    std::uint64_t begin = 0, end = 0;
};

// Where compressed bytes may lie: `areas` in the input, read as one logical
// sequence (several areas only for PNG image data); the DEFLATE body starts
// `skip` bytes into that sequence.
struct Site {
    std::vector<Segment> areas;
    std::uint64_t skip = 0;
    int window_bits = 15;
    int level_class = -1;
    bool filtered_first = false;
};

std::uint32_t be32(ByteSpan b, std::size_t at) {
    return (std::uint32_t{b[at]} << 24) | (std::uint32_t{b[at + 1]} << 16) | (std::uint32_t{b[at + 2]} << 8) |
           b[at + 3];
}
std::uint32_t le16(ByteSpan b, std::size_t at) {
    return b[at] | (std::uint32_t{b[at + 1]} << 8);
}
std::uint32_t le32(ByteSpan b, std::size_t at) {
    return le16(b, at) | (le16(b, at + 2) << 16);
}

class Finder {
public:
    Finder(ByteSpan in, const TransformContext& ctx)
        : in_(in), ctx_(ctx), threads_(std::max(1u, ctx.threads)), pool_(threads_) {
        budget_ =
            ctx.max_expansion > in.size() ? ctx.max_expansion - in.size() : (ctx.max_expansion ? 0 : ~0ull);
    }

    void run() {
        png();
        merge();
        gzip();
        merge();
        zip();
        merge();
        zlib_anywhere();
    }

    std::vector<Stream> streams;
    std::size_t unmatched = 0;
    DeflateShare share;
    std::atomic<bool> oom{false};
    // A rebuilt PNG image data stream: where it starts and the image header
    // (IHDR data) that png-unfilter needs (D-0058).
    std::optional<std::uint64_t> png_stream;
    ByteSpan png_header;

private:
    // Inflates and matches one site. Returns the body's input range when the
    // data inflated (whether or not zlib reproduced it).
    std::optional<Range> attempt(const Site& s) {
        if (full() || ctx_.expired())
            return std::nullopt;
        Bytes copy;
        ByteSpan logical;
        if (s.areas.size() == 1) {
            logical = in_.subspan(static_cast<std::size_t>(s.areas[0].offset),
                                  static_cast<std::size_t>(s.areas[0].length));
        } else {
            for (const auto& a : s.areas)
                copy.insert(copy.end(), in_.begin() + static_cast<std::ptrdiff_t>(a.offset),
                            in_.begin() + static_cast<std::ptrdiff_t>(a.offset + a.length));
            logical = copy;
        }
        if (s.skip >= logical.size())
            return std::nullopt;
        // Every byte inflated counts, whether or not zlib reproduces the
        // stream, so streams kept as they are cannot repeat the work (D-0062).
        std::uint64_t produced = 0;
        auto inf = inflate_raw(logical.subspan(static_cast<std::size_t>(s.skip)), budget_, produced);
        budget_ -= produced;
        if (!inf)
            return std::nullopt;
        const ByteSpan body = logical.subspan(static_cast<std::size_t>(s.skip), inf->body);
        // Map the body's logical range onto the input.
        std::vector<Segment> segs;
        std::uint64_t at = 0;
        const std::uint64_t b0 = s.skip, b1 = s.skip + inf->body;
        for (const auto& a : s.areas) {
            const std::uint64_t lo = std::max(at, b0), hi = std::min(at + a.length, b1);
            if (lo < hi)
                segs.push_back({a.offset + (lo - at), hi - lo});
            at += a.length;
        }
        const Range r{segs.front().offset, segs.back().offset + segs.back().length};
        if (body.size() < kMinBody) {
            share.deflate_bytes_skipped_small += body.size();
            return r;
        }
        if (inf->data.size() <= body.size() || segs.size() > kMaxSegments)
            return r;
        share.deflate_bytes_total += body.size();
        ++share.deflate_streams_total;
        const std::size_t table = 24 + 20 * segs.size(); // upper bound of its table entry
        if (table_bytes_ + table > kMaxParams)
            return r;
        if (const auto p = first_match(search_order(s.level_class, s.window_bits, s.filtered_first, body[0],
                                                    inf->data.size(), last_),
                                       inf->data, body)) {
            last_ = *p;
            if (p->strategy >= 0x20)
                zopfli_matched_bytes_ += inf->data.size();
            table_bytes_ += table;
            share.deflate_bytes_rebuilt += body.size();
            ++share.deflate_streams_rebuilt;
            streams.push_back({std::move(segs), *p, std::move(inf->data)});
            return r;
        }
        if (oom.load(std::memory_order_relaxed))
            return r;
        if (!ctx_.expired())
            ++unmatched;
        return r;
    }

    // The first settings in `order` that reproduce `body`. The most likely
    // (the previous stream's, or the header's hint) is tried alone; remaining
    // non-Zopfli candidates run `threads_` at a time with earliest-index tie
    // breaking, and Zopfli candidates run sequentially on the coordinating
    // thread in strict index order so `zopfli_budget_` draws are identical at
    // every thread count.
    std::optional<ZParams> first_match(const std::vector<ZParams>& order, ByteSpan inflated, ByteSpan body) {
        if (order.empty() || ctx_.expired() || oom.load(std::memory_order_relaxed))
            return std::nullopt;
        auto allow_non_zopfli = [&](const ZParams& p) -> bool {
            if (p.strategy == 0x10 && p.level >= 10 && inflated.size() > (64u << 10) && ctx_.deadline &&
                std::chrono::steady_clock::now() + std::chrono::milliseconds(1500) >= *ctx_.deadline)
                return false;
            return true;
        };
        auto try_zopfli = [&](const ZParams& p) -> bool {
            if (inflated.size() > kMaxZopfliTotal - zopfli_matched_bytes_)
                return false;
            // Block-splitting Zopfli (0x21) runs ZopfliBlockSplit (O(N^2) below
            // 1,024 LZ77 symbols; D-0059) before the uninterruptible encode pass
            // and therefore needs wider deadline headroom than single-block 0x20.
            const auto margin = p.strategy == 0x21 ? std::chrono::seconds(8) : std::chrono::seconds(3);
            if (ctx_.deadline && std::chrono::steady_clock::now() + margin >= *ctx_.deadline)
                return false;
            if (zopfli_budget_ < inflated.size())
                return false;
            zopfli_budget_ -= inflated.size();
            bool local_oom = false;
            const bool ok = reproduces(inflated, body, p, [&] { return ctx_.expired(); }, &local_oom);
            if (local_oom)
                oom.store(true, std::memory_order_relaxed);
            return ok;
        };
        if (order[0].strategy >= 0x20) {
            if (try_zopfli(order[0]))
                return order[0];
            if (oom.load(std::memory_order_relaxed))
                return std::nullopt;
        } else if (allow_non_zopfli(order[0])) {
            bool local_oom = false;
            if (reproduces(inflated, body, order[0], [&] { return ctx_.expired(); }, &local_oom))
                return order[0];
            if (local_oom) {
                oom.store(true, std::memory_order_relaxed);
                return std::nullopt;
            }
        }
        for (std::size_t idx = 1; idx < order.size();) {
            if (ctx_.expired() || oom.load(std::memory_order_relaxed))
                return std::nullopt;
            if (order[idx].strategy >= 0x20) {
                if (try_zopfli(order[idx]))
                    return order[idx];
                if (oom.load(std::memory_order_relaxed))
                    return std::nullopt;
                ++idx;
                continue;
            }
            // Contiguous run of non-Zopfli candidates: safe to evaluate in parallel
            // without touching zopfli_budget_, picking the lowest matching index.
            std::size_t run_end = idx + 1;
            while (run_end < order.size() && order[run_end].strategy < 0x20)
                ++run_end;
            std::atomic<std::size_t> found = order.size();
            for (std::size_t next = idx; next < run_end && found == order.size();) {
                if (ctx_.expired() || oom.load(std::memory_order_relaxed))
                    return std::nullopt;
                const std::size_t n = std::min<std::size_t>(threads_, run_end - next);
                pool_.run(n, [&](std::size_t k) {
                    const std::size_t i = next + k;
                    if (!allow_non_zopfli(order[i]))
                        return;
                    bool local_oom = false;
                    const bool ok = reproduces(
                        inflated, body, order[i],
                        [&] { return found < i || ctx_.expired() || oom.load(std::memory_order_relaxed); },
                        &local_oom);
                    if (local_oom) {
                        oom.store(true, std::memory_order_relaxed);
                        return;
                    }
                    if (!ok)
                        return;
                    std::size_t f = found;
                    while (i < f && !found.compare_exchange_weak(f, i)) {
                    }
                });
                next += n;
            }
            if (oom.load(std::memory_order_relaxed))
                return std::nullopt;
            if (found != order.size())
                return ctx_.expired() ? std::nullopt : std::optional<ZParams>(order[found]);
            idx = run_end;
        }
        return std::nullopt;
    }

    bool full() const { return streams.size() >= kMaxStreams; }

    // PNG: the zlib stream in the first run of IDAT chunks.
    void png() {
        static constexpr std::uint8_t sig[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        if (in_.size() < 8 || std::memcmp(in_.data(), sig, 8) != 0)
            return;
        Site s;
        for (std::size_t pos = 8; pos + 12 <= in_.size();) {
            const std::uint32_t len = be32(in_, pos);
            if (len > in_.size() - pos - 12)
                break;
            const bool idat = std::memcmp(in_.data() + pos + 4, "IDAT", 4) == 0;
            if (idat && len)
                s.areas.push_back({pos + 8, len});
            if (!idat && !s.areas.empty())
                break;
            pos += 12 + static_cast<std::size_t>(len);
        }
        if (s.areas.empty())
            return;
        // The zlib header: the first two logical bytes.
        std::array<std::uint8_t, 2> h{};
        std::size_t got = 0;
        for (const auto& a : s.areas)
            for (std::uint64_t i = 0; i < a.length && got < 2; ++i)
                h[got++] = in_[static_cast<std::size_t>(a.offset + i)];
        if (got < 2 || !zlib_header(h[0], h[1]))
            return;
        s.skip = 2;
        s.window_bits = std::max(9, (h[0] >> 4) + 8);
        s.level_class = h[1] >> 6;
        s.filtered_first = true; // libpng's default for filtered rows
        const std::size_t before = streams.size();
        if (attempt(s))
            for (const auto& a : s.areas)
                pending_.push_back({a.offset, a.offset + a.length});
        if (streams.size() > before && in_.size() >= 33 && be32(in_, 8) == 13 &&
            std::memcmp(in_.data() + 12, "IHDR", 4) == 0) {
            png_stream = streams.back().segments.front().offset;
            png_header = in_.subspan(16, 13);
        }
    }

    // gzip: members anywhere outside the ranges found so far.
    void gzip() {
        std::size_t ci = 0;
        for (std::size_t pos = 0; pos + 18 <= in_.size();) {
            if (ctx_.expired() || full())
                return;
            while (ci < covered_.size() && covered_[ci].end <= pos)
                ++ci;
            if (ci < covered_.size() && covered_[ci].begin <= pos) {
                pos = static_cast<std::size_t>(covered_[ci].end);
                continue;
            }
            const auto* m = static_cast<const std::uint8_t*>(
                std::memchr(in_.data() + pos, 0x1F, in_.size() - 18 - pos + 1));
            if (!m)
                return;
            pos = static_cast<std::size_t>(m - in_.data());
            if (ci < covered_.size() && covered_[ci].begin <= pos)
                continue;
            const std::uint64_t limit = ci < covered_.size() ? covered_[ci].begin : in_.size();
            if (pos + 18 > limit || in_[pos + 1] != 0x8B || in_[pos + 2] != 8 || (in_[pos + 3] & 0xE0) != 0) {
                ++pos;
                continue;
            }
            const std::uint8_t flg = in_[pos + 3];
            std::size_t h = pos + 10;
            if (flg & 0x04) {
                if (h + 2 > limit) {
                    ++pos;
                    continue;
                }
                h += 2 + le16(in_, h);
            }
            bool ok = h <= limit;
            for (const std::uint8_t bit : {std::uint8_t{0x08}, std::uint8_t{0x10}}) // name, comment
                if (ok && (flg & bit)) {
                    while (h < limit && in_[h] != 0)
                        ++h;
                    if (h >= limit)
                        ok = false;
                    else
                        ++h;
                }
            if (ok && (flg & 0x02))
                h += 2;
            if (!ok || h + 8 >= limit) {
                ++pos;
                continue;
            }
            Site s;
            s.areas = {{h, limit - h}};
            const std::uint8_t xfl = in_[pos + 8];
            s.level_class = xfl == 2 ? 3 : xfl == 4 ? 0 : -1;
            const auto r = attempt(s);
            if (!r || r->end + 8 > limit) {
                ++pos;
                continue;
            }
            pending_.push_back({pos, r->end + 8});
            pos = static_cast<std::size_t>(r->end + 8);
        }
    }

    // ZIP: every local file header with method 8 (not encrypted).
    void zip() {
        std::size_t ci = 0;
        for (std::size_t pos = 0; pos + 30 <= in_.size();) {
            if (ctx_.expired() || full())
                return;
            while (ci < covered_.size() && covered_[ci].end <= pos)
                ++ci;
            if (ci < covered_.size() && covered_[ci].begin <= pos) {
                pos = static_cast<std::size_t>(covered_[ci].end);
                continue;
            }
            const std::uint8_t* p = static_cast<const std::uint8_t*>(
                std::memchr(in_.data() + pos, 'P', in_.size() - 30 - pos + 1));
            if (!p)
                return;
            pos = static_cast<std::size_t>(p - in_.data());
            if (ci < covered_.size() && covered_[ci].begin <= pos)
                continue;
            if (le32(in_, pos) != 0x04034B50) {
                ++pos;
                continue;
            }
            const std::uint32_t flags = le16(in_, pos + 6), method = le16(in_, pos + 8);
            const std::size_t data = pos + 30 + le16(in_, pos + 26) + le16(in_, pos + 28);
            const std::uint64_t limit = ci < covered_.size() ? covered_[ci].begin : in_.size();
            if (method != 8 || (flags & 1) || data >= limit) {
                pos += 4;
                continue;
            }
            Site s;
            s.areas = {{data, limit - data}};
            const auto r = attempt(s);
            if (!r) {
                pos += 4;
                continue;
            }
            pending_.push_back(*r);
            pos = static_cast<std::size_t>(r->end);
        }
    }

    // zlib streams anywhere outside the ranges found so far.
    void zlib_anywhere() {
        std::size_t ci = 0;
        for (std::size_t pos = 0; pos + 2 < in_.size();) {
            if ((pos & 0xFFF) == 0 && ctx_.expired())
                return;
            if (full())
                return;
            while (ci < covered_.size() && covered_[ci].end <= pos)
                ++ci;
            if (ci < covered_.size() && covered_[ci].begin <= pos) {
                pos = static_cast<std::size_t>(covered_[ci].end);
                continue;
            }
            if (!zlib_header(in_[pos], in_[pos + 1])) {
                ++pos;
                continue;
            }
            const std::uint64_t limit = ci < covered_.size() ? covered_[ci].begin : in_.size();
            if (pos + 2 >= limit) {
                ++pos;
                continue;
            }
            Site s;
            s.areas = {{pos + 2, limit - pos - 2}};
            s.window_bits = std::max(9, (in_[pos] >> 4) + 8);
            s.level_class = in_[pos + 1] >> 6;
            const auto r = attempt(s);
            pos = r ? static_cast<std::size_t>(std::min<std::uint64_t>(r->end + 4, limit)) : pos + 1;
        }
    }

    void merge() {
        covered_.insert(covered_.end(), pending_.begin(), pending_.end());
        pending_.clear();
        std::sort(covered_.begin(), covered_.end(),
                  [](const Range& a, const Range& b) { return a.begin < b.begin; });
    }

    ByteSpan in_;
    const TransformContext& ctx_;
    unsigned threads_;
    BatchPool pool_;
    std::uint64_t budget_ = 0;
    std::uint64_t zopfli_matched_bytes_ = 0;
    std::uint64_t zopfli_budget_ = 256u << 10;
    std::size_t table_bytes_ = 8;
    std::optional<ZParams> last_;
    std::vector<Range> covered_, pending_;
};

class DeflateRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::deflate_rebuild;
            m.version = 2;
            m.kind = MethodKind::transform;
            m.key = "deflate-rebuild";
            m.display_name = "DEFLATE reconstruction (zlib 1.3.1, libdeflate 1.24, Zopfli 1.0.3)";
            m.family = "precompression: inflate, then exact re-deflate";
            m.library = "zlib 1.3.1, libdeflate 1.24, Zopfli 1.0.3";
            m.library_version = "1.3.1";
            m.license = "Zlib AND MIT AND Apache-2.0";
            m.tier = Tier::core;
            m.speed_note =
                "forward: inflate plus a multi-encoder settings search stopping on mismatch or deadline; "
                "inverse: one deflate per stream";
            m.memory_note = "whole stream in memory: input, residual, and inflated data";
            m.suitable_for =
                "gzip, ZIP deflate entries, PNG, PDF, and zlib streams from zlib, libdeflate, or Zopfli";
            m.decoder_note =
                "re-runs the pinned zlib 1.3.1, libdeflate 1.24, or Zopfli 1.0.3 encoder; decodes v1 and v2";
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
        if (f.oom.load(std::memory_order_relaxed))
            return make_error(ErrorCode::out_of_memory, "deflate-rebuild: out of memory");
        if (f.streams.empty())
            return std::optional<TransformOutput>{};
        auto& streams = f.streams;
        std::sort(streams.begin(), streams.end(), [](const Stream& a, const Stream& b) {
            return a.segments.front().offset < b.segments.front().offset;
        });
        TransformOutput out;
        Writer w;
        w.varint(streams.size());
        Bytes residual, inflated;
        std::vector<std::uint64_t> starts; // of each stream's inflated data
        std::uint64_t at = 0, body = 0;
        for (const auto& s : streams) {
            starts.push_back(inflated.size());
            w.u8(static_cast<std::uint8_t>(s.p.level));
            w.u8(static_cast<std::uint8_t>(s.p.mem_level));
            w.u8(static_cast<std::uint8_t>(s.p.window_bits));
            w.u8(static_cast<std::uint8_t>(s.p.strategy));
            w.varint(s.inflated.size());
            w.varint(s.segments.size());
            for (const auto& g : s.segments) {
                if (g.offset < at)
                    return make_error(ErrorCode::internal, "deflate-rebuild: overlapping streams");
                w.varint(g.offset - at);
                w.varint(g.length);
                residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                                input.begin() + static_cast<std::ptrdiff_t>(g.offset));
                at = g.offset + g.length;
                body += g.length;
            }
            inflated.insert(inflated.end(), s.inflated.begin(), s.inflated.end());
        }
        residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at), input.end());
        if (w.size() > kMaxParams)
            return make_error(ErrorCode::internal, "deflate-rebuild: stream table too large");
        for (std::size_t k = 0; k < streams.size(); ++k)
            if (f.png_stream && streams[k].segments.front().offset == *f.png_stream)
                out.hints.push_back(
                    {1, starts[k], "png-unfilter", Bytes(f.png_header.begin(), f.png_header.end())});
        bool used_zlib = false, used_libdeflate = false, used_zopfli = false;
        for (const auto& s : streams) {
            if ((s.p.strategy & 0xF0) == 0)
                used_zlib = true;
            else if (s.p.strategy == 0x10)
                used_libdeflate = true;
            else if (s.p.strategy >= 0x20)
                used_zopfli = true;
        }
        std::string encoders;
        auto add_enc = [&](std::string_view name) {
            if (!encoders.empty())
                encoders += ", ";
            encoders += name;
        };
        if (used_zlib)
            add_enc("zlib 1.3.1");
        if (used_libdeflate)
            add_enc("libdeflate 1.24");
        if (used_zopfli)
            add_enc("Zopfli 1.0.3");
        out.note =
            std::format("{} DEFLATE stream{} rebuilt with {}: {} compressed bytes, {} inflated",
                        streams.size(), streams.size() == 1 ? "" : "s", encoders, body, inflated.size());
        if (f.unmatched)
            out.note +=
                std::format("; {} stream{} not reproducible by the pinned DEFLATE encoders kept as is",
                            f.unmatched, f.unmatched == 1 ? "" : "s");
        out.params = w.take();
        out.parts.push_back(std::move(residual));
        out.parts.push_back(std::move(inflated));
        if (starts.size() > 1)
            out.part_boundaries = {{}, std::move(starts)};
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "deflate-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], inflated = parts[1];
        Reader r(params, "deflate-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0)
            return corrupt("empty stream table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, ip = 0;
        auto copy_residual = [&](std::uint64_t n) -> Status {
            if (n > residual.size() - rp || n > expected_size - out.size())
                return corrupt("residual out of range");
            out.insert(out.end(), residual.begin() + static_cast<std::ptrdiff_t>(rp),
                       residual.begin() + static_cast<std::ptrdiff_t>(rp + n));
            rp += n;
            return {};
        };
        const std::uint16_t ver = ctx.method_version == 0 ? 2 : ctx.method_version;
        std::uint64_t zopfli_bytes = 0;
        for (std::uint64_t k = 0; k < count; ++k) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            ZParams p;
            PACKER_TRY_ASSIGN(const std::uint8_t level, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t mem, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t wbits, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t strategy, r.u8());
            p = {level, mem, wbits, strategy};
            PACKER_TRY_ASSIGN(const std::uint64_t isize, r.varint());
            if (!valid(p, isize, ver))
                return corrupt("invalid DEFLATE encoder settings");
            if (p.strategy >= 0x20) {
                if (isize > kMaxZopfliTotal - zopfli_bytes)
                    return make_error(ErrorCode::limit_exceeded,
                                      "deflate-rebuild: Zopfli stream budget exceeded");
                zopfli_bytes += isize;
            }
            if (isize > inflated.size() - ip)
                return corrupt("inflated data out of range");
            PACKER_TRY_ASSIGN(const std::uint64_t nseg, r.varint_max(kMaxSegments, "segment count"));
            if (nseg == 0)
                return corrupt("stream without segments");
            std::vector<std::pair<std::uint64_t, std::uint64_t>> segs;
            std::uint64_t body = 0;
            for (std::uint64_t i = 0; i < nseg; ++i) {
                PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
                PACKER_TRY_ASSIGN(const std::uint64_t len, r.varint());
                const auto b = checked_add(body, len);
                if (len == 0 || !b || *b > expected_size)
                    return corrupt("segment out of range");
                body = *b;
                segs.emplace_back(gap, len);
            }
            Bytes z;
            z.reserve(static_cast<std::size_t>(body));
            bool oom = false;
            const bool done = run_deflate(
                inflated.subspan(static_cast<std::size_t>(ip), static_cast<std::size_t>(isize)), p,
                [&](ByteSpan c) {
                    if (c.size() > body - z.size())
                        return false;
                    z.insert(z.end(), c.begin(), c.end());
                    return true;
                },
                static_cast<std::size_t>(body), &oom);
            if (oom)
                return make_error(ErrorCode::out_of_memory, "deflate-rebuild: out of memory");
            if (!done || z.size() != body)
                return corrupt("re-encoded stream differs in size from the recorded stream");
            std::uint64_t zp = 0;
            for (const auto& [gap, len] : segs) {
                PACKER_TRY_STATUS(copy_residual(gap));
                if (len > expected_size - out.size())
                    return corrupt("output exceeds the recorded size");
                out.insert(out.end(), z.begin() + static_cast<std::ptrdiff_t>(zp),
                           z.begin() + static_cast<std::ptrdiff_t>(zp + len));
                zp += len;
            }
            ip += isize;
        }
        PACKER_TRY_STATUS(r.expect_end());
        if (ip != inflated.size())
            return corrupt("unused inflated data");
        PACKER_TRY_STATUS(copy_residual(residual.size() - rp));
        if (out.size() != expected_size)
            return corrupt("reconstructed size differs from the recorded size");
        return out;
    }
};

} // namespace

const StreamTransform& deflate_rebuild() {
    static const DeflateRebuild t = [] {
        codecs::init_libdeflate_dispatch();
        return DeflateRebuild{};
    }();
    return t;
}

Result<Bytes> pinned_deflate(ByteSpan data, int level, int mem_level, int window_bits, int strategy) {
    const ZParams p{level, mem_level, window_bits, strategy};
    if (!valid_v1(p))
        return make_error(ErrorCode::invalid_argument, "pinned_deflate: settings out of range");
    Bytes out;
    bool oom = false;
    if (!run_deflate(
            data, p,
            [&](ByteSpan c) {
                out.insert(out.end(), c.begin(), c.end());
                return true;
            },
            ~std::size_t{0}, &oom))
        return make_error(oom ? ErrorCode::out_of_memory : ErrorCode::internal,
                          oom ? "pinned_deflate: out of memory" : "pinned_deflate: zlib failed");
    return out;
}

DeflateShare deflate_share(ByteSpan input, const TransformContext& ctx) {
    codecs::init_libdeflate_dispatch();
    Finder f(input, ctx);
    f.run();
    return f.share;
}

} // namespace packer::transforms
