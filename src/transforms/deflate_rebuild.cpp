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
#include <deque>
#include <exception>
#include <format>
#include <functional>
#include <libdeflate.h>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <zlib.h>
#include <zopfli/deflate.h>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 64; // smaller streams do not repay their table entry
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxSegments = 1u << 16;        // per stream (PNG image data chunks)
constexpr std::size_t kMaxParams = 65536;             // derived-stream parameter limit (format-v1)
constexpr std::size_t kTableHead = 2;                 // the number of streams, at most kMaxStreams
constexpr std::size_t kMaxStreamsOfInput = 1u << 20;  // in several tables (deflate_rebuild_sections)
constexpr std::size_t kChunk = 16384;                 // deflate output granularity, forward and inverse
constexpr std::size_t kFeed = 1u << 30;               // input bytes handed to zlib per call
constexpr std::uint64_t kPiece = 32u << 10;           // inverse: input pieces are multiples of this
constexpr std::uint64_t kParallelInflated = 1u << 20; // inverse: less is encoded on one thread
constexpr std::size_t kMaxZopfli = 64u << 10;         // upper bound per Zopfli stream (forward and inverse)
constexpr std::size_t kMaxZopfliTotal = 64u << 10;    // upper bound on matched Zopfli bytes per record
constexpr unsigned kMaxZopfliMisses = 8; // without a hit before them: no more tries in this input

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

// Inflates the raw DEFLATE stream at the start of `in` reusing `z` (already
// initialized with `inflateInit2(&z, -15)`): its length and output, or nothing
// when it is not a complete stream or would inflate to more than `max_out`
// bytes. `produced` is set to the bytes inflated either way.
std::optional<Inflated> inflate_raw(z_stream& z, ByteSpan in, std::uint64_t max_out,
                                    std::uint64_t& produced) {
    produced = 0;
    if (inflateReset2(&z, -15) != Z_OK)
        return std::nullopt;
    Inflated r;
    std::array<Bytef, 65536> buf{};
    std::size_t fed = 0;
    z.next_in = nullptr;
    z.avail_in = 0;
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
    if (ret != Z_STREAM_END)
        return std::nullopt;
    return r;
}

// Structural summary of a raw DEFLATE stream extracted from its RFC 1951 token
// stream before trying candidate encoders. Every flag is a sound invariant used
// strictly to rule out encoders that mathematically cannot emit `body`, leaving
// the relative order (and therefore chosen ZParams) identical to the full grid.
struct DeflateFeatures {
    bool ok = false;
    bool any_dynamic = false;
    bool any_match = false;
    bool any_match_dist_gt_1 = false;
    bool any_len3_match = false;
    bool any_len3_dist_gt_4096 = false;
    bool any_len3_dist_gt_8192 = false;
    bool any_len_le_5 = false;
    bool zlib_m8_ok = true;
    bool zlib_m9_ok = true;
    bool libdef_block_len_ok = true;
    bool libdef_fast_block_len_ok = true;
    bool zlib_huff_ok = true;
    bool libdef_huff_ok = true;
    std::uint32_t max_distance = 0;
};

// Exact mirror of zlib 1.3.1 trees.c build_tree() + gen_bitlen() for verifying
// whether a dynamic block's transmitted codeword lengths match zlib 1.3.1.
bool zlib_check_huff_lens(const std::uint32_t* freqs, int elems, int max_len, const std::uint8_t* actual_lens,
                          std::size_t num_sent) noexcept {
    constexpr int kHeapSize = 2 * 286 + 1;
    constexpr int kMaxNodes = 2 * 286 + 1;
    std::array<std::uint32_t, kMaxNodes> freq{};
    std::array<int, kMaxNodes> dad{};
    std::array<int, kMaxNodes> depth{};
    std::array<int, kMaxNodes> len{};
    std::array<int, kHeapSize> heap{};
    std::array<int, 16> bl_count{};

    auto smaller = [&](int n, int m) noexcept {
        return freq[static_cast<std::size_t>(n)] < freq[static_cast<std::size_t>(m)] ||
               (freq[static_cast<std::size_t>(n)] == freq[static_cast<std::size_t>(m)] &&
                depth[static_cast<std::size_t>(n)] <= depth[static_cast<std::size_t>(m)]);
    };
    int heap_len = 0;
    int heap_max = kHeapSize;
    auto pqdownheap = [&](int k) noexcept {
        const int v = heap[static_cast<std::size_t>(k)];
        int j = k << 1;
        while (j <= heap_len) {
            if (j < heap_len &&
                smaller(heap[static_cast<std::size_t>(j) + 1u], heap[static_cast<std::size_t>(j)]))
                ++j;
            if (smaller(v, heap[static_cast<std::size_t>(j)]))
                break;
            heap[static_cast<std::size_t>(k)] = heap[static_cast<std::size_t>(j)];
            k = j;
            j <<= 1;
        }
        heap[static_cast<std::size_t>(k)] = v;
    };

    int max_code = -1;
    for (int n = 0; n < elems; ++n) {
        if (freqs[n] != 0) {
            heap[static_cast<std::size_t>(++heap_len)] = max_code = n;
            freq[static_cast<std::size_t>(n)] = freqs[n];
            depth[static_cast<std::size_t>(n)] = 0;
        } else {
            len[static_cast<std::size_t>(n)] = 0;
        }
    }
    while (heap_len < 2) {
        const int node = heap[static_cast<std::size_t>(++heap_len)] = (max_code < 2 ? ++max_code : 0);
        freq[static_cast<std::size_t>(node)] = 1;
        depth[static_cast<std::size_t>(node)] = 0;
    }
    if (max_code < 0 || static_cast<std::size_t>(max_code) + 1u != num_sent)
        return false;

    for (int n = heap_len / 2; n >= 1; --n)
        pqdownheap(n);

    int next_node = elems;
    do {
        const int n = heap[1];
        heap[1] = heap[static_cast<std::size_t>(heap_len--)];
        pqdownheap(1);
        const int m = heap[1];

        heap[static_cast<std::size_t>(--heap_max)] = n;
        heap[static_cast<std::size_t>(--heap_max)] = m;

        const int parent = next_node++;
        freq[static_cast<std::size_t>(parent)] =
            freq[static_cast<std::size_t>(n)] + freq[static_cast<std::size_t>(m)];
        depth[static_cast<std::size_t>(parent)] =
            std::max(depth[static_cast<std::size_t>(n)], depth[static_cast<std::size_t>(m)]) + 1;
        dad[static_cast<std::size_t>(n)] = dad[static_cast<std::size_t>(m)] = parent;

        heap[1] = parent;
        pqdownheap(1);
    } while (heap_len >= 2);
    heap[static_cast<std::size_t>(--heap_max)] = heap[1];

    len[static_cast<std::size_t>(heap[static_cast<std::size_t>(heap_max)])] = 0;
    int overflow = 0;
    for (int h = heap_max + 1; h < kHeapSize; ++h) {
        const int n = heap[static_cast<std::size_t>(h)];
        int bits = len[static_cast<std::size_t>(dad[static_cast<std::size_t>(n)])] + 1;
        if (bits > max_len) {
            bits = max_len;
            ++overflow;
        }
        len[static_cast<std::size_t>(n)] = bits;
        if (n > max_code)
            continue;
        ++bl_count[static_cast<std::size_t>(bits)];
    }
    if (overflow != 0) {
        do {
            int bits = max_len - 1;
            while (bl_count[static_cast<std::size_t>(bits)] == 0)
                --bits;
            --bl_count[static_cast<std::size_t>(bits)];
            bl_count[static_cast<std::size_t>(bits) + 1u] += 2;
            --bl_count[static_cast<std::size_t>(max_len)];
            overflow -= 2;
        } while (overflow > 0);
        int h = kHeapSize;
        for (int bits = max_len; bits != 0; --bits) {
            int cnt = bl_count[static_cast<std::size_t>(bits)];
            while (cnt != 0) {
                const int m = heap[static_cast<std::size_t>(--h)];
                if (m > max_code)
                    continue;
                len[static_cast<std::size_t>(m)] = bits;
                --cnt;
            }
        }
    }
    for (int n = 0; n < elems; ++n) {
        const int expected = static_cast<std::size_t>(n) < num_sent ? static_cast<int>(actual_lens[n]) : 0;
        if (len[static_cast<std::size_t>(n)] != expected)
            return false;
    }
    return true;
}

