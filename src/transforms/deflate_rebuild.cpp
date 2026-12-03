// DEFLATE reconstruction (Sections 2.8 and 7, D-0027). Finds DEFLATE streams
// in gzip members, ZIP entries (method 8), PNG image data, and zlib streams
// anywhere in a file, and keeps each stream that the pinned reference zlib
// 1.3.1 re-creates byte for byte from its inflated data with some setting of
// level, memLevel, window size, and strategy. The derived stream's parts are
// the residual (the input without those streams' bytes) and the concatenated
// inflated data; its parameters are the stream table (docs/format/methods.md).
// Method version 1 is bound to zlib 1.3.1: another encoder version needs a
// new method version, and version 1 must stay decodable (Section 2.8).
#include "transforms/transforms.hpp"

#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <functional>
#include <future>
#include <optional>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 64;           // smaller streams do not repay their table entry
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxSegments = 1u << 16; // per stream (PNG image data chunks)
constexpr std::size_t kMaxParams = 65536;      // derived-stream parameter limit (format-v1)
constexpr std::size_t kChunk = 16384;          // deflate output granularity, forward and inverse
constexpr std::size_t kFeed = 1u << 30;        // input bytes handed to zlib per call

struct ZParams {
    int level = 6, mem_level = 8, window_bits = 15, strategy = Z_DEFAULT_STRATEGY;
    bool operator==(const ZParams&) const = default;
};

bool valid(const ZParams& p) {
    return p.level >= 1 && p.level <= 9 && p.mem_level >= 1 && p.mem_level <= 9 && p.window_bits >= 9 &&
           p.window_bits <= 15 && p.strategy >= 0 && p.strategy <= 4;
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
    if (inflateInit2(&z, -15) != Z_OK) return std::nullopt;
    Inflated r;
    std::array<Bytef, 65536> buf;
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
        if (ret != Z_OK) break; // Z_STREAM_END, an error, or Z_BUF_ERROR (truncated)
    }
    if (ret == Z_STREAM_END) r.body = static_cast<std::size_t>(z.next_in - in.data());
    produced = r.data.size();
    inflateEnd(&z);
    if (ret != Z_STREAM_END) return std::nullopt;
    return r;
}

// Runs the pinned encoder over `data`, handing each output chunk to `sink`,
// which returns false to stop. True when the stream completed with every
// chunk accepted. Input and output are fed identically in both directions.
template <typename Sink>
bool run_deflate(ByteSpan data, const ZParams& p, Sink&& sink) {
    z_stream z{};
    if (deflateInit2(&z, p.level, Z_DEFLATED, -p.window_bits, p.mem_level, p.strategy) != Z_OK) return false;
    std::array<Bytef, kChunk> buf;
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
        if (ret == Z_STREAM_ERROR || (ret == Z_BUF_ERROR && got == 0)) break;
        if (got && !sink(ByteSpan(buf.data(), got))) break;
        if (ret == Z_STREAM_END) {
            ok = true;
            break;
        }
    }
    deflateEnd(&z);
    return ok;
}

// `give_up` is polled between output chunks: a try stops once it returns true.
bool reproduces(ByteSpan inflated, ByteSpan body, const ZParams& p, const std::function<bool()>& give_up = {}) {
    std::size_t pos = 0;
    const bool done = run_deflate(inflated, p, [&](ByteSpan out) {
        if (give_up && give_up()) return false;
        if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0) return false;
        pos += out.size();
        return true;
    });
    return done && pos == body.size();
}

