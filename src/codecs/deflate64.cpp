// Deflate64 block codec (D-0057): a raw "enhanced deflate" stream, PKWARE
// APPNOTE compression method 9. The format is DEFLATE (RFC 1951) with a
// 64 KiB window, distance codes 30 and 31 (base 32769 and 49153, 14 extra
// bits each), and length symbol 285 meaning 3 + a 16-bit extra value (lengths
// up to 65538) instead of 258. No permissively licensed Deflate64 encoder
// exists, so encoder and decoder are native. The encoder is zlib's design:
// hash chains over the window, greedy parsing at levels 1-3 and lazy
// matching at 4-9 with zlib's per-level limits, and blocks of up to 32768
// symbols each written as stored, fixed, or dynamic Huffman, whichever is
// smallest. The decoder accepts any valid stream.
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <vector>

namespace packer::codecs {
namespace {

constexpr std::uint32_t kWindow = 65536;
constexpr std::uint32_t kMinMatch = 3;
constexpr std::uint32_t kMaxMatch = 65538;
constexpr unsigned kMaxBits = 15;
constexpr unsigned kMaxClBits = 7;
constexpr std::size_t kLitLenSymbols = 286; // 286 and 287 exist in the fixed code but are invalid
constexpr std::size_t kDistSymbols = 32;
constexpr std::size_t kBlockSymbols = 32768;

constexpr std::array<std::uint16_t, 29> kLenBase = {3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                                    15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                                    67, 83, 99, 115, 131, 163, 195, 227, 3};
constexpr std::array<std::uint8_t, 29> kLenExtra = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 16};
constexpr std::array<std::uint16_t, 32> kDistBase = {
    1,   2,   3,   4,   5,    7,    9,    13,   17,   25,   33,   49,    65,    97,    129,   193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577, 32769, 49153};
constexpr std::array<std::uint8_t, 32> kDistExtra = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14};
constexpr std::array<std::uint8_t, 19> kClOrder = {16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                                   11, 4,  12, 3, 13, 2, 14, 1, 15};

constexpr ParamSpec kParams[] = {
    {.key = "level",
     .label = "Level",
     .help =
         "1-3 = greedy parsing with short hash chains (fast); 4-9 = lazy matching with longer chains (9 is "
         "slowest and smallest). zlib's per-level search limits.",
     .min = 1,
     .max = 9,
     .def = 6,
     .stored = true},
};

std::uint32_t reverse_bits(std::uint32_t code, unsigned len) {
    std::uint32_t r = 0;
    for (unsigned i = 0; i < len; ++i, code >>= 1)
        r = (r << 1) | (code & 1);
    return r;
}

// ---- Decoder -----------------------------------------------------------------

class BitReader {
public:
    explicit BitReader(ByteSpan in) : in_(in) {}
    // At least `n` (<= 32) bits in the buffer; past the input's end, zero
    // bytes are supplied and counted, so a truncated stream is detected by
    // the bits it consumed.
    void need(unsigned n) {
        while (count_ < n) {
            const std::uint64_t b = pos_ < in_.size() ? in_[pos_] : 0;
            ++pos_;
            buf_ |= b << count_;
            count_ += 8;
        }
    }
    std::uint32_t peek(unsigned n) {
        need(n);
        return static_cast<std::uint32_t>(buf_ & ((std::uint64_t{1} << n) - 1));
    }
    void drop(unsigned n) {
        buf_ >>= n;
        count_ -= n;
    }
    std::uint32_t bits(unsigned n) {
        if (n == 0)
            return 0;
        const std::uint32_t v = peek(n);
        drop(n);
        return v;
    }
    void align() { drop(count_ % 8); }
    std::uint64_t consumed_bits() const { return std::uint64_t{pos_} * 8 - count_; }
    bool past_end() const { return consumed_bits() > std::uint64_t{in_.size()} * 8; }
    // Stored blocks: the bit buffer holds whole bytes after align().
    bool copy_bytes(std::uint8_t* dst, std::size_t n) {
        while (n > 0 && count_ >= 8) {
            *dst++ = static_cast<std::uint8_t>(buf_);
            drop(8);
            --n;
        }
        if (n == 0)
            return true;
        if (pos_ > in_.size() || n > in_.size() - pos_)
            return false;
        std::memcpy(dst, in_.data() + pos_, n);
        pos_ += n;
        return true;
    }

private:
    ByteSpan in_;
    std::size_t pos_ = 0;
    std::uint64_t buf_ = 0;
    unsigned count_ = 0;
};