// Exact mirror of libdeflate 1.24 deflate_compress.c deflate_make_huffman_code()
// (sort_symbols + build_tree + compute_length_counts + length assignment).
bool libdef_check_huff_lens(const std::uint32_t* freqs, unsigned num_syms, unsigned max_len,
                            const std::uint8_t* actual_lens, std::size_t num_sent,
                            unsigned min_sent) noexcept {
    constexpr unsigned kSymBits = 9;
    constexpr std::uint32_t kSymMask = (1u << kSymBits) - 1u;
    constexpr std::uint32_t kFreqMask = ~kSymMask;
    std::array<std::uint32_t, 286> a{};
    std::array<std::uint16_t, 286> sorted_syms{};
    std::array<std::uint8_t, 286> lens{};

    unsigned num_used = 0;
    for (unsigned s = 0; s < num_syms; ++s) {
        if (freqs[s] != 0)
            a[num_used++] = (freqs[s] << kSymBits) | s;
    }
    std::sort(a.begin(), a.begin() + num_used);
    for (unsigned k = 0; k < num_used; ++k)
        sorted_syms[k] = static_cast<std::uint16_t>(a[k] & kSymMask);

    if (num_used < 2) {
        const unsigned sym = num_used ? sorted_syms[0] : 0u;
        const unsigned nz = sym ? sym : 1u;
        lens[0] = 1;
        lens[nz] = 1;
    } else {
        const unsigned last_idx = num_used - 1;
        unsigned i = 0, b = 0, e = 0;
        do {
            std::uint32_t new_freq = 0;
            if (i + 1 <= last_idx && (b == e || (a[i + 1] & kFreqMask) <= (a[b] & kFreqMask))) {
                new_freq = (a[i] & kFreqMask) + (a[i + 1] & kFreqMask);
                i += 2;
            } else if (b + 2 <= e && (i > last_idx || (a[b + 1] & kFreqMask) < (a[i] & kFreqMask))) {
                new_freq = (a[b] & kFreqMask) + (a[b + 1] & kFreqMask);
                a[b] = (e << kSymBits) | (a[b] & kSymMask);
                a[b + 1] = (e << kSymBits) | (a[b + 1] & kSymMask);
                b += 2;
            } else {
                new_freq = (a[i] & kFreqMask) + (a[b] & kFreqMask);
                a[b] = (e << kSymBits) | (a[b] & kSymMask);
                ++i;
                ++b;
            }
            a[e] = new_freq | (a[e] & kSymMask);
        } while (++e < last_idx);

        std::array<unsigned, 16> len_counts{};
        len_counts[1] = 2;
        const unsigned root_idx = num_used - 2;
        a[root_idx] &= kSymMask;
        for (int node = static_cast<int>(root_idx) - 1; node >= 0; --node) {
            const unsigned parent = a[static_cast<std::size_t>(node)] >> kSymBits;
            unsigned depth = (a[parent] >> kSymBits) + 1u;
            a[static_cast<std::size_t>(node)] =
                (a[static_cast<std::size_t>(node)] & kSymMask) | (depth << kSymBits);
            if (depth >= max_len) {
                depth = max_len;
                do {
                    --depth;
                } while (len_counts[depth] == 0);
            }
            --len_counts[depth];
            len_counts[depth + 1] += 2;
        }
        unsigned idx = 0;
        for (unsigned l = max_len; l >= 1; --l) {
            unsigned cnt = len_counts[l];
            while (cnt-- != 0)
                lens[sorted_syms[idx++]] = static_cast<std::uint8_t>(l);
        }
    }

    unsigned trimmed = num_syms;
    while (trimmed > min_sent && lens[trimmed - 1] == 0)
        --trimmed;
    if (trimmed != num_sent)
        return false;
    for (unsigned s = 0; s < num_syms; ++s) {
        const std::uint8_t expected = s < num_sent ? actual_lens[s] : 0;
        if (lens[s] != expected)
            return false;
    }
    return true;
}

struct BitReader {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    std::size_t pos = 0;
    std::uint64_t buf = 0;
    unsigned bits = 0;

    void fill() noexcept {
        while (bits <= 56 && pos < size) {
            buf |= static_cast<std::uint64_t>(data[pos++]) << bits;
            bits += 8;
        }
    }

    bool read(unsigned n, std::uint32_t& out) noexcept {
        if (bits < n)
            fill();
        if (bits < n)
            return false;
        out = static_cast<std::uint32_t>(buf & ((std::uint64_t{1} << n) - 1u));
        buf >>= n;
        bits -= n;
        return true;
    }

    void align_byte() noexcept {
        const unsigned drop = bits & 7u;
        buf >>= drop;
        bits -= drop;
    }

    bool skip_bytes(std::size_t n) noexcept {
        align_byte();
        while (bits >= 8 && n > 0) {
            buf >>= 8;
            bits -= 8;
            --n;
        }
        if (n > size - pos)
            return false;
        pos += n;
        return true;
    }
};

struct Huff {
    static constexpr unsigned kFastBits = 9;
    static constexpr unsigned kFastMask = (1u << kFastBits) - 1u;
    std::array<std::uint16_t, 1u << kFastBits> fast{};
    std::array<int, 16> count{};
    std::array<int, 16> first_code{};
    std::array<int, 16> first_sym{};
    std::array<std::uint16_t, 288> syms{};

    bool build(const std::uint8_t* lens, std::size_t n) noexcept {
        fast.fill(0);
        count.fill(0);
        for (std::size_t i = 0; i < n; ++i) {
            if (lens[i] > 15)
                return false;
            ++count[lens[i]];
        }
        int left = 1;
        for (unsigned len = 1; len <= 15; ++len) {
            left = (left << 1) - count[len];
            if (left < 0)
                return false;
        }
        std::array<int, 16> offs{};
        int code = 0;
        for (unsigned len = 1; len <= 15; ++len) {
            code = (code + (len == 1 ? 0 : count[len - 1])) << 1;
            first_code[len] = code;
            first_sym[len] = offs[len];
            if (len < 15)
                offs[len + 1] = offs[len] + count[len];
        }
        // Special case: empty distance code (literal-only block).
        if (count[0] == static_cast<int>(n))
            return true;
        std::array<int, 16> next = first_sym;
        std::array<int, 16> next_code = first_code;
        for (std::size_t i = 0; i < n; ++i) {
            const unsigned len = lens[i];
            if (len == 0)
                continue;
            syms[static_cast<std::size_t>(next[len]++)] = static_cast<std::uint16_t>(i);
            const int c = next_code[len]++;
            if (len <= kFastBits) {
                unsigned rev = 0;
                for (unsigned b = 0; b < len; ++b)
                    rev = (rev << 1) | ((static_cast<unsigned>(c) >> b) & 1u);
                const std::uint16_t entry = static_cast<std::uint16_t>((i << 4) | len);
                const unsigned step = 1u << len;
                for (unsigned idx = rev; idx < (1u << kFastBits); idx += step)
                    fast[idx] = entry;
            }
        }
        return true;
    }

    bool decode(BitReader& br, std::uint16_t& sym) const noexcept {
        if (br.bits < 15)
            br.fill();
        if (br.bits == 0)
            return false;
        const std::uint16_t e = fast[br.buf & kFastMask];
        const unsigned flen = e & 0xFu;
        if (flen != 0 && br.bits >= flen) {
            br.buf >>= flen;
            br.bits -= flen;
            sym = static_cast<std::uint16_t>(e >> 4);
            return true;
        }
        int code = 0;
        for (unsigned len = 1; len <= 15; ++len) {
            if (br.bits < len)
                return false;
            code = (code << 1) | static_cast<int>((br.buf >> (len - 1)) & 1u);
            const int diff = code - first_code[len];
            if (diff >= 0 && diff < count[len]) {
                br.buf >>= len;
                br.bits -= len;
                sym = syms[static_cast<std::size_t>(first_sym[len]) + static_cast<std::size_t>(diff)];
                return true;
            }
        }
        return false;
    }
};