// Settings to try, most likely first. `level_class` is the zlib header's
// FLEVEL or the gzip XFL hint (-1: none). Z_FILTERED changes the output only
// at levels 4-9.
std::vector<ZParams> search_order(int level_class, int window_bits, bool filtered_first,
                                  const std::optional<ZParams>& last) {
    std::vector<int> levels;
    switch (level_class) {
    case 0: levels = {1}; break;
    case 1: levels = {5, 4, 3, 2}; break;
    case 2: levels = {6}; break;
    case 3: levels = {9, 8, 7}; break;
    default: break;
    }
    for (int l : {6, 9, 1, 5, 4, 3, 2, 7, 8})
        if (std::find(levels.begin(), levels.end(), l) == levels.end()) levels.push_back(l);
    std::vector<ZParams> v;
    if (last && last->window_bits == window_bits) v.push_back(*last);
    const std::array<int, 2> strategies = filtered_first ? std::array<int, 2>{Z_FILTERED, Z_DEFAULT_STRATEGY}
                                                         : std::array<int, 2>{Z_DEFAULT_STRATEGY, Z_FILTERED};
    for (const int s : strategies)
        for (const int l : levels) {
            if (s == Z_FILTERED && l < 4) continue;
            for (const int m : {8, 9}) {
                const ZParams p{l, m, window_bits, s};
                // find_if: with clang-cl, the Microsoft STL sends std::find on a
                // 16-byte trivially comparable type to a vectorized search
                // that accepts only 1-, 2-, 4-, and 8-byte elements.
                if (std::find_if(v.begin(), v.end(), [&](const ZParams& q) { return q == p; }) == v.end())
                    v.push_back(p);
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
    return (std::uint32_t{b[at]} << 24) | (std::uint32_t{b[at + 1]} << 16) | (std::uint32_t{b[at + 2]} << 8) | b[at + 3];
}
std::uint32_t le16(ByteSpan b, std::size_t at) { return b[at] | (std::uint32_t{b[at + 1]} << 8); }
std::uint32_t le32(ByteSpan b, std::size_t at) { return le16(b, at) | (le16(b, at + 2) << 16); }

class Finder {
public:
    Finder(ByteSpan in, const TransformContext& ctx) : in_(in), stop_(ctx.stop), threads_(std::max(1u, ctx.threads)) {
        budget_ = ctx.max_expansion > in.size() ? ctx.max_expansion - in.size() : (ctx.max_expansion ? 0 : ~0ull);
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
    // A rebuilt PNG image data stream: where it starts and the image header
    // (IHDR data) that png-unfilter needs (D-0058).
    std::optional<std::uint64_t> png_stream;
    ByteSpan png_header;

private:
    // Inflates and matches one site. Returns the body's input range when the
    // data inflated (whether or not zlib reproduced it).
    std::optional<Range> attempt(const Site& s) {
        if (full() || stop_.stop_requested()) return std::nullopt;
        Bytes copy;
        ByteSpan logical;
        if (s.areas.size() == 1) {
            logical = in_.subspan(static_cast<std::size_t>(s.areas[0].offset), static_cast<std::size_t>(s.areas[0].length));
        } else {
            for (const auto& a : s.areas)
                copy.insert(copy.end(), in_.begin() + static_cast<std::ptrdiff_t>(a.offset),
                            in_.begin() + static_cast<std::ptrdiff_t>(a.offset + a.length));
            logical = copy;
        }
        if (s.skip >= logical.size()) return std::nullopt;
        // Every byte inflated counts, whether or not zlib reproduces the
        // stream, so streams kept as they are cannot repeat the work (D-0062).
        std::uint64_t produced = 0;
        auto inf = inflate_raw(logical.subspan(static_cast<std::size_t>(s.skip)), budget_, produced);
        budget_ -= produced;
        if (!inf) return std::nullopt;
        const ByteSpan body = logical.subspan(static_cast<std::size_t>(s.skip), inf->body);
        // Map the body's logical range onto the input.
        std::vector<Segment> segs;
        std::uint64_t at = 0;
        const std::uint64_t b0 = s.skip, b1 = s.skip + inf->body;
        for (const auto& a : s.areas) {
            const std::uint64_t lo = std::max(at, b0), hi = std::min(at + a.length, b1);
            if (lo < hi) segs.push_back({a.offset + (lo - at), hi - lo});
            at += a.length;
        }
        const Range r{segs.front().offset, segs.back().offset + segs.back().length};
        if (body.size() < kMinBody || inf->data.size() <= body.size() || segs.size() > kMaxSegments) return r;
        const std::size_t table = 24 + 20 * segs.size(); // upper bound of its table entry
        if (table_bytes_ + table > kMaxParams) return r;
        if (const auto p = first_match(search_order(s.level_class, s.window_bits, s.filtered_first, last_), inf->data,
                                       body)) {
            last_ = *p;
            table_bytes_ += table;
            streams.push_back({std::move(segs), *p, std::move(inf->data)});
            return r;
        }
        if (!stop_.stop_requested()) ++unmatched;
        return r;
    }

    // The first settings in `order` that reproduce `body`. The most likely
    // (the previous stream's, or the header's hint) is tried alone; the rest
    // run `threads_` at a time, and a try stops once an earlier one in the
    // order has matched, so the result is that of trying them one by one.
    std::optional<ZParams> first_match(const std::vector<ZParams>& order, ByteSpan inflated, ByteSpan body) const {
        if (order.empty() || stop_.stop_requested()) return std::nullopt;
        if (reproduces(inflated, body, order[0])) return order[0];
        std::atomic<std::size_t> found = order.size();
        for (std::size_t next = 1; next < order.size() && found == order.size();) {
            if (stop_.stop_requested()) return std::nullopt;
            const std::size_t n = std::min<std::size_t>(threads_, order.size() - next);
            auto run = [&, next](std::size_t k) {
                const std::size_t i = next + k;
                const bool ok = reproduces(inflated, body, order[i], [&] { return found < i || stop_.stop_requested(); });
                if (!ok) return;
                std::size_t f = found;
                while (i < f && !found.compare_exchange_weak(f, i)) {}
            };
            std::vector<std::future<void>> others;
            for (std::size_t k = 1; k < n; ++k) others.push_back(std::async(std::launch::async, run, k));
            run(0);
            for (auto& f : others) f.get();
            next += n;
        }
        if (found == order.size() || stop_.stop_requested()) return std::nullopt;
        return order[found];
    }

    bool full() const { return streams.size() >= kMaxStreams; }

    // PNG: the zlib stream in the first run of IDAT chunks.
    void png() {
        static constexpr std::uint8_t sig[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
        if (in_.size() < 8 || std::memcmp(in_.data(), sig, 8) != 0) return;
        Site s;
        for (std::size_t pos = 8; pos + 12 <= in_.size();) {
            const std::uint32_t len = be32(in_, pos);
            if (len > in_.size() - pos - 12) break;
            const bool idat = std::memcmp(in_.data() + pos + 4, "IDAT", 4) == 0;
            if (idat && len) s.areas.push_back({pos + 8, len});
            if (!idat && !s.areas.empty()) break;
            pos += 12 + static_cast<std::size_t>(len);
        }
        if (s.areas.empty()) return;
        // The zlib header: the first two logical bytes.
        std::array<std::uint8_t, 2> h{};
        std::size_t got = 0;
        for (const auto& a : s.areas)
            for (std::uint64_t i = 0; i < a.length && got < 2; ++i) h[got++] = in_[static_cast<std::size_t>(a.offset + i)];
        if (got < 2 || !zlib_header(h[0], h[1])) return;
        s.skip = 2;
        s.window_bits = std::max(9, (h[0] >> 4) + 8);
        s.level_class = h[1] >> 6;
        s.filtered_first = true; // libpng's default for filtered rows
        const std::size_t before = streams.size();
        if (attempt(s))
            for (const auto& a : s.areas) pending_.push_back({a.offset, a.offset + a.length});
        if (streams.size() > before && in_.size() >= 33 && be32(in_, 8) == 13 && std::memcmp(in_.data() + 12, "IHDR", 4) == 0) {
            png_stream = streams.back().segments.front().offset;
            png_header = in_.subspan(16, 13);
        }
    }

    // gzip: members anywhere outside the ranges found so far.
    void gzip() {
        std::size_t ci = 0;
        for (std::size_t pos = 0; pos + 18 <= in_.size();) {
            if (stop_.stop_requested() || full()) return;
            while (ci < covered_.size() && covered_[ci].end <= pos) ++ci;
            if (ci < covered_.size() && covered_[ci].begin <= pos) {
                pos = static_cast<std::size_t>(covered_[ci].end);
                continue;
            }
            const auto* m = static_cast<const std::uint8_t*>(
                std::memchr(in_.data() + pos, 0x1F, in_.size() - 18 - pos + 1));
            if (!m) return;
            pos = static_cast<std::size_t>(m - in_.data());
            if (ci < covered_.size() && covered_[ci].begin <= pos) continue;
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
                    while (h < limit && in_[h] != 0) ++h;
                    if (h >= limit) ok = false;
                    else ++h;
                }
            if (ok && (flg & 0x02)) h += 2;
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
            if (stop_.stop_requested() || full()) return;
            while (ci < covered_.size() && covered_[ci].end <= pos) ++ci;
            if (ci < covered_.size() && covered_[ci].begin <= pos) {
                pos = static_cast<std::size_t>(covered_[ci].end);
                continue;
            }
            const std::uint8_t* p = static_cast<const std::uint8_t*>(
                std::memchr(in_.data() + pos, 'P', in_.size() - 30 - pos + 1));
            if (!p) return;
            pos = static_cast<std::size_t>(p - in_.data());
            if (ci < covered_.size() && covered_[ci].begin <= pos) continue;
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
            if ((pos & 0xFFFFF) == 0 && stop_.stop_requested()) return;
            if (full()) return;
            while (ci < covered_.size() && covered_[ci].end <= pos) ++ci;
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
        std::sort(covered_.begin(), covered_.end(), [](const Range& a, const Range& b) { return a.begin < b.begin; });
    }

    ByteSpan in_;
    std::stop_token stop_;
    unsigned threads_;
    std::uint64_t budget_ = 0;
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
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "deflate-rebuild";
            m.display_name = "DEFLATE reconstruction (zlib 1.3.1)";
            m.family = "precompression: inflate, then exact re-deflate";
            m.library = "zlib (reference)";
            m.library_version = "1.3.1";
            m.license = "Zlib";
            m.tier = Tier::core;
            m.speed_note = "forward: inflate plus a settings search that stops at the first differing byte; "
                           "inverse: one deflate per stream";
            m.memory_note = "whole stream in memory: input, residual, and inflated data";
            m.suitable_for = "gzip, ZIP deflate entries, PNG, PDF, and other zlib streams written by zlib";
            m.decoder_note = "re-runs the pinned zlib 1.3.1 deflate; stream table in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = true;
            m.stable_public_format = false;
            m.max_input = 2ull << 30;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input, const TransformContext& ctx) const override {
        if (input.size() > info().max_input) return std::optional<TransformOutput>{};
        Finder f(input, ctx);
        f.run();
        if (ctx.stop.stop_requested()) return make_error(ErrorCode::cancelled, "cancelled");
        if (f.streams.empty()) return std::optional<TransformOutput>{};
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
                if (g.offset < at) return make_error(ErrorCode::internal, "deflate-rebuild: overlapping streams");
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
        if (w.size() > kMaxParams) return make_error(ErrorCode::internal, "deflate-rebuild: stream table too large");
        for (std::size_t k = 0; k < streams.size(); ++k)
            if (f.png_stream && streams[k].segments.front().offset == *f.png_stream)
                out.hints.push_back({1, starts[k], "png-unfilter", Bytes(f.png_header.begin(), f.png_header.end())});
        out.note = std::format("{} DEFLATE stream{} rebuilt with zlib 1.3.1: {} compressed bytes, {} inflated",
                               streams.size(), streams.size() == 1 ? "" : "s", body, inflated.size());
        if (f.unmatched)
            out.note += std::format("; {} stream{} not reproducible by zlib 1.3.1 kept as is", f.unmatched,
                                    f.unmatched == 1 ? "" : "s");
        out.params = w.take();
        out.parts.push_back(std::move(residual));
        out.parts.push_back(std::move(inflated));
        if (starts.size() > 1) out.part_boundaries = {{}, std::move(starts)};
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](std::string what) { return make_error(ErrorCode::corrupt, "deflate-rebuild: " + what); };
        if (parts.size() != 2) return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], inflated = parts[1];
        Reader r(params, "deflate-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0) return corrupt("empty stream table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, ip = 0;
        auto copy_residual = [&](std::uint64_t n) -> Status {
            if (n > residual.size() - rp || n > expected_size - out.size()) return corrupt("residual out of range");
            out.insert(out.end(), residual.begin() + static_cast<std::ptrdiff_t>(rp),
                       residual.begin() + static_cast<std::ptrdiff_t>(rp + n));
            rp += n;
            return {};
        };
        for (std::uint64_t k = 0; k < count; ++k) {
            if (ctx.stop.stop_requested()) return make_error(ErrorCode::cancelled, "cancelled");
            ZParams p;
            PACKER_TRY_ASSIGN(const std::uint8_t level, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t mem, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t wbits, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t strategy, r.u8());
            p = {level, mem, wbits, strategy};
            if (!valid(p)) return corrupt("invalid zlib settings");
            PACKER_TRY_ASSIGN(const std::uint64_t isize, r.varint());
            if (isize > inflated.size() - ip) return corrupt("inflated data out of range");
            PACKER_TRY_ASSIGN(const std::uint64_t nseg, r.varint_max(kMaxSegments, "segment count"));
            if (nseg == 0) return corrupt("stream without segments");
            std::vector<std::pair<std::uint64_t, std::uint64_t>> segs;
            std::uint64_t body = 0;
            for (std::uint64_t i = 0; i < nseg; ++i) {
                PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
                PACKER_TRY_ASSIGN(const std::uint64_t len, r.varint());
                const auto b = checked_add(body, len);
                if (len == 0 || !b || *b > expected_size) return corrupt("segment out of range");
                body = *b;
                segs.emplace_back(gap, len);
            }
            Bytes z;
            z.reserve(static_cast<std::size_t>(body));
            const bool done = run_deflate(inflated.subspan(static_cast<std::size_t>(ip), static_cast<std::size_t>(isize)), p,
                                          [&](ByteSpan c) {
                                              if (c.size() > body - z.size()) return false;
                                              z.insert(z.end(), c.begin(), c.end());
                                              return true;
                                          });
            if (!done || z.size() != body) return corrupt("re-encoded stream differs in size from the recorded stream");
            std::uint64_t zp = 0;
            for (const auto& [gap, len] : segs) {
                PACKER_TRY_STATUS(copy_residual(gap));
                if (len > expected_size - out.size()) return corrupt("output exceeds the recorded size");
                out.insert(out.end(), z.begin() + static_cast<std::ptrdiff_t>(zp),
                           z.begin() + static_cast<std::ptrdiff_t>(zp + len));
                zp += len;
            }
            ip += isize;
        }
        PACKER_TRY_STATUS(r.expect_end());
        if (ip != inflated.size()) return corrupt("unused inflated data");
        PACKER_TRY_STATUS(copy_residual(residual.size() - rp));
        if (out.size() != expected_size) return corrupt("reconstructed size differs from the recorded size");
        return out;
    }
};

} // namespace

const StreamTransform& deflate_rebuild() {
    static const DeflateRebuild t;
    return t;
}

Result<Bytes> pinned_deflate(ByteSpan data, int level, int mem_level, int window_bits, int strategy) {
    const ZParams p{level, mem_level, window_bits, strategy};
    if (!valid(p)) return make_error(ErrorCode::invalid_argument, "pinned_deflate: settings out of range");
    Bytes out;
    if (!run_deflate(data, p, [&](ByteSpan c) {
            out.insert(out.end(), c.begin(), c.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "pinned_deflate: zlib failed");
    return out;
}

} // namespace packer::transforms