constexpr unsigned kFastBits = 10;

struct Huffman {
    std::array<std::uint16_t, kMaxBits + 1> count{};
    std::array<std::uint16_t, 288> symbol{};
    std::array<std::uint16_t, 1u << kFastBits> fast{}; // (length << 9) | symbol; 0 = longer or unused code
    bool empty = true;
};

// zlib's rules: an over-subscribed set is invalid, and an incomplete one is
// valid only as a single code of length 1 (not for the code-length code); a
// set with no codes is valid (no symbol can be decoded from it).
bool build(Huffman& h, std::span<const std::uint8_t> lengths, bool allow_single = true) {
    h.count.fill(0);
    for (const auto l : lengths)
        ++h.count[l];
    h.count[0] = 0;
    unsigned n = 0;
    for (unsigned len = 1; len <= kMaxBits; ++len)
        n += h.count[len];
    h.empty = n == 0;
    h.fast.fill(0);
    if (h.empty)
        return true;
    int left = 1;
    for (unsigned len = 1; len <= kMaxBits; ++len) {
        left = 2 * left - h.count[len];
        if (left < 0)
            return false;
    }
    if (left > 0 && !(allow_single && n == 1 && h.count[1] == 1))
        return false;
    std::array<std::uint16_t, kMaxBits + 2> offs{};
    for (unsigned len = 1; len <= kMaxBits; ++len)
        offs[len + 1] = static_cast<std::uint16_t>(offs[len] + h.count[len]);
    for (std::size_t s = 0; s < lengths.size(); ++s)
        if (lengths[s])
            h.symbol[offs[lengths[s]]++] = static_cast<std::uint16_t>(s);
    std::uint32_t code = 0;
    std::size_t idx = 0;
    for (unsigned len = 1; len <= kFastBits; ++len) {
        for (unsigned k = 0; k < h.count[len]; ++k, ++code) {
            const std::uint16_t e = static_cast<std::uint16_t>((len << 9) | h.symbol[idx++]);
            for (std::uint32_t r = reverse_bits(code, len); r < (1u << kFastBits); r += 1u << len)
                h.fast[r] = e;
        }
        code <<= 1;
    }
    return true;
}