DeflateFeatures analyze_deflate(ByteSpan body) noexcept {
    static constexpr std::array<std::uint8_t, 19> kCodeOrder = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                                11, 4,  12, 3, 13, 2, 14, 1, 15};
    static constexpr std::array<std::uint16_t, 29> kLenBase = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                                               15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                                               67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr std::array<std::uint8_t, 29> kLenExtra = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                               2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr std::array<std::uint16_t, 30> kDistBase = {
        1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
        193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr std::array<std::uint8_t, 30> kDistExtra = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const struct FixedTables {
        Huff ll, dist;
        FixedTables() noexcept {
            std::array<std::uint8_t, 288> l{};
            for (std::size_t i = 0; i <= 143; ++i)
                l[i] = 8;
            for (std::size_t i = 144; i <= 255; ++i)
                l[i] = 9;
            for (std::size_t i = 256; i <= 279; ++i)
                l[i] = 7;
            for (std::size_t i = 280; i <= 287; ++i)
                l[i] = 8;
            ll.build(l.data(), l.size());
            std::array<std::uint8_t, 32> d{};
            d.fill(5);
            dist.build(d.data(), d.size());
        }
    } kFixed;

    DeflateFeatures f;
    BitReader br{body.data(), body.size()};
    Huff dyn_ll, dyn_dist, cl_huff;
    bool bfinal = false;
    while (!bfinal) {
        std::uint32_t fin = 0, btype = 0;
        if (!br.read(1, fin) || !br.read(2, btype))
            return f;
        bfinal = fin != 0;
        if (btype == 0) {
            br.align_byte();
            std::uint32_t len = 0, nlen = 0;
            if (!br.read(16, len) || !br.read(16, nlen) || ((len ^ 0xFFFFu) != nlen))
                return f;
            if (!br.skip_bytes(len))
                return f;
            continue;
        }
        if (btype == 3)
            return f;
        const Huff* ll = &kFixed.ll;
        const Huff* dist = &kFixed.dist;
        std::array<std::uint8_t, 320> lens{};
        std::size_t hlit = 0;
        std::size_t hdist = 0;
        if (btype == 2) {
            f.any_dynamic = true;
            std::uint32_t hlit_m = 0, hdist_m = 0, hclen_m = 0;
            if (!br.read(5, hlit_m) || !br.read(5, hdist_m) || !br.read(4, hclen_m))
                return f;
            hlit = hlit_m + 257;
            hdist = hdist_m + 1;
            const std::size_t hclen = hclen_m + 4;
            if (hlit > 286 || hdist > 30)
                return f;
            std::array<std::uint8_t, 19> cl_lens{};
            for (std::size_t i = 0; i < hclen; ++i) {
                std::uint32_t v = 0;
                if (!br.read(3, v))
                    return f;
                cl_lens[kCodeOrder[i]] = static_cast<std::uint8_t>(v);
            }
            if (!cl_huff.build(cl_lens.data(), cl_lens.size()))
                return f;
            const std::size_t total = hlit + hdist;
            for (std::size_t i = 0; i < total;) {
                std::uint16_t s = 0;
                if (!cl_huff.decode(br, s))
                    return f;
                if (s < 16) {
                    lens[i++] = static_cast<std::uint8_t>(s);
                } else {
                    std::uint32_t extra = 0, rep = 0;
                    std::uint8_t val = 0;
                    if (s == 16) {
                        if (i == 0 || !br.read(2, extra))
                            return f;
                        val = lens[i - 1];
                        rep = 3 + extra;
                    } else if (s == 17) {
                        if (!br.read(3, extra))
                            return f;
                        rep = 3 + extra;
                    } else if (s == 18) {
                        if (!br.read(7, extra))
                            return f;
                        rep = 11 + extra;
                    } else {
                        return f;
                    }
                    if (i + rep > total)
                        return f;
                    for (std::uint32_t r = 0; r < rep; ++r)
                        lens[i++] = val;
                }
            }
            if (!dyn_ll.build(lens.data(), hlit) || !dyn_dist.build(lens.data() + hlit, hdist))
                return f;
            ll = &dyn_ll;
            dist = &dyn_dist;
        }
        std::uint64_t tokens = 0;
        std::uint64_t uncomp = 0;
        const bool track_freq = btype == 2 && (f.zlib_huff_ok || f.libdef_huff_ok);
        std::array<std::uint32_t, 286> ll_freq{};
        std::array<std::uint32_t, 30> d_freq{};
        for (;;) {
            std::uint16_t s = 0;
            if (!ll->decode(br, s))
                return f;
            if (s < 256) {
                if (track_freq)
                    ++ll_freq[s];
                ++tokens;
                ++uncomp;
            } else if (s == 256) {
                if (track_freq)
                    ++ll_freq[256];
                break;
            } else if (s <= 285) {
                if (track_freq)
                    ++ll_freq[s];
                const std::size_t li = static_cast<std::size_t>(s - 257);
                std::uint32_t le = 0, de = 0;
                if (kLenExtra[li] && !br.read(kLenExtra[li], le))
                    return f;
                const std::uint32_t mlen = kLenBase[li] + le;
                std::uint16_t ds = 0;
                if (!dist->decode(br, ds) || ds >= 30)
                    return f;
                if (track_freq)
                    ++d_freq[ds];
                if (kDistExtra[ds] && !br.read(kDistExtra[ds], de))
                    return f;
                const std::uint32_t mdist = kDistBase[ds] + de;
                ++tokens;
                uncomp += mlen;
                f.any_match = true;
                if (mdist > 1)
                    f.any_match_dist_gt_1 = true;
                if (mdist > f.max_distance)
                    f.max_distance = mdist;
                if (mlen <= 5)
                    f.any_len_le_5 = true;
                if (mlen == 3) {
                    f.any_len3_match = true;
                    if (mdist > 4096)
                        f.any_len3_dist_gt_4096 = true;
                    if (mdist > 8192)
                        f.any_len3_dist_gt_8192 = true;
                }
            } else {
                return f;
            }
        }
        // zlib 1.3.1 sets sym_end = (1 << (memLevel + 6)) - 1 (deflate.c:512) and
        // flushes non-final blocks under Z_NO_FLUSH solely when sym_next == sym_end.
        if (tokens > 16383)
            f.zlib_m8_ok = false;
        if (tokens > 32767)
            f.zlib_m9_ok = false;
        if (!bfinal) {
            if (tokens != 16383)
                f.zlib_m8_ok = false;
            if (tokens != 32767)
                f.zlib_m9_ok = false;
            // libdeflate 1.24 asserts block_length >= MIN_BLOCK_LENGTH (5000) for
            // every non-final block (deflate_compress.c:1739).
            if (uncomp < 5000)
                f.libdef_block_len_ok = false;
        }
        // libdeflate MAX_BLOCK_LENGTH = 300000 + 5000 - 1 = 304999.
        // Level 1 uses FAST_SOFT_MAX_BLOCK_LENGTH (65535): non-final blocks stop at
        // 65535 - 1 + 258 = 65792; a final block absorbs a trailing tail < 5000
        // (choose_max_block_end, deflate_compress.c:2384), so up to 70534 bytes.
        if (uncomp > 304999)
            f.libdef_block_len_ok = false;
        if ((!bfinal && uncomp > 65792) || (bfinal && uncomp > 70534))
            f.libdef_fast_block_len_ok = false;
        if (track_freq) {
            if (f.zlib_huff_ok && (f.zlib_m8_ok || f.zlib_m9_ok) && tokens <= 32767) {
                if (!zlib_check_huff_lens(ll_freq.data(), 286, 15, lens.data(), hlit) ||
                    !zlib_check_huff_lens(d_freq.data(), 30, 15, lens.data() + hlit, hdist))
                    f.zlib_huff_ok = false;
            }
            if (f.libdef_huff_ok && f.libdef_block_len_ok && uncomp <= 304999) {
                if (!libdef_check_huff_lens(ll_freq.data(), 286, 14, lens.data(), hlit, 257) ||
                    !libdef_check_huff_lens(d_freq.data(), 30, 15, lens.data() + hlit, hdist, 1))
                    f.libdef_huff_ok = false;
            }
        }
    }
    f.ok = true;
    return f;
}

bool candidate_possible(const ZParams& p, const DeflateFeatures& f) noexcept {
    if (!f.ok)
        return true;
    if ((p.strategy & 0xF0) == 0) {
        // zlib 1.3.1
        if (!f.zlib_huff_ok)
            return false;
        const std::uint32_t max_dist = (1u << static_cast<unsigned>(p.window_bits)) - 262u;
        if (f.max_distance > max_dist)
            return false;
        if (p.mem_level == 8 && !f.zlib_m8_ok)
            return false;
        if (p.mem_level == 9 && !f.zlib_m9_ok)
            return false;
        if (p.strategy == Z_HUFFMAN_ONLY)
            return !f.any_match;
        if (p.strategy == Z_RLE)
            return !f.any_match_dist_gt_1;
        if (p.strategy == Z_FIXED && f.any_dynamic)
            return false;
        if (p.strategy == Z_FILTERED && p.level >= 4 && f.any_len_le_5)
            return false;
        if (p.level >= 4 && f.any_len3_dist_gt_4096)
            return false;
        return true;
    }
    if (p.strategy == 0x10) {
        // libdeflate 1.24
        if (!f.libdef_huff_ok || !f.libdef_block_len_ok)
            return false;
        if (p.level == 1 && (!f.libdef_fast_block_len_ok || f.any_len3_match))
            return false;
        if (p.level >= 2 && p.level <= 4 && f.any_len3_dist_gt_4096)
            return false;
        // Both lazy (5..7) and lazy2 (8..9) run deflate_compress_lazy_generic,
        // rejecting cur_len == 3 && cur_offset > 8192 and only replacing a len-3
        // match with a strictly smaller offset (deflate_compress.c:2666-2755).
        if (p.level >= 5 && p.level <= 9 && f.any_len3_dist_gt_8192)
            return false;
        return true;
    }
    return true;
}

struct LibdeflateCache {
    struct Slot {
        std::once_flag once;
        libdeflate_compressor* c = nullptr;
    };
    std::array<Slot, 13> slots;
    ~LibdeflateCache() {
        for (auto& s : slots)
            if (s.c)
                libdeflate_free_compressor(s.c);
    }
    // Safe across parallel BatchPool workers because each level 1..12 appears
    // at most once in a deduplicated candidate order.
    libdeflate_compressor* get(int level) {
        auto& s = slots[static_cast<std::size_t>(level)];
        std::call_once(s.once, [&] { s.c = libdeflate_alloc_compressor(level); });
        return s.c;
    }
};

// Per-worker z_stream cache keyed by (window_bits in 9..15, mem_level in 8..9).
// After deflateReset, zlib 1.3.1 sets last_flush == -2, so deflateParams
// switches level/strategy without flushing and produces output identical to
// deflateInit2 (deflate.c:752-794).
struct ZlibDeflateCache {
    struct Slot {
        z_stream z{};
        bool ready = false;
    };
    std::array<Slot, 14> slots{};
    ~ZlibDeflateCache() {
        for (auto& s : slots)
            if (s.ready)
                deflateEnd(&s.z);
    }
    ZlibDeflateCache() = default;
    ZlibDeflateCache(const ZlibDeflateCache&) = delete;
    ZlibDeflateCache& operator=(const ZlibDeflateCache&) = delete;