// The next symbol, or -1 for a bit pattern the code does not assign.
int decode_symbol(BitReader& br, const Huffman& h) {
    if (h.empty)
        return -1;
    const std::uint32_t v = br.peek(kMaxBits);
    if (const std::uint16_t e = h.fast[v & ((1u << kFastBits) - 1)]) {
        br.drop(e >> 9);
        return e & 0x1FF;
    }
    int code = 0, first = 0, index = 0;
    for (unsigned len = 1; len <= kMaxBits; ++len) {
        code |= static_cast<int>((v >> (len - 1)) & 1);
        const int count = h.count[len];
        if (code - count < first) {
            br.drop(len);
            return h.symbol[static_cast<std::size_t>(index) + static_cast<std::size_t>(code - first)];
        }
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    return -1;
}

const std::pair<Huffman, Huffman>& fixed_codes() {
    static const std::pair<Huffman, Huffman> f = [] {
        std::array<std::uint8_t, 288> lit{};
        std::fill(lit.begin(), lit.begin() + 144, std::uint8_t{8});
        std::fill(lit.begin() + 144, lit.begin() + 256, std::uint8_t{9});
        std::fill(lit.begin() + 256, lit.begin() + 280, std::uint8_t{7});
        std::fill(lit.begin() + 280, lit.end(), std::uint8_t{8});
        std::array<std::uint8_t, 32> dist{};
        dist.fill(5);
        std::pair<Huffman, Huffman> p;
        build(p.first, lit);
        build(p.second, dist);
        return p;
    }();
    return f;
}

Status inflate64(ByteSpan in, MutableByteSpan out) {
    auto corrupt = [](const char* what) {
        return make_error(ErrorCode::corrupt, std::string("deflate64: ") + what);
    };
    BitReader br(in);
    std::size_t op = 0;
    Huffman dyn_lit, dyn_dist, cl;
    for (bool final = false; !final;) {
        final = br.bits(1) != 0;
        const std::uint32_t type = br.bits(2);
        if (type == 0) {
            br.align();
            const std::uint32_t len = br.bits(16), nlen = br.bits(16);
            if (len != (~nlen & 0xFFFFu))
                return corrupt("stored block length check failed");
            if (len > out.size() - op)
                return corrupt("stream larger than the recorded size");
            if (!br.copy_bytes(out.data() + op, len))
                return corrupt("truncated stream");
            op += len;
        } else if (type == 1 || type == 2) {
            const Huffman* lit = &fixed_codes().first;
            const Huffman* dist = &fixed_codes().second;
            if (type == 2) {
                const unsigned hlit = br.bits(5) + 257, hdist = br.bits(5) + 1, hclen = br.bits(4) + 4;
                if (hlit > kLitLenSymbols)
                    return corrupt("too many length symbols");
                std::array<std::uint8_t, 19> cl_len{};
                for (unsigned i = 0; i < hclen; ++i)
                    cl_len[kClOrder[i]] = static_cast<std::uint8_t>(br.bits(3));
                if (!build(cl, cl_len, false) || cl.empty)
                    return corrupt("invalid code-length code");
                std::array<std::uint8_t, kLitLenSymbols + kDistSymbols> lens{};
                for (unsigned i = 0; i < hlit + hdist;) {
                    const int sym = decode_symbol(br, cl);
                    if (sym < 0)
                        return corrupt("invalid code-length symbol");
                    if (sym < 16) {
                        lens[i++] = static_cast<std::uint8_t>(sym);
                        continue;
                    }
                    std::uint8_t value = 0;
                    unsigned rep = 0;
                    if (sym == 16) {
                        if (i == 0)
                            return corrupt("repeat with no previous length");
                        value = lens[i - 1];
                        rep = 3 + br.bits(2);
                    } else if (sym == 17) {
                        rep = 3 + br.bits(3);
                    } else {
                        rep = 11 + br.bits(7);
                    }
                    if (rep > hlit + hdist - i)
                        return corrupt("code lengths overrun the table");
                    std::fill_n(lens.begin() + i, rep, value);
                    i += rep;
                }
                if (br.past_end())
                    return corrupt("truncated stream");
                if (lens[256] == 0)
                    return corrupt("no end-of-block code");
                if (!build(dyn_lit, std::span(lens).first(hlit)))
                    return corrupt("invalid literal/length code");
                if (!build(dyn_dist, std::span(lens).subspan(hlit, hdist)))
                    return corrupt("invalid distance code");
                lit = &dyn_lit;
                dist = &dyn_dist;
            }
            for (;;) {
                int sym = decode_symbol(br, *lit);
                if (sym < 0)
                    return corrupt("invalid literal/length code");
                if (sym < 256) {
                    if (op == out.size())
                        return corrupt("stream larger than the recorded size");
                    out[op++] = static_cast<std::uint8_t>(sym);
                    continue;
                }
                if (sym == 256)
                    break;
                sym -= 257;
                if (sym >= 29)
                    return corrupt("invalid length symbol");
                const std::size_t len = kLenBase[static_cast<std::size_t>(sym)] +
                                        br.bits(kLenExtra[static_cast<std::size_t>(sym)]);
                const int ds = decode_symbol(br, *dist);
                if (ds < 0)
                    return corrupt("invalid distance code");
                const std::size_t d = kDistBase[static_cast<std::size_t>(ds)] +
                                      br.bits(kDistExtra[static_cast<std::size_t>(ds)]);
                if (d > op)
                    return corrupt("distance before the start of the block");
                if (len > out.size() - op)
                    return corrupt("stream larger than the recorded size");
                std::uint8_t* dst = out.data() + op;
                const std::uint8_t* src = dst - d;
                if (d >= len) {
                    std::memcpy(dst, src, len);
                } else {
                    for (std::size_t k = 0; k < len; ++k)
                        dst[k] = src[k];
                }
                op += len;
                if (br.past_end())
                    return corrupt("truncated stream");
            }
        } else {
            return corrupt("invalid block type");
        }
        if (br.past_end())
            return corrupt("truncated stream");
    }
    if (op != out.size())
        return corrupt("stream smaller than the recorded size");
    if ((br.consumed_bits() + 7) / 8 != in.size())
        return corrupt("trailing data after the stream");
    return {};
}

// ---- Encoder -----------------------------------------------------------------

struct LevelConfig {
    std::uint32_t good, lazy, nice, chain;
    bool lazy_matching;
};
// zlib's configuration_table (good_length, max_lazy, nice_length, max_chain).
constexpr std::array<LevelConfig, 10> kLevels = {{
    {0, 0, 0, 0, false},
    {4, 4, 8, 4, false},
    {4, 5, 16, 8, false},
    {4, 6, 32, 32, false},
    {4, 4, 16, 16, true},
    {8, 16, 32, 32, true},
    {8, 16, 128, 128, true},
    {8, 32, 128, 256, true},
    {32, 128, 258, 1024, true},
    {32, 258, 258, 4096, true},
}};

constexpr std::uint32_t kNil = std::numeric_limits<std::uint32_t>::max();
constexpr unsigned kHashBits = 16;
constexpr std::uint32_t kTooFar = 4096; // zlib drops length-3 matches farther than this

class BitWriter {
public:
    explicit BitWriter(Bytes& out) : out_(out) {}
    void put(std::uint32_t v, unsigned n) {
        acc_ |= std::uint64_t{v} << count_;
        count_ += n;
        while (count_ >= 8) {
            out_.push_back(static_cast<std::uint8_t>(acc_));
            acc_ >>= 8;
            count_ -= 8;
        }
    }
    void align() {
        if (count_ % 8)
            put(0, 8 - count_ % 8);
    }
    unsigned pending() const { return count_; }

private:
    Bytes& out_;
    std::uint64_t acc_ = 0;
    unsigned count_ = 0;
};

struct Symbol {
    std::uint32_t value; // literal byte, or match length
    std::uint32_t dist;  // 0 for a literal
};

unsigned length_code(std::uint32_t len) { // index into kLenBase
    if (len > 258)
        return 28;
    static const std::array<std::uint8_t, 259> table = [] {
        std::array<std::uint8_t, 259> t{};
        for (unsigned c = 0; c < 28; ++c)
            for (std::uint32_t l = kLenBase[c]; l < kLenBase[c] + (1u << kLenExtra[c]) && l <= 258; ++l)
                t[l] = static_cast<std::uint8_t>(c);
        return t;
    }();
    return table[len];
}

unsigned dist_code(std::uint32_t d) {
    return static_cast<unsigned>(std::upper_bound(kDistBase.begin(), kDistBase.end(), d) - kDistBase.begin() -
                                 1);
}

// Huffman code lengths limited to `max_bits`, zlib's method: an unrestricted
// Huffman tree, depths clamped, and the Kraft excess removed by moving
// leaves down; the least frequent symbols get the longest codes. At least
// two symbols get codes (a single used symbol is paired with an unused one),
// so every code is complete.
std::vector<std::uint8_t> code_lengths(std::span<const std::uint32_t> freq, unsigned max_bits) {
    std::vector<std::uint8_t> lengths(freq.size(), 0);
    std::vector<std::pair<std::uint64_t, std::uint16_t>> leaves;
    for (std::size_t s = 0; s < freq.size(); ++s)
        if (freq[s])
            leaves.emplace_back(freq[s], static_cast<std::uint16_t>(s));
    for (std::size_t s = 0; leaves.size() < 2 && s < freq.size(); ++s)
        if (!freq[s])
            leaves.emplace_back(1, static_cast<std::uint16_t>(s));
    std::sort(leaves.begin(), leaves.end());
    const std::size_t m = leaves.size();
    std::vector<std::uint64_t> w(2 * m - 1);
    std::vector<std::size_t> parent(2 * m - 1, 0);
    for (std::size_t i = 0; i < m; ++i)
        w[i] = leaves[i].first;
    std::size_t li = 0, ni = m, next = m;
    auto take = [&] { return li < m && (ni >= next || w[li] <= w[ni]) ? li++ : ni++; };
    for (std::size_t k = 0; k + 1 < m; ++k) {
        const std::size_t a = take(), b = take();
        w[next] = w[a] + w[b];
        parent[a] = parent[b] = next;
        ++next;
    }
    std::vector<unsigned> depth(2 * m - 1, 0);
    for (std::size_t i = 2 * m - 1; i-- > 0;)
        if (i != 2 * m - 2)
            depth[i] = depth[parent[i]] + 1;
    std::array<std::uint32_t, kMaxBits + 1> bl_count{};
    for (std::size_t i = 0; i < m; ++i)
        ++bl_count[std::min(depth[i], max_bits)];
    std::uint64_t kraft = 0;
    for (unsigned b = 1; b <= max_bits; ++b)
        kraft += std::uint64_t{bl_count[b]} << (max_bits - b);
    for (std::uint64_t excess = kraft - (std::uint64_t{1} << max_bits); excess > 0; --excess) {
        unsigned bits = max_bits - 1;
        while (bits > 1 && bl_count[bits] == 0)
            --bits;
        if (bl_count[bits] == 0)
            throw std::logic_error("deflate64: Kraft excess with no splittable code length");
        --bl_count[bits];
        bl_count[bits + 1] += 2;
        --bl_count[max_bits];
    }
    std::size_t i = 0;
    for (unsigned bits = max_bits; bits >= 1; --bits)
        for (std::uint32_t k = 0; k < bl_count[bits]; ++k)
            lengths[leaves[i++].second] = static_cast<std::uint8_t>(bits);
    return lengths;
}

std::vector<std::uint16_t> canonical_codes(std::span<const std::uint8_t> lengths) {
    std::array<std::uint32_t, kMaxBits + 2> bl_count{}, next{};
    for (const auto l : lengths)
        ++bl_count[l];
    bl_count[0] = 0;
    std::uint32_t code = 0;
    for (unsigned b = 1; b <= kMaxBits; ++b) {
        code = (code + bl_count[b - 1]) << 1;
        next[b] = code;
    }
    std::vector<std::uint16_t> codes(lengths.size(), 0);
    for (std::size_t s = 0; s < lengths.size(); ++s)
        if (lengths[s])
            codes[s] = static_cast<std::uint16_t>(reverse_bits(next[lengths[s]]++, lengths[s]));
    return codes;
}

class Encoder {
public:
    Encoder(ByteSpan in, const LevelConfig& cfg, Bytes& out)
        : in_(in), cfg_(cfg), bw_(out), head_(std::size_t{1} << kHashBits, kNil), prev_(kWindow, kNil) {
        syms_.reserve(kBlockSymbols);
    }

    void run() {
        const std::size_t n = in_.size();
        std::size_t pos = 0;
        if (!cfg_.lazy_matching) {
            while (pos < n) {
                flush_if_full();
                std::uint32_t len = 0, dist = 0;
                find(pos, 0, len, dist);
                insert(pos);
                if (len >= kMinMatch) {
                    emit_match(len, dist);
                    for (std::size_t p = pos + 1; p < pos + len; ++p)
                        insert(p);
                    pos += len;
                } else {
                    emit_literal(in_[pos]);
                    ++pos;
                }
            }
        } else {
            bool have_prev = false;
            std::uint32_t prev_len = 0, prev_dist = 0;
            while (pos < n) {
                flush_if_full();
                std::uint32_t len = 0, dist = 0;
                if (!(have_prev && prev_len >= cfg_.lazy))
                    find(pos, have_prev ? prev_len : 0, len, dist);
                insert(pos);
                if (have_prev && prev_len >= kMinMatch && len <= prev_len) {
                    emit_match(prev_len, prev_dist);
                    const std::size_t end = pos - 1 + prev_len;
                    for (std::size_t p = pos + 1; p < end; ++p)
                        insert(p);
                    pos = end;
                    have_prev = false;
                    continue;
                }
                if (have_prev)
                    emit_literal(in_[pos - 1]);
                have_prev = true;
                prev_len = len;
                prev_dist = dist;
                ++pos;
            }
            if (have_prev)
                emit_literal(in_[pos - 1]);
        }
        flush(true);
        bw_.align();
    }

private:
    std::uint32_t hash(std::size_t p) const {
        const std::uint32_t v = (std::uint32_t{in_[p]} << 16) | (std::uint32_t{in_[p + 1]} << 8) | in_[p + 2];
        return (v * 2654435761u) >> (32 - kHashBits);
    }
    void insert(std::size_t p) {
        if (p + kMinMatch > in_.size())
            return;
        const std::uint32_t h = hash(p);
        prev_[p & (kWindow - 1)] = head_[h];
        head_[h] = static_cast<std::uint32_t>(p);
    }
    std::uint32_t match_length(std::size_t a, std::size_t b, std::uint32_t max_len) const {
        std::uint32_t len = 0;
        if constexpr (std::endian::native == std::endian::little) {
            while (len + 8 <= max_len) {
                std::uint64_t x = 0, y = 0;
                std::memcpy(&x, in_.data() + a + len, 8);
                std::memcpy(&y, in_.data() + b + len, 8);
                if (const std::uint64_t d = x ^ y)
                    return len + static_cast<std::uint32_t>(std::countr_zero(d) / 8);
                len += 8;
            }
        }
        while (len < max_len && in_[a + len] == in_[b + len])
            ++len;
        return len;
    }
    // Longest match at `pos` longer than `prev_len`, within the window.
    void find(std::size_t pos, std::uint32_t prev_len, std::uint32_t& best_len,
              std::uint32_t& best_dist) const {
        best_len = 0;
        best_dist = 0;
        if (pos + kMinMatch > in_.size())
            return;
        const std::uint32_t max_len =
            static_cast<std::uint32_t>(std::min<std::size_t>(kMaxMatch, in_.size() - pos));
        std::uint32_t best = std::max(prev_len, kMinMatch - 1);
        if (best >= max_len)
            return;
        std::uint32_t chain = prev_len >= cfg_.good ? cfg_.chain >> 2 : cfg_.chain;
        std::uint32_t cand = head_[hash(pos)];
        while (cand != kNil && chain-- > 0) {
            if (cand >= pos || pos - cand > kWindow)
                break;
            if (in_[cand + best] == in_[pos + best] && in_[cand] == in_[pos]) {
                const std::uint32_t len = match_length(cand, pos, max_len);
                if (len > best) {
                    best = len;
                    best_dist = static_cast<std::uint32_t>(pos - cand);
                    if (len >= cfg_.nice || len >= max_len)
                        break;
                }
            }
            const std::uint32_t nxt = prev_[cand & (kWindow - 1)];
            if (nxt == kNil || nxt >= cand)
                break;
            cand = nxt;
        }
        if (best_dist == 0 || (best == kMinMatch && best_dist > kTooFar))
            return;
        best_len = best;
    }

    void emit_literal(std::uint8_t b) {
        syms_.push_back({b, 0});
        ++emitted_;
    }
    void emit_match(std::uint32_t len, std::uint32_t dist) {
        syms_.push_back({len, dist});
        emitted_ += len;
    }
    void flush_if_full() {
        if (syms_.size() >= kBlockSymbols)
            flush(false);
    }

    void flush(bool final) {
        std::array<std::uint32_t, kLitLenSymbols> lf{};
        std::array<std::uint32_t, kDistSymbols> df{};
        for (const auto& s : syms_) {
            if (s.dist == 0) {
                ++lf[s.value];
            } else {
                ++lf[257 + length_code(s.value)];
                ++df[dist_code(s.dist)];
            }
        }
        lf[256] = 1;
        const auto ll = code_lengths(lf, kMaxBits);
        const auto dl = code_lengths(df, kMaxBits);

        // Dynamic header: the two tables trimmed and run-length coded.
        std::size_t hlit = kLitLenSymbols, hdist = kDistSymbols;
        while (hlit > 257 && ll[hlit - 1] == 0)
            --hlit;
        while (hdist > 1 && dl[hdist - 1] == 0)
            --hdist;
        std::vector<std::uint8_t> all(ll.begin(), ll.begin() + static_cast<std::ptrdiff_t>(hlit));
        all.insert(all.end(), dl.begin(), dl.begin() + static_cast<std::ptrdiff_t>(hdist));
        struct ClSym {
            std::uint8_t sym, extra;
        };
        std::vector<ClSym> rle;
        for (std::size_t i = 0; i < all.size();) {
            const std::uint8_t v = all[i];
            std::size_t run = 1;
            while (i + run < all.size() && all[i + run] == v)
                ++run;
            std::size_t left = run;
            if (v == 0) {
                while (left >= 11) {
                    const std::size_t r = std::min<std::size_t>(left, 138);
                    rle.push_back({18, static_cast<std::uint8_t>(r - 11)});
                    left -= r;
                }
                if (left >= 3) {
                    rle.push_back({17, static_cast<std::uint8_t>(left - 3)});
                    left = 0;
                }
            } else {
                rle.push_back({v, 0});
                --left;
                while (left >= 3) {
                    const std::size_t r = std::min<std::size_t>(left, 6);
                    rle.push_back({16, static_cast<std::uint8_t>(r - 3)});
                    left -= r;
                }
            }
            for (; left > 0; --left)
                rle.push_back({v, 0});
            i += run;
        }
        std::array<std::uint32_t, 19> cf{};
        for (const auto& r : rle)
            ++cf[r.sym];
        const auto cll = code_lengths(cf, kMaxClBits);
        std::size_t hclen = 19;
        while (hclen > 4 && cll[kClOrder[hclen - 1]] == 0)
            --hclen;

        auto extra_bits = [&](std::span<const std::uint8_t> lit, std::span<const std::uint8_t> dist) {
            std::uint64_t bits = 0;
            for (std::size_t s = 0; s < kLitLenSymbols; ++s) {
                bits += std::uint64_t{lf[s]} * lit[s];
                if (s > 256)
                    bits += std::uint64_t{lf[s]} * kLenExtra[s - 257];
            }
            for (std::size_t s = 0; s < kDistSymbols; ++s)
                bits += std::uint64_t{df[s]} * (dist[s] + kDistExtra[s]);
            return bits;
        };
        std::uint64_t dyn = 3 + 14 + 3 * hclen;
        for (const auto& r : rle)
            dyn += cll[r.sym] + (r.sym == 16 ? 2 : r.sym == 17 ? 3 : r.sym == 18 ? 7 : 0);
        dyn += extra_bits(ll, dl);
        const auto& fl = fixed_lengths();
        const std::uint64_t fix = 3 + extra_bits(std::span(fl.first), std::span(fl.second));
        const std::size_t raw = emitted_ - block_start_;
        std::uint64_t stored = 0;
        {
            unsigned pending = bw_.pending();
            std::size_t left = raw;
            do {
                const std::size_t chunk = std::min<std::size_t>(left, 65535);
                pending = (pending + 3) % 8;
                stored += 3 + (pending ? 8 - pending : 0) + 32 + 8 * std::uint64_t{chunk};
                pending = 0;
                left -= chunk;
            } while (left > 0);
        }

        if (stored < dyn && stored < fix) {
            std::size_t at = block_start_, left = raw;
            do {
                const std::size_t chunk = std::min<std::size_t>(left, 65535);
                left -= chunk;
                bw_.put(final && left == 0 ? 1 : 0, 1);
                bw_.put(0, 2);
                bw_.align();
                bw_.put(static_cast<std::uint32_t>(chunk), 16);
                bw_.put(static_cast<std::uint32_t>(~chunk & 0xFFFF), 16);
                for (std::size_t k = 0; k < chunk; ++k)
                    bw_.put(in_[at + k], 8);
                at += chunk;
            } while (left > 0);
        } else if (fix <= dyn) {
            bw_.put(final ? 1 : 0, 1);
            bw_.put(1, 2);
            write_symbols(fl.first, fl.second);
        } else {
            bw_.put(final ? 1 : 0, 1);
            bw_.put(2, 2);
            bw_.put(static_cast<std::uint32_t>(hlit - 257), 5);
            bw_.put(static_cast<std::uint32_t>(hdist - 1), 5);
            bw_.put(static_cast<std::uint32_t>(hclen - 4), 4);
            for (std::size_t i = 0; i < hclen; ++i)
                bw_.put(cll[kClOrder[i]], 3);
            const auto clc = canonical_codes(cll);
            for (const auto& r : rle) {
                bw_.put(clc[r.sym], cll[r.sym]);
                if (r.sym == 16)
                    bw_.put(r.extra, 2);
                else if (r.sym == 17)
                    bw_.put(r.extra, 3);
                else if (r.sym == 18)
                    bw_.put(r.extra, 7);
            }
            write_symbols(ll, dl);
        }
        syms_.clear();
        block_start_ = emitted_;
    }

    static const std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>>& fixed_lengths() {
        static const std::pair<std::vector<std::uint8_t>, std::vector<std::uint8_t>> f = [] {
            // All 288 symbols: the canonical 9-bit codes depend on the number
            // of 8-bit codes, including those of the invalid symbols 286-287.
            std::vector<std::uint8_t> lit(288);
            for (std::size_t s = 0; s < lit.size(); ++s)
                lit[s] = static_cast<std::uint8_t>(s < 144 ? 8 : s < 256 ? 9 : s < 280 ? 7 : 8);
            return std::pair{lit, std::vector<std::uint8_t>(kDistSymbols, 5)};
        }();
        return f;
    }

    // The fixed codes are the canonical codes of the fixed lengths (RFC 1951
    // 3.2.6).
    void write_symbols(std::span<const std::uint8_t> lit, std::span<const std::uint8_t> dl) {
        const auto lc = canonical_codes(lit);
        const auto dc = canonical_codes(dl);
        for (const auto& s : syms_) {
            if (s.dist == 0) {
                bw_.put(lc[s.value], lit[s.value]);
                continue;
            }
            const unsigned c = length_code(s.value);
            bw_.put(lc[257 + c], lit[257 + c]);
            if (kLenExtra[c])
                bw_.put(s.value - kLenBase[c], kLenExtra[c]);
            const unsigned d = dist_code(s.dist);
            bw_.put(dc[d], dl[d]);
            if (kDistExtra[d])
                bw_.put(s.dist - kDistBase[d], kDistExtra[d]);
        }
        bw_.put(lc[256], lit[256]);
    }

    ByteSpan in_;
    const LevelConfig& cfg_;
    BitWriter bw_;
    std::vector<std::uint32_t> head_, prev_;
    std::vector<Symbol> syms_;
    std::size_t emitted_ = 0, block_start_ = 0;
};

class Deflate64Codec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::deflate64,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "deflate64",
            .display_name = "Deflate64",
            .family = "LZ77 + Huffman (64 KiB window)",
            .library = "built-in",
            .library_version = "1",
            .license = "LicenseRef-Packer-First-Party",
            .tier = Tier::core,
            .params = kParams,
            .speed_note = "encode: tens of MB/s at level 6, slower at 8-9; decode: hundreds of MB/s",
            .memory_note = "encoder: 512 KiB of hash tables; decoder: the output block plus tables (~10 KiB)",
            .suitable_for =
                "compatibility with ZIP method 9 (Deflate64) readers; slightly smaller than DEFLATE",
            .decoder_note =
                "raw Deflate64 (PKWARE APPNOTE method 9); 7-Zip, zlib's infback9, and .NET read it",
            .stable_public_format = true,
            .max_input = std::numeric_limits<std::uint32_t>::max() - 1,
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::invalid_argument, "deflate64: dictionaries are not supported");
        if (in.size() > info().max_input)
            return make_error(ErrorCode::limit_exceeded, "deflate64: block too large");
        const auto level = static_cast<std::size_t>(std::clamp<std::int64_t>(p[0], 1, 9));
        try {
            Bytes out;
            out.reserve(in.size() / 2 + 64);
            Encoder(in, kLevels[level], out).run();
            return out;
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, "deflate64: out of memory");
        } catch (const std::logic_error& e) {
            return make_error(ErrorCode::internal, e.what());
        }
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues&,
                  const BlockContext& ctx) const override {
        if (!ctx.dependencies.empty())
            return make_error(ErrorCode::corrupt, "deflate64: unexpected dictionary reference");
        return inflate64(in, out);
    }

    std::uint64_t decode_memory(const ParamValues&, std::uint64_t raw_size) const override {
        return raw_size + (16u << 10);
    }
};

} // namespace

const BlockMethod& deflate64() {
    static const Deflate64Codec c;
    return c;
}

} // namespace packer::codecs