    z_stream* acquire(const ZParams& p, bool* oom) {
        if (p.window_bits < 9 || p.window_bits > 15 || (p.mem_level != 8 && p.mem_level != 9))
            return nullptr;
        const std::size_t slot_idx =
            static_cast<std::size_t>(p.window_bits - 9) * 2u + static_cast<std::size_t>(p.mem_level - 8);
        Slot& s = slots[slot_idx];
        if (!s.ready) {
            const int rc = deflateInit2(&s.z, p.level, Z_DEFLATED, -p.window_bits, p.mem_level, p.strategy);
            if (rc != Z_OK) {
                if (rc == Z_MEM_ERROR && oom)
                    *oom = true;
                return nullptr;
            }
            s.ready = true;
            return &s.z;
        }
        int rc = deflateReset(&s.z);
        if (rc == Z_OK) {
            s.z.next_in = nullptr;
            s.z.avail_in = 0;
            s.z.next_out = nullptr;
            s.z.avail_out = 0;
            rc = deflateParams(&s.z, p.level, p.strategy);
        }
        if (rc != Z_OK) {
            if (rc == Z_MEM_ERROR && oom)
                *oom = true;
            return nullptr;
        }
        return &s.z;
    }
};

// Whether the pinned encoder is zlib, the only one that takes its input in pieces.
bool is_zlib(const ZParams& p) {
    return (p.strategy & 0xF0) == 0;
}

// Runs zlib over `size` bytes, handing each output chunk to `sink`, which
// returns false to stop. `input` returns the next piece, at most kFeed bytes
// that stay valid until the next call, or an empty one to stop. All pieces but
// the last must be multiples of kPiece: zlib refills its window up to a multiple
// of the window size, and when a refill ends elsewhere the window slides at
// another moment, which can cost a match and so change the output.
template <typename Input, typename Sink>
bool run_zlib(std::uint64_t size, const ZParams& p, Input&& input, Sink&& sink, bool* oom,
              ZlibDeflateCache* z_cache) {
    z_stream local_z{};
    z_stream* z = nullptr;
    bool owns_z = false;
    if (z_cache && p.window_bits >= 9 && p.window_bits <= 15 && (p.mem_level == 8 || p.mem_level == 9)) {
        bool z_oom = false;
        z = z_cache->acquire(p, &z_oom);
        if (!z) {
            if (z_oom && oom)
                *oom = true;
            return false;
        }
    } else {
        const int init_rc =
            deflateInit2(&local_z, p.level, Z_DEFLATED, -p.window_bits, p.mem_level, p.strategy);
        if (init_rc != Z_OK) {
            if (init_rc == Z_MEM_ERROR && oom)
                *oom = true;
            return false;
        }
        z = &local_z;
        owns_z = true;
    }
    std::array<Bytef, kChunk> buf{};
    std::uint64_t fed = 0;
    bool ok = false;
    z->next_in = nullptr;
    z->avail_in = 0;
    z->next_out = nullptr;
    z->avail_out = 0;
    while (true) {
        if (z->avail_in == 0 && fed < size) {
            const ByteSpan piece = input();
            if (piece.empty())
                break;
            z->next_in = const_cast<Bytef*>(piece.data());
            z->avail_in = static_cast<uInt>(piece.size());
            fed += piece.size();
        }
        z->next_out = buf.data();
        z->avail_out = static_cast<uInt>(buf.size());
        const int ret = deflate(z, fed == size ? Z_FINISH : Z_NO_FLUSH);
        const std::size_t got = buf.size() - z->avail_out;
        if (ret == Z_STREAM_ERROR || (ret == Z_BUF_ERROR && got == 0))
            break;
        if (got && !sink(ByteSpan(buf.data(), got)))
            break;
        if (ret == Z_STREAM_END) {
            ok = true;
            break;
        }
    }
    z->next_in = nullptr;
    z->avail_in = 0;
    z->next_out = nullptr;
    z->avail_out = 0;
    if (owns_z)
        deflateEnd(&local_z);
    return ok;
}

int asks_to_stop(void* give_up) {
    return (*static_cast<const std::function<bool()>*>(give_up))() ? 1 : 0;
}

// Runs the pinned encoder over `data`, handing each output chunk to `sink`,
// which returns false to stop. True when the stream completed with every
// chunk accepted. Zopfli hands over its output only at the end, so it asks
// `give_up` while it encodes.
template <typename Sink>
bool run_deflate(ByteSpan data, const ZParams& p, Sink&& sink, std::size_t max_body = ~std::size_t{0},
                 bool* oom = nullptr, LibdeflateCache* ld_cache = nullptr,
                 ZlibDeflateCache* z_cache = nullptr, const std::function<bool()>& give_up = {}) {
    if (p.strategy == 0x10) {
        libdeflate_compressor* c = ld_cache ? ld_cache->get(p.level) : libdeflate_alloc_compressor(p.level);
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
        if (!ld_cache)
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
        const int made = packer_zopfli_deflate(&zo, 2, 1, data.data(), data.size(), &bp, &out, &size,
                                               give_up ? &asks_to_stop : nullptr,
                                               const_cast<std::function<bool()>*>(&give_up));
        if (made != 1) {
            if (oom && made == 0)
                *oom = true;
            return false;
        }
        const std::unique_ptr<unsigned char, decltype(&std::free)> owned(out, &std::free);
        if (!out)
            return false;
        return sink(ByteSpan(out, size));
    }
    std::size_t fed = 0;
    return run_zlib(
        data.size(), p,
        [&] {
            const ByteSpan piece = data.subspan(fed, std::min(data.size() - fed, kFeed));
            fed += piece.size();
            return piece;
        },
        sink, oom, z_cache);
}

// `give_up` is polled between output chunks, and during a Zopfli encoding: a
// try stops once it returns true.
bool reproduces(ByteSpan inflated, ByteSpan body, const ZParams& p, const std::function<bool()>& give_up = {},
                bool* oom = nullptr, LibdeflateCache* ld_cache = nullptr,
                ZlibDeflateCache* z_cache = nullptr) {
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
        body.size(), oom, ld_cache, z_cache, give_up);
    return done && pos == body.size();
}

// Settings to try, most likely first. `level_class` is the zlib header's
// FLEVEL or the gzip XFL hint (-1: none). Z_FILTERED changes the output only
// at levels 4-9. In v2, also searches Z_RLE / Z_FIXED / Z_HUFFMAN_ONLY,
// libdeflate 1.24 (levels 1-12), and Zopfli 1.0.3 (for streams <= 64 KiB).
std::vector<ZParams> search_order(int level_class, int window_bits, bool filtered_first,
                                  std::uint8_t first_byte, std::size_t inflated_size,
                                  const std::optional<ZParams>& last, const DeflateFeatures& feat) {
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
        if (!candidate_possible(p, feat))
            return;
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
    // zlib's deflate_rle ignores `level` (deflate.c:2038); level 6 matches all.
    push({6, 8, window_bits, Z_RLE});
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

// Zopfli's output is among the smallest there is. A stream clearly larger than
// that of libdeflate's strongest level is not Zopfli's, whose settings take a
// hundred times as long to try (D-0111).
bool can_be_zopfli(ByteSpan inflated, ByteSpan body, LibdeflateCache& cache) {
    libdeflate_compressor* c = cache.get(12);
    if (!c)
        return true;
    Bytes out(body.size());
    const std::size_t n =
        libdeflate_deflate_compress(c, inflated.data(), inflated.size(), out.data(), out.size());
    return n == 0 || n + n / 100 + 4 >= body.size();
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

std::size_t varint_size(std::uint64_t v) {
    std::size_t n = 1;
    while (v >>= 7)
        ++n;
    return n;
}

// Bytes of a stream's entry in the table when `gap` bytes lie between the stream
// before it and its own first segment.
std::size_t entry_size(std::uint64_t gap, const std::vector<Segment>& segs, std::uint64_t inflated) {
    std::size_t n = 4 + varint_size(inflated) + varint_size(segs.size());
    std::uint64_t at = segs.front().offset - gap;
    for (const auto& g : segs) {
        n += varint_size(g.offset - at) + varint_size(g.length);
        at = g.offset + g.length;
    }
    return n;
}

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
    // `one_table`: no more streams than one stream table of the format holds.
    Finder(ByteSpan in, const TransformContext& ctx, bool one_table)
        : in_(in), ctx_(ctx), threads_(std::max(1u, ctx.threads)), pool_(threads_),
          max_streams_(one_table ? kMaxStreams : kMaxStreamsOfInput),
          max_table_(one_table ? kMaxParams : ~std::size_t{0}) {
        budget_ =
            ctx.max_expansion > in.size() ? ctx.max_expansion - in.size() : (ctx.max_expansion ? 0 : ~0ull);
        if (inflateInit2(&inf_z_, -15) == Z_OK)
            inf_z_ready_ = true;
        z_caches_.reserve(threads_);
        ld_caches_.reserve(threads_);
        for (unsigned i = 0; i < threads_; ++i) {
            z_caches_.push_back(std::make_unique<ZlibDeflateCache>());
            ld_caches_.push_back(std::make_unique<LibdeflateCache>());
        }
    }
    ~Finder() {
        if (inf_z_ready_)
            inflateEnd(&inf_z_);
    }
    Finder(const Finder&) = delete;
    Finder& operator=(const Finder&) = delete;

    void run() {
        png();
        merge();
        gzip();
        merge();
        zip();
        merge();
        zlib_anywhere();
    }

    // What the note of a rebuilt input says about the streams it keeps as they are.
    std::string left_alone() const {
        std::string note;
        if (unmatched)
            note += std::format("; {} stream{} not reproducible by the pinned DEFLATE encoders kept as is",
                                unmatched, unmatched == 1 ? "" : "s");
        if (over_limit)
            note += std::format("; {} stream{} inflating {} times or more kept as is", over_limit,
                                over_limit == 1 ? "" : "s", ctx_.max_stream_inflation);
        return note;
    }

    std::vector<Stream> streams;
    std::size_t unmatched = 0;
    std::size_t over_limit = 0; // streams above TransformContext::max_stream_inflation
    DeflateShare share;
    std::atomic<bool> oom{false};
    // A rebuilt PNG image data stream: where it starts and the image header
    // (IHDR data) that png-unfilter needs (D-0058).
    std::optional<std::uint64_t> png_stream;
    ByteSpan png_header;

private:
    struct PreparedSite {
        Site s;
        Bytes copy; // owns logical bytes when s.areas.size() > 1
        ByteSpan body;
        std::vector<Segment> segs;
        Range range;
        Bytes inflated;
        std::size_t table = 0;
        // Populated by speculative batch workers.
        bool feat_ready = false;
        DeflateFeatures feat;
        std::vector<ZParams> zopfli_candidates;
        std::optional<ZParams> non_zopfli_match;
        bool matched_batch_last = false;
        bool searched_all_non_zopfli = false;
        bool starts_with_zopfli = false;
    };

    // Inflates and validates one site without running settings search. Always
    // sets `range_out` when the raw DEFLATE stream inflated successfully.
    std::optional<PreparedSite> prepare_site(const Site& s, std::optional<Range>& range_out) {
        range_out.reset();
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
        if (!inf_z_ready_)
            return std::nullopt;
        auto inf = inflate_raw(inf_z_, logical.subspan(static_cast<std::size_t>(s.skip)), budget_, produced);
        budget_ -= produced;
        if (!inf)
            return std::nullopt;
        const ByteSpan body = logical.subspan(static_cast<std::size_t>(s.skip), inf->body);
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
        range_out = r;
        if (body.size() < kMinBody) {
            share.deflate_bytes_skipped_small += body.size();
            return std::nullopt;
        }
        if (inf->data.size() <= body.size() || segs.size() > kMaxSegments)
            return std::nullopt;
        if (ctx_.max_stream_inflation && inf->data.size() / ctx_.max_stream_inflation >= body.size()) {
            ++over_limit;
            return std::nullopt;
        }
        PreparedSite ps;
        ps.s = s;
        ps.copy = std::move(copy);
        const ByteSpan base = ps.copy.empty() ? in_.subspan(static_cast<std::size_t>(s.areas[0].offset),
                                                            static_cast<std::size_t>(s.areas[0].length))
                                              : ByteSpan(ps.copy);
        ps.body = base.subspan(static_cast<std::size_t>(s.skip), inf->body);
        ps.segs = std::move(segs);
        ps.range = r;
        ps.inflated = std::move(inf->data);
        ps.table = entry_size(ps.segs.front().offset, ps.segs, ps.inflated.size());
        return ps;
    }

    bool allow_non_zopfli(const ZParams& p, std::size_t inflated_size) const {
        if (p.strategy == 0x10 && p.level >= 10 && inflated_size > (64u << 10) && ctx_.deadline &&
            std::chrono::steady_clock::now() + std::chrono::milliseconds(1500) >= *ctx_.deadline)
            return false;
        return true;
    }

    bool zopfli_given_up() const { return zopfli_matched_bytes_ == 0 && zopfli_misses_ >= kMaxZopfliMisses; }

    bool try_zopfli(const ZParams& p, ByteSpan inflated, ByteSpan body) {
        if (zopfli_given_up() || inflated.size() > kMaxZopfliTotal - zopfli_matched_bytes_)
            return false;
        // Block-splitting Zopfli (0x21) runs ZopfliBlockSplit (O(N^2) below
        // 1,024 LZ77 symbols; D-0059) before the encode pass and therefore
        // needs wider deadline headroom than single-block 0x20.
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
        if (!ok)
            ++zopfli_misses_;
        return ok;
    }

    bool fits_table(const PreparedSite& ps) const {
        return ps.table <= kMaxParams - kTableHead && ps.table <= max_table_ - table_bytes_;
    }

    void commit_match(PreparedSite& ps, const ZParams& p) {
        last_ = p;
        if (p.strategy >= 0x20)
            zopfli_matched_bytes_ += ps.inflated.size();
        table_bytes_ += ps.table;
        share.deflate_bytes_rebuilt += ps.body.size();
        ++share.deflate_streams_rebuilt;
        streams.push_back({std::move(ps.segs), p, std::move(ps.inflated)});
    }

    // Matches one prepared site against `last_` first (skipping
    // analyze_deflate on a hit), then falls back to full pruned search.
    void match_one_site(PreparedSite& ps, bool already_tried_last = false) {
        bool tried_last = already_tried_last;
        if (!already_tried_last && !ps.feat_ready && last_ && last_->window_bits == ps.s.window_bits &&
            last_->strategy < 0x20 && allow_non_zopfli(*last_, ps.inflated.size())) {
            bool local_oom = false;
            const bool ok = reproduces(
                ps.inflated, ps.body, *last_, [&] { return ctx_.expired(); }, &local_oom, ld_caches_[0].get(),
                z_caches_[0].get());
            if (local_oom) {
                oom.store(true, std::memory_order_relaxed);
                return;
            }
            if (ok) {
                commit_match(ps, *last_);
                return;
            }
            tried_last = true;
        }
        if (!ps.feat_ready) {
            ps.feat = analyze_deflate(ps.body);
            ps.feat_ready = true;
        }
        auto order = search_order(ps.s.level_class, ps.s.window_bits, ps.s.filtered_first, ps.body[0],
                                  ps.inflated.size(), last_, ps.feat);
        if (tried_last && last_ && !order.empty() && order[0] == *last_)
            order.erase(order.begin());
        if (const auto p = first_match(order, ps.inflated, ps.body)) {
            commit_match(ps, *p);
        } else if (!oom.load(std::memory_order_relaxed) && !ctx_.expired()) {
            ++unmatched;
        }
    }

    // Evaluates a batch of independent deflated sites speculatively in parallel
    // against `last_`, then commits strictly in stream order so output,
    // `zopfli_budget_`, and `table_bytes_` match single-threaded execution.
    void flush_batch(std::vector<PreparedSite>& batch) {
        if (batch.empty())
            return;
        if (threads_ <= 1 || batch.size() == 1) {
            for (auto& ps : batch) {
                if (full() || ctx_.expired() || oom.load(std::memory_order_relaxed))
                    break;
                share.deflate_bytes_total += ps.body.size();
                ++share.deflate_streams_total;
                if (!fits_table(ps))
                    continue;
                match_one_site(ps);
            }
            batch.clear();
            return;
        }

        const std::optional<ZParams> batch_last = last_;
        const bool batch_last_ok = batch_last && batch_last->strategy < 0x20;
        const bool batch_last_is_zopfli = batch_last && batch_last->strategy >= 0x20;
        std::atomic<std::size_t> next_item{0};
        const std::size_t workers = std::min<std::size_t>(threads_, batch.size());
        pool_.run(workers, [&](std::size_t w) {
            ZlibDeflateCache* zc = z_caches_[w].get();
            LibdeflateCache* ldc = ld_caches_[w].get();
            const auto stop_cb = [&] { return ctx_.expired() || oom.load(std::memory_order_relaxed); };
            for (;;) {
                if (stop_cb())
                    return;
                const std::size_t idx = next_item.fetch_add(1, std::memory_order_relaxed);
                if (idx >= batch.size())
                    return;
                PreparedSite& ps = batch[idx];
                bool tried_batch_last = false;
                // Fast *batch_last probe BEFORE calling analyze_deflate.
                if (batch_last_ok && batch_last->window_bits == ps.s.window_bits &&
                    allow_non_zopfli(*batch_last, ps.inflated.size())) {
                    bool local_oom = false;
                    if (reproduces(ps.inflated, ps.body, *batch_last, stop_cb, &local_oom, ldc, zc)) {
                        ps.non_zopfli_match = *batch_last;
                        ps.matched_batch_last = true;
                        continue;
                    }
                    if (local_oom) {
                        oom.store(true, std::memory_order_relaxed);
                        return;
                    }
                    tried_batch_last = true;
                }
                if (stop_cb())
                    return;
                ps.feat = analyze_deflate(ps.body);
                ps.feat_ready = true;
                if (batch_last_is_zopfli)
                    continue;
                // Leave large *batch_last misses for first_match() during commit so
                // all threads parallelize their candidate search instead of stalling.
                if (ps.inflated.size() > (64u << 10))
                    continue;
                const auto order = search_order(ps.s.level_class, ps.s.window_bits, ps.s.filtered_first,
                                                ps.body[0], ps.inflated.size(), batch_last, ps.feat);
                if (order.empty()) {
                    ps.searched_all_non_zopfli = true;
                    continue;
                }
                if (order[0].strategy >= 0x20) {
                    ps.starts_with_zopfli = true;
                    continue;
                }
                bool local_oom = false;
                bool skipped_deadline = false;
                bool aborted = false;
                for (const auto& cand : order) {
                    if (stop_cb()) {
                        aborted = true;
                        return;
                    }
                    if (tried_batch_last && cand == *batch_last)
                        continue;
                    if (cand.strategy >= 0x20) {
                        ps.zopfli_candidates.push_back(cand);
                        continue;
                    }
                    if (!allow_non_zopfli(cand, ps.inflated.size())) {
                        skipped_deadline = true;
                        continue;
                    }
                    if (reproduces(ps.inflated, ps.body, cand, stop_cb, &local_oom, ldc, zc)) {
                        ps.non_zopfli_match = cand;
                        ps.zopfli_candidates.clear();
                        ps.searched_all_non_zopfli = !skipped_deadline;
                        aborted = true;
                        break;
                    }
                    if (local_oom) {
                        oom.store(true, std::memory_order_relaxed);
                        return;
                    }
                }
                if (!aborted && !skipped_deadline)
                    ps.searched_all_non_zopfli = true;
                if (!ps.zopfli_candidates.empty() &&
                    (zopfli_given_up() || !can_be_zopfli(ps.inflated, ps.body, *ldc)))
                    ps.zopfli_candidates.clear();
            }
        });

        for (auto& ps : batch) {
            if (full() || ctx_.expired() || oom.load(std::memory_order_relaxed))
                break;
            share.deflate_bytes_total += ps.body.size();
            ++share.deflate_streams_total;
            if (!fits_table(ps))
                continue;
            // Case A: fast *batch_last hit with unchanged last_.
            if (ps.matched_batch_last && ps.non_zopfli_match && last_ == batch_last) {
                commit_match(ps, *ps.non_zopfli_match);
                continue;
            }
            // Case B: complete non-Zopfli speculative search on a small stream.
            if (ps.searched_all_non_zopfli && !ps.starts_with_zopfli && (!last_ || last_->strategy < 0x20)) {
                if (ps.non_zopfli_match) {
                    if (last_ != batch_last && last_ && last_->window_bits == ps.s.window_bits &&
                        *last_ != *ps.non_zopfli_match && candidate_possible(*last_, ps.feat) &&
                        allow_non_zopfli(*last_, ps.inflated.size())) {
                        bool local_oom = false;
                        const bool hit = reproduces(
                            ps.inflated, ps.body, *last_, [&] { return ctx_.expired(); }, &local_oom,
                            ld_caches_[0].get(), z_caches_[0].get());
                        if (local_oom) {
                            oom.store(true, std::memory_order_relaxed);
                            break;
                        }
                        if (hit) {
                            commit_match(ps, *last_);
                            continue;
                        }
                    }
                    commit_match(ps, *ps.non_zopfli_match);
                    continue;
                }
                bool matched = false;
                for (const auto& zp : ps.zopfli_candidates) {
                    if (try_zopfli(zp, ps.inflated, ps.body)) {
                        commit_match(ps, zp);
                        matched = true;
                        break;
                    }
                    if (oom.load(std::memory_order_relaxed))
                        break;
                }
                if (!matched && !oom.load(std::memory_order_relaxed) && !ctx_.expired())
                    ++unmatched;
                continue;
            }
            // Case C: large *batch_last miss, Zopfli last_, or changed last_.
            const bool already_tried_last = (last_ == batch_last && !ps.matched_batch_last && batch_last_ok &&
                                             batch_last->window_bits == ps.s.window_bits);
            match_one_site(ps, already_tried_last);
        }
        batch.clear();
    }

    // Inflates and matches one site. Returns the body's input range when the
    // data inflated (whether or not zlib reproduced it).
    std::optional<Range> attempt(const Site& s) {
        std::optional<Range> r;
        auto ps = prepare_site(s, r);
        if (!ps)
            return r;
        share.deflate_bytes_total += ps->body.size();
        ++share.deflate_streams_total;
        if (!fits_table(*ps))
            return r;
        match_one_site(*ps);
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
        // Whether the stream can be Zopfli's: asked when its first setting is due.
        std::optional<bool> possible;
        const auto try_if_possible = [&](const ZParams& p) {
            if (!possible)
                possible = !zopfli_given_up() && can_be_zopfli(inflated, body, *ld_caches_[0]);
            return *possible && try_zopfli(p, inflated, body);
        };
        if (order[0].strategy >= 0x20) {
            if (try_if_possible(order[0]))
                return order[0];
            if (oom.load(std::memory_order_relaxed))
                return std::nullopt;
        } else if (allow_non_zopfli(order[0], inflated.size())) {
            bool local_oom = false;
            if (reproduces(
                    inflated, body, order[0], [&] { return ctx_.expired(); }, &local_oom, ld_caches_[0].get(),
                    z_caches_[0].get()))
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
                if (try_if_possible(order[idx]))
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
                    if (!allow_non_zopfli(order[i], inflated.size()))
                        return;
                    bool local_oom = false;
                    const bool ok = reproduces(
                        inflated, body, order[i],
                        [&] { return found < i || ctx_.expired() || oom.load(std::memory_order_relaxed); },
                        &local_oom, ld_caches_[k].get(), z_caches_[k].get());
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

    bool full() const { return streams.size() >= max_streams_; }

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
        const std::size_t max_batch =
            threads_ > 1 ? std::max<std::size_t>(static_cast<std::size_t>(threads_) * 4u, 16u) : 1u;
        constexpr std::size_t kMaxBatchBytes = 16u << 20;
        std::vector<PreparedSite> batch;
        std::size_t batch_bytes = 0;
        std::size_t ci = 0;
        for (std::size_t pos = 0; pos + 30 <= in_.size();) {
            if (ctx_.expired() || full() || oom.load(std::memory_order_relaxed))
                break;
            while (ci < covered_.size() && covered_[ci].end <= pos)
                ++ci;
            if (ci < covered_.size() && covered_[ci].begin <= pos) {
                pos = static_cast<std::size_t>(covered_[ci].end);
                continue;
            }
            const std::uint8_t* p = static_cast<const std::uint8_t*>(
                std::memchr(in_.data() + pos, 'P', in_.size() - 30 - pos + 1));
            if (!p)
                break;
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
            std::optional<Range> r;
            auto ps = prepare_site(s, r);
            if (!r) {
                pos += 4;
                continue;
            }
            pending_.push_back(*r);
            pos = static_cast<std::size_t>(r->end);
            if (ps) {
                batch_bytes += ps->inflated.size();
                batch.push_back(std::move(*ps));
                const std::size_t target_batch =
                    (!last_ && streams.empty() && unmatched == 0) ? 1 : max_batch;
                if (batch.size() >= target_batch || batch_bytes >= kMaxBatchBytes ||
                    streams.size() + batch.size() >= max_streams_) {
                    flush_batch(batch);
                    batch_bytes = 0;
                }
            }
        }
        flush_batch(batch);
    }

    // zlib streams anywhere outside the ranges found so far.
    void zlib_anywhere() {
        const std::size_t max_batch =
            threads_ > 1 ? std::max<std::size_t>(static_cast<std::size_t>(threads_) * 4u, 16u) : 1u;
        constexpr std::size_t kMaxBatchBytes = 16u << 20;
        std::vector<PreparedSite> batch;
        std::size_t batch_bytes = 0;
        std::size_t ci = 0;
        for (std::size_t pos = 0; pos + 2 < in_.size();) {
            if ((pos & 0xFFF) == 0 && ctx_.expired())
                break;
            if (full() || oom.load(std::memory_order_relaxed))
                break;
            while (ci < covered_.size() && covered_[ci].end <= pos)
                ++ci;
            if (ci < covered_.size() && covered_[ci].begin <= pos) {
                pos = static_cast<std::size_t>(covered_[ci].end);
                continue;
            }
            if (!zlib_header(in_[pos], in_[pos + 1]) || ((in_[pos + 2] >> 1) & 3u) == 3u) {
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
            std::optional<Range> r;
            auto ps = prepare_site(s, r);
            pos = r ? static_cast<std::size_t>(std::min<std::uint64_t>(r->end + 4, limit)) : pos + 1;
            if (ps) {
                batch_bytes += ps->inflated.size();
                batch.push_back(std::move(*ps));
                const std::size_t target_batch =
                    (!last_ && streams.empty() && unmatched == 0) ? 1 : max_batch;
                if (batch.size() >= target_batch || batch_bytes >= kMaxBatchBytes ||
                    streams.size() + batch.size() >= max_streams_) {
                    flush_batch(batch);
                    batch_bytes = 0;
                }
            }
        }
        flush_batch(batch);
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
    z_stream inf_z_{};
    bool inf_z_ready_ = false;
    std::vector<std::unique_ptr<ZlibDeflateCache>> z_caches_;
    std::vector<std::unique_ptr<LibdeflateCache>> ld_caches_;
    std::uint64_t budget_ = 0;
    std::uint64_t zopfli_matched_bytes_ = 0;
    std::uint64_t zopfli_budget_ = 256u << 10;
    unsigned zopfli_misses_ = 0;
    std::size_t max_streams_, max_table_;
    std::size_t table_bytes_ = kTableHead; // at most, since the gaps are not known before the end
    std::optional<ZParams> last_;
    std::vector<Range> covered_, pending_;
};

// Parts already in memory.
class SpanParts final : public PartSource {
public:
    explicit SpanParts(std::span<const ByteSpan> parts) : parts_(parts) {}
    std::size_t count() const override { return parts_.size(); }
    std::uint64_t size(std::size_t part) const override { return parts_[part].size(); }
    Result<PartView> read(std::size_t part, std::uint64_t offset, std::uint64_t length) override {
        return PartView{
            parts_[part].subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(length))};
    }

private:
    std::span<const ByteSpan> parts_;
};

// What one thread keeps between the streams it encodes.
struct EncoderCaches {
    LibdeflateCache libdeflate;
    ZlibDeflateCache zlib;
};

// Inflated data on its way to the threads that encode it. Any of them reads the
// next piece, one at a time and before anything else, so that all have work. A
// piece is a view of a decoded block. Another block is loaded once the views of
// all blocks but the last are gone, so no more than two are in memory. Pieces
// that had to be copied stop the reading once they add up to kMaxCopied.
class InflatedFeed {
public:
    struct Piece {
        PartView view;
        std::uint64_t load = 0; // number of the block it views
    };
    struct Job {
        std::size_t task = 0;
        std::deque<Piece> pieces{};
        bool encoding = false; // the encoder has the first piece
    };
    struct Read {
        std::shared_ptr<Job> job;
        PartView view;
        bool first = false; // of its stream
        std::optional<bool>
            next_loads{}; // whether the read after this one loads a block; nothing: it was the last
    };
    using ReadNext = std::function<std::optional<Read>()>; // nothing after a failure
    using Encode = std::function<bool(Job&, EncoderCaches&)>;

    InflatedFeed(ReadNext read, bool first_loads, Encode encode)
        : read_(std::move(read)), encode_(std::move(encode)), next_loads_(first_loads) {}

    // Reads and encodes until all streams are done or one failed.
    void work(EncoderCaches& caches) {
        std::unique_lock lock(m_);
        while (!failed_) {
            if (try_read(lock))
                continue;
            if (!jobs_.empty()) {
                encode_first(lock, caches);
            } else if (!next_loads_) {
                return;
            } else {
                cv_.wait(lock);
            }
        }
    }
    void fail() {
        {
            std::lock_guard lock(m_);
            failed_ = true;
        }
        cv_.notify_all();
    }
    // For the encoder: the next piece of its stream, which replaces the last.
    // Empty after a failure.
    ByteSpan next(Job& job) {
        std::unique_lock lock(m_);
        if (job.encoding)
            pop(job);
        job.encoding = false;
        while (!failed_ && job.pieces.empty()) {
            if (!try_read(lock))
                cv_.wait(lock);
        }
        if (failed_)
            return {};
        job.encoding = true;
        return job.pieces.front().view.bytes;
    }

private:
    static constexpr std::uint64_t kMaxCopied = 8u << 20;

    // False when nothing may be read now.
    bool try_read(std::unique_lock<std::mutex>& lock) {
        if (!next_loads_ || reading_ || copied_ >= kMaxCopied || (*next_loads_ && older_ != 0))
            return false;
        reading_ = true;
        if (*next_loads_) {
            older_ = std::exchange(newer_, 0);
            ++load_;
        }
        lock.unlock();
        std::optional<Read> r = read_();
        lock.lock();
        reading_ = false;
        if (r) {
            if (r->first)
                jobs_.push_back(r->job);
            copied_ += r->view.copy.size();
            ++newer_;
            r->job->pieces.push_back({std::move(r->view), load_});
            next_loads_ = r->next_loads;
        } else {
            failed_ = true;
        }
        cv_.notify_all();
        return true;
    }
    void encode_first(std::unique_lock<std::mutex>& lock, EncoderCaches& caches) {
        const std::shared_ptr<Job> job = std::move(jobs_.front());
        jobs_.pop_front();
        lock.unlock();
        const bool ok = encode_(*job, caches);
        lock.lock();
        while (!job->pieces.empty())
            pop(*job);
        if (!ok) {
            failed_ = true;
            cv_.notify_all();
        }
    }
    void pop(Job& job) {
        const Piece& piece = job.pieces.front();
        copied_ -= piece.view.copy.size();
        --(piece.load == load_ ? newer_ : older_);
        job.pieces.pop_front();
        cv_.notify_all();
    }

    ReadNext read_;
    Encode encode_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::shared_ptr<Job>>
        jobs_;                          // streams no thread encodes yet; more pieces may come for the last
    std::optional<bool> next_loads_;    // see Read
    std::uint64_t load_ = 0;            // blocks loaded
    std::size_t newer_ = 0, older_ = 0; // pieces that view the last block, and others
    std::uint64_t copied_ = 0;
    bool reading_ = false;
    bool failed_ = false;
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
        Finder f(input, ctx, true);
        PACKER_TRY_ASSIGN(const bool found, search(f, input, ctx));
        if (!found)
            return std::optional<TransformOutput>{};
        PACKER_TRY_ASSIGN(TransformOutput out, rebuild(f, f.streams, input, 0, input.size()));
        out.note += f.left_alone();
        return std::optional<TransformOutput>(std::move(out));
    }

    // Whether the input has streams to rebuild; they are in order of position then.
    Result<bool> search(Finder& f, ByteSpan input, const TransformContext& ctx) const {
        if (input.size() > info().max_input)
            return false;
        f.run();
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (f.oom.load(std::memory_order_relaxed))
            return make_error(ErrorCode::out_of_memory, "deflate-rebuild: out of memory");
        std::sort(f.streams.begin(), f.streams.end(), [](const Stream& a, const Stream& b) {
            return a.segments.front().offset < b.segments.front().offset;
        });
        return !f.streams.empty();
    }

    // The bytes from `begin` to `end` of the input with `streams`, which lie there.
    static Result<TransformOutput> rebuild(const Finder& f, std::span<const Stream> streams, ByteSpan input,
                                           std::uint64_t begin, std::uint64_t end) {
        TransformOutput out;
        Writer w;
        w.varint(streams.size());
        Bytes residual, inflated;
        std::vector<std::uint64_t> starts; // of each stream's inflated data
        std::uint64_t at = begin, body = 0;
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
        residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                        input.begin() + static_cast<std::ptrdiff_t>(end));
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
        out.params = w.take();
        out.parts.push_back(std::move(residual));
        out.parts.push_back(std::move(inflated));
        if (starts.size() > 1)
            out.part_boundaries = {{}, std::move(starts)};
        return out;
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        SpanParts source(parts);
        return inverse_from(source, params, expected_size, ctx);
    }

    // Reads the inflated data in order, one block at a time, or two while several
    // threads encode it.
    Result<Bytes> inverse_from(PartSource& parts, ByteSpan params, std::uint64_t expected_size,
                               const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "deflate-rebuild: " + what);
        };
        if (parts.count() != 2)
            return corrupt("expected 2 parts");
        const std::uint64_t residual_size = parts.size(0), inflated_size = parts.size(1);
        Reader r(params, "deflate-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0)
            return corrupt("empty stream table");
        struct InverseSeg {
            std::uint64_t out_off = 0;
            std::uint64_t len = 0;
        };
        struct InverseTask {
            ZParams p;
            std::uint64_t ip = 0;
            std::uint64_t isize = 0;
            std::uint64_t body = 0;
            std::vector<InverseSeg> segs;
        };
        struct ResidualCopy {
            std::uint64_t res_off = 0;
            std::uint64_t out_off = 0;
            std::uint64_t len = 0;
        };
        std::vector<InverseTask> tasks;
        tasks.reserve(static_cast<std::size_t>(count));
        std::vector<ResidualCopy> copies;
        std::uint64_t rp = 0, ip = 0, out_pos = 0;
        const std::uint16_t ver = ctx.method_version == 0 ? 2 : ctx.method_version;
        std::uint64_t zopfli_bytes = 0;
        for (std::uint64_t k = 0; k < count; ++k) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            InverseTask task;
            PACKER_TRY_ASSIGN(const std::uint8_t level, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t mem, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t wbits, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t strategy, r.u8());
            task.p = {level, mem, wbits, strategy};
            PACKER_TRY_ASSIGN(const std::uint64_t isize, r.varint());
            if (!valid(task.p, isize, ver))
                return corrupt("invalid DEFLATE encoder settings");
            if (task.p.strategy >= 0x20) {
                if (isize > kMaxZopfliTotal - zopfli_bytes)
                    return make_error(ErrorCode::limit_exceeded,
                                      "deflate-rebuild: Zopfli stream budget exceeded");
                zopfli_bytes += isize;
            }
            if (isize > inflated_size - ip)
                return corrupt("inflated data out of range");
            PACKER_TRY_ASSIGN(const std::uint64_t nseg, r.varint_max(kMaxSegments, "segment count"));
            if (nseg == 0)
                return corrupt("stream without segments");
            std::vector<std::pair<std::uint64_t, std::uint64_t>> raw_segs;
            raw_segs.reserve(static_cast<std::size_t>(nseg));
            std::uint64_t body = 0;
            for (std::uint64_t i = 0; i < nseg; ++i) {
                PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
                PACKER_TRY_ASSIGN(const std::uint64_t len, r.varint());
                const auto b = checked_add(body, len);
                if (len == 0 || !b || *b > expected_size)
                    return corrupt("segment out of range");
                body = *b;
                raw_segs.emplace_back(gap, len);
            }
            task.ip = ip;
            task.isize = isize;
            task.body = body;
            task.segs.reserve(raw_segs.size());
            for (const auto& [gap, len] : raw_segs) {
                if (gap > residual_size - rp || gap > expected_size - out_pos)
                    return corrupt("residual out of range");
                if (gap > 0)
                    copies.push_back({rp, out_pos, gap});
                rp += gap;
                out_pos += gap;
                if (len > expected_size - out_pos)
                    return corrupt("output exceeds the recorded size");
                task.segs.push_back({out_pos, len});
                out_pos += len;
            }
            ip += isize;
            tasks.push_back(std::move(task));
        }
        PACKER_TRY_STATUS(r.expect_end());
        if (ip != inflated_size)
            return corrupt("unused inflated data");
        const std::uint64_t tail_gap = residual_size - rp;
        if (tail_gap > expected_size - out_pos)
            return corrupt("residual out of range");
        if (tail_gap > 0)
            copies.push_back({rp, out_pos, tail_gap});
        out_pos += tail_gap;
        if (out_pos != expected_size)
            return corrupt("reconstructed size differs from the recorded size");

        Bytes out;
        try {
            out.resize(static_cast<std::size_t>(expected_size));
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "deflate-rebuild: out of memory");
        }
        if (residual_size) {
            PACKER_TRY_ASSIGN(const PartView residual, parts.read(0, 0, residual_size));
            for (const auto& cp : copies)
                std::memcpy(out.data() + static_cast<std::size_t>(cp.out_off),
                            residual.bytes.data() + static_cast<std::size_t>(cp.res_off),
                            static_cast<std::size_t>(cp.len));
        }

        std::optional<Error> read_err;
        std::atomic<bool> any_oom{false};
        std::atomic<bool> any_bad_size{false};
        // `input` returns the next piece of the stream's inflated data, all of it
        // unless the encoder is zlib, or an empty one after a failure.
        auto encode = [&](const InverseTask& t, const std::function<ByteSpan()>& input,
                          EncoderCaches& caches) -> bool {
            std::size_t seg_idx = 0;
            std::uint64_t seg_pos = 0;
            std::uint64_t written = 0;
            bool oom = false;
            auto sink = [&](ByteSpan c) {
                if (ctx.stop.stop_requested())
                    return false;
                if (c.size() > t.body - written)
                    return false;
                std::size_t off = 0;
                while (off < c.size()) {
                    if (seg_idx >= t.segs.size())
                        return false;
                    const InverseSeg& seg = t.segs[seg_idx];
                    const std::uint64_t avail = seg.len - seg_pos;
                    const std::size_t take =
                        static_cast<std::size_t>(std::min<std::uint64_t>(avail, c.size() - off));
                    if (take > 0) {
                        std::memcpy(out.data() + static_cast<std::size_t>(seg.out_off + seg_pos),
                                    c.data() + off, take);
                        seg_pos += take;
                        off += take;
                        written += take;
                    }
                    if (seg_pos == seg.len) {
                        ++seg_idx;
                        seg_pos = 0;
                    }
                }
                return true;
            };
            bool done = false;
            if (is_zlib(t.p)) {
                done = run_zlib(t.isize, t.p, input, sink, &oom, &caches.zlib);
            } else {
                const ByteSpan data = t.isize ? input() : ByteSpan{};
                done =
                    data.size() == t.isize && run_deflate(data, t.p, sink, static_cast<std::size_t>(t.body),
                                                          &oom, &caches.libdeflate, &caches.zlib);
            }
            if (done && written == t.body)
                return true;
            (oom ? any_oom : any_bad_size).store(true, std::memory_order_relaxed);
            return false;
        };
        // How much of a stream's inflated data to read next: up to the end of the
        // block where the encoder allows it, and a copied piece across that end.
        auto next_read = [&](const InverseTask& t, std::uint64_t pos) -> PartRun {
            const std::uint64_t left = t.isize - pos;
            const std::uint64_t most = is_zlib(t.p) ? std::min<std::uint64_t>(left, kFeed) : left;
            const PartRun run = parts.run(1, t.ip + pos, most);
            if (run.length >= most)
                return {most, run.loads};
            if (!is_zlib(t.p))
                return {most, true};
            if (run.length >= kPiece)
                return {run.length / kPiece * kPiece, run.loads};
            return {std::min(most, kPiece), true};
        };

        // True unless the threads could not start.
        auto encode_on_threads = [&](unsigned threads) {
            std::shared_ptr<InflatedFeed::Job> job;
            std::size_t task = 0;
            std::uint64_t pos = 0; // in the stream of `task`
            PartRun next = next_read(tasks[0], 0);
            InflatedFeed feed(
                [&]() -> std::optional<InflatedFeed::Read> {
                    auto view = parts.read(1, tasks[task].ip + pos, next.length);
                    if (!view) {
                        read_err = std::move(view.error());
                        return std::nullopt;
                    }
                    InflatedFeed::Read piece;
                    piece.first = pos == 0;
                    if (piece.first) {
                        job = std::make_shared<InflatedFeed::Job>();
                        job->task = task;
                    }
                    piece.job = job;
                    piece.view = std::move(*view);
                    pos += next.length;
                    if (pos == tasks[task].isize) {
                        ++task;
                        pos = 0;
                    }
                    if (task < tasks.size()) {
                        next = next_read(tasks[task], pos);
                        piece.next_loads = next.loads;
                    }
                    return piece;
                },
                next.loads,
                [&](InflatedFeed::Job& j, EncoderCaches& caches) {
                    return encode(tasks[j.task], [&] { return feed.next(j); }, caches);
                });
            bool started = false;
            const auto work = [&](std::size_t k) {
                try {
                    if (k == 0)
                        started = true;
                    EncoderCaches caches;
                    feed.work(caches);
                } catch (...) {
                    feed.fail();
                    throw;
                }
            };
            try {
                BatchPool pool(threads);
                pool.run(threads, work);
            } catch (const std::exception&) {
                if (started)
                    throw;
            }
            return started;
        };
        const unsigned threads =
            static_cast<unsigned>(std::min<std::size_t>({ctx.threads, tasks.size(), 17}));
        if (threads < 2 || inflated_size < kParallelInflated || !encode_on_threads(threads)) {
            EncoderCaches caches;
            for (const auto& t : tasks) {
                PartView view;
                std::uint64_t pos = 0;
                auto input = [&]() -> ByteSpan {
                    view = {};
                    const std::uint64_t length = next_read(t, pos).length;
                    auto next = parts.read(1, t.ip + pos, length);
                    if (!next) {
                        read_err = std::move(next.error());
                        return {};
                    }
                    pos += length;
                    view = std::move(*next);
                    return view.bytes;
                };
                if (ctx.stop.stop_requested() || !encode(t, input, caches))
                    break;
            }
        }
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (read_err)
            return std::unexpected(std::move(*read_err));
        if (any_oom.load(std::memory_order_relaxed))
            return make_error(ErrorCode::out_of_memory, "deflate-rebuild: out of memory");
        if (any_bad_size.load(std::memory_order_relaxed))
            return corrupt("re-encoded stream differs in size from the recorded stream");
        return out;
    }
};

const DeflateRebuild& instance() {
    static const DeflateRebuild t = [] {
        codecs::init_libdeflate_dispatch();
        return DeflateRebuild{};
    }();
    return t;
}

} // namespace

const StreamTransform& deflate_rebuild() {
    return instance();
}

Result<std::optional<TransformOutput>> deflate_rebuild_sections(ByteSpan input, const TransformContext& ctx,
                                                                std::vector<DeflateSection>& sections) {
    Finder f(input, ctx, false);
    PACKER_TRY_ASSIGN(const bool found, instance().search(f, input, ctx));
    if (!found)
        return std::optional<TransformOutput>{};
    // A section ends with the last stream that its table has room for.
    struct Cut {
        std::size_t streams = 0; // up to here
        std::uint64_t end = 0;
    };
    std::vector<Cut> cuts;
    std::size_t first = 0, table = kTableHead;
    std::uint64_t end = 0;
    for (std::size_t k = 0; k < f.streams.size(); ++k) {
        const auto& s = f.streams[k];
        const std::size_t n = entry_size(s.segments.front().offset - end, s.segments, s.inflated.size());
        if (k - first == kMaxStreams || table + n > kMaxParams) {
            cuts.push_back({k, end});
            first = k;
            table = kTableHead;
        }
        table += n;
        end = s.segments.back().offset + s.segments.back().length;
    }
    if (cuts.empty()) {
        PACKER_TRY_ASSIGN(TransformOutput out, instance().rebuild(f, f.streams, input, 0, input.size()));
        out.note += f.left_alone();
        return std::optional<TransformOutput>(std::move(out));
    }
    cuts.push_back({f.streams.size(), input.size()});
    Cut from;
    for (const Cut& to : cuts) {
        const auto streams =
            std::span<const Stream>(f.streams).subspan(from.streams, to.streams - from.streams);
        PACKER_TRY_ASSIGN(TransformOutput out, instance().rebuild(f, streams, input, from.end, to.end));
        sections.push_back({from.end, to.end - from.end, std::move(out)});
        from = to;
    }
    sections.front().out.note += f.left_alone();
    return std::optional<TransformOutput>{};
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
    Finder f(input, ctx, false);
    f.run();
    return f.share;
}

} // namespace packer::transforms
