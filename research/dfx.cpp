// dfx: rebuilds a DEFLATE stream of any encoder from its inflated data and a list of corrections.
// A model of zlib's search (hash chains, lazy matching; RFC 1951 and zlib's documented tuning table) predicts
// each token; only what the encoder did differently is written, with adaptive binary arithmetic coding.
//   dfx t <raw deflate>...            for each: body, inflated, corrections, which model, round trip
//   dfx x <file> <out data> <out fix> [skip <n>]   writes inflated data and corrections
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>
using u8 = std::uint8_t; using u16 = std::uint16_t; using u32 = std::uint32_t; using u64 = std::uint64_t; using i32 = std::int32_t;
using Bytes = std::vector<u8>;

static const u16 kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const u8 kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const u16 kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const u8 kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
static const u8 kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
struct CodeTables { u8 len[259], near[257], far[257];
    CodeTables() { for (int l = 3; l < 259; ++l) { int c = 28; while (kLenBase[c] > l) --c; len[l] = static_cast<u8>(c); } len[0] = len[1] = len[2] = 0; auto d = [](int v) { int c = 29; while (kDistBase[c] > v) --c; return static_cast<u8>(c); }; for (int i = 1; i < 257; ++i) near[i] = d(i); near[0] = 0; for (int i = 0; i < 256; ++i) far[i] = d((i << 7) + 1); far[256] = 29; } };
static const CodeTables kCodes;
static int len_code(int l) { return kCodes.len[l]; }
static int dist_code(int d) { return d <= 256 ? kCodes.near[d] : kCodes.far[(d - 1) >> 7]; }

struct BitIn { const u8* p; std::size_t n, at = 0; u64 v = 0; int k = 0; bool bad = false;
    u32 get(int c) { while (k < c) { if (at < n) v |= u64{p[at++]} << k; else { bad = true; } k += 8; } const u32 r = static_cast<u32>(v & ((u64{1} << c) - 1)); v >>= c; k -= c; return r; }
    std::size_t bits() const { return at * 8 - static_cast<std::size_t>(k); } };
struct BitOut { Bytes b; u64 v = 0; int k = 0;
    void put(u32 x, int c) { v |= u64{x} << k; k += c; if (k >= 32) { const std::size_t n = b.size(); b.resize(n + 4); const u32 w = static_cast<u32>(v); std::memcpy(b.data() + n, &w, 4); v >>= 32; k -= 32; } }
    int part() const { return k & 7; }
    void flush() { while (k > 0) { b.push_back(static_cast<u8>(v)); v >>= 8; k -= 8; } } };
struct Huff { u16 count[16], sym[320];
    bool init(const u8* l, int n) { std::memset(count, 0, sizeof count); for (int i = 0; i < n; ++i) ++count[l[i]]; count[0] = 0; int left = 1; for (int i = 1; i < 16; ++i) { left = left * 2 - count[i]; if (left < 0) return false; } u16 o[16]; o[1] = 0; for (int i = 1; i < 15; ++i) o[i + 1] = static_cast<u16>(o[i] + count[i]); for (int i = 0; i < n; ++i) if (l[i]) sym[o[l[i]]++] = static_cast<u16>(i); return true; }
    int get(BitIn& in) const { int code = 0, first = 0, idx = 0; for (int i = 1; i < 16; ++i) { code |= static_cast<int>(in.get(1)); const int c = count[i]; if (code - c < first) return sym[idx + (code - first)]; idx += c; first = (first + c) << 1; code <<= 1; if (in.bad) return -1; } return -1; } };
static void codes(const u8* l, int n, u16* out) { int cnt[16] = {}, nx[16] = {}; for (int i = 0; i < n; ++i) ++cnt[l[i]]; cnt[0] = 0; int c = 0; for (int i = 1; i < 16; ++i) { c = (c + cnt[i - 1]) << 1; nx[i] = c; } for (int i = 0; i < n; ++i) if (l[i]) { int v = nx[l[i]]++, r = 0; for (int b = 0; b < l[i]; ++b) { r = r << 1 | (v & 1); v >>= 1; } out[i] = static_cast<u16>(r); } }

struct Tok { u16 len, dist; }; // dist 0: a literal
struct Block { int type = 0, last = 0; u32 toks = 0, raw = 0; int hlit = 0, hdist = 0, hclen = 0; u8 lens[320] = {}; u8 cl[19] = {}; std::vector<u16> ops; int pad = 0; };
struct Parsed { std::vector<Block> blocks; std::vector<Tok> toks; Bytes data; std::size_t body = 0; int pad = 0; };

static void fixed_lens(u8* l) { for (int i = 0; i < 288; ++i) l[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8; for (int i = 0; i < 30; ++i) l[288 + i] = 5; }
static std::optional<Parsed> parse(const u8* p, std::size_t n, std::size_t max_out = std::size_t{1} << 31) {
    Parsed r; BitIn in{p, n};
    for (;;) {
        Block b; b.last = static_cast<int>(in.get(1)); b.type = static_cast<int>(in.get(2));
        if (in.bad || b.type == 3) return std::nullopt;
        if (b.type == 0) {
            b.pad = static_cast<int>(in.get(in.k & 7)); const u32 len = in.get(16), nl = in.get(16); if (in.bad || (len ^ nl) != 0xFFFF) return std::nullopt;
            b.raw = len; for (u32 i = 0; i < len; ++i) r.data.push_back(static_cast<u8>(in.get(8))); if (in.bad) return std::nullopt;
        } else {
            Huff lit, dst;
            if (b.type == 1) { fixed_lens(b.lens); lit.init(b.lens, 288); dst.init(b.lens + 288, 30); }
            else {
                b.hlit = static_cast<int>(in.get(5)) + 257; b.hdist = static_cast<int>(in.get(5)) + 1; b.hclen = static_cast<int>(in.get(4)) + 4;
                if (b.hlit > 286 || b.hdist > 30) return std::nullopt;
                for (int i = 0; i < b.hclen; ++i) b.cl[kOrder[i]] = static_cast<u8>(in.get(3));
                Huff h; if (!h.init(b.cl, 19)) return std::nullopt;
                int i = 0; u8 t[320] = {};
                while (i < b.hlit + b.hdist) {
                    const int s = h.get(in); if (s < 0 || in.bad) return std::nullopt;
                    if (s < 16) { t[i++] = static_cast<u8>(s); b.ops.push_back(static_cast<u16>(s)); continue; }
                    const int prev = s == 16 ? (i ? t[i - 1] : -1) : 0; if (prev < 0) return std::nullopt;
                    const int ex = static_cast<int>(in.get(s == 16 ? 2 : s == 17 ? 3 : 7)), rep = (s == 18 ? 11 : 3) + ex; b.ops.push_back(static_cast<u16>(s | ex << 5));
                    if (i + rep > b.hlit + b.hdist) return std::nullopt;
                    for (int k = 0; k < rep; ++k) t[i++] = static_cast<u8>(prev);
                }
                std::memcpy(b.lens, t, static_cast<std::size_t>(b.hlit)); std::memcpy(b.lens + 288, t + b.hlit, static_cast<std::size_t>(b.hdist));
                if (!lit.init(b.lens, 288) || !dst.init(b.lens + 288, 30)) return std::nullopt;
            }
            for (;;) {
                const int s = lit.get(in); if (s < 0 || in.bad || r.data.size() > max_out) return std::nullopt;
                if (s < 256) { r.data.push_back(static_cast<u8>(s)); r.toks.push_back({1, 0}); ++b.toks; continue; }
                if (s == 256) break;
                if (s > 285) return std::nullopt;
                int len = kLenBase[s - 257] + static_cast<int>(in.get(kLenExtra[s - 257])); 
                if (s == 284 && len == 258) return std::nullopt; // 258 written the long way: not handled
                const int d = dst.get(in); if (d < 0 || d > 29) return std::nullopt;
                const u32 dist = kDistBase[d] + in.get(kDistExtra[d]); if (in.bad || dist > r.data.size()) return std::nullopt;
                r.toks.push_back({static_cast<u16>(len), static_cast<u16>(dist == 32768 ? 32768 : dist)}); ++b.toks;
                for (std::size_t at = r.data.size() - dist; len; --len) r.data.push_back(r.data[at++]);
            }
        }
        r.blocks.push_back(b);
        if (b.last) break;
    }
    r.body = (in.bits() + 7) / 8; r.pad = static_cast<int>(in.k & 7 ? in.v & ((1u << (in.k & 7)) - 1) : 0);
    return r;
}

// ---- arithmetic coder ----
struct Bit { u16 p = 2048; void up(int y) { if (y) p = static_cast<u16>(p + ((4095 - p) >> 4)); else p = static_cast<u16>(p - (p >> 4)); } };
struct Coder {
    bool enc; Bytes out; const Bytes* in = nullptr; std::size_t at = 0; u32 lo = 0, hi = ~0u, x = 0;
    explicit Coder() : enc(true) {}
    explicit Coder(const Bytes& b) : enc(false), in(&b) { for (int i = 0; i < 4; ++i) x = x << 8 | next(); }
    u8 next() { return at < in->size() ? (*in)[at++] : u8{0}; }
    int bit(Bit& m, int y) {
        const u32 mid = lo + static_cast<u32>((u64{hi - lo} * std::clamp<u32>(m.p, 16, 4080)) >> 12);
        if (!enc) y = x <= mid;
        if (y) hi = mid; else lo = mid + 1;
        while (((lo ^ hi) >> 24) == 0) { if (enc) out.push_back(static_cast<u8>(hi >> 24)); else x = x << 8 | next(); lo <<= 8; hi = hi << 8 | 255; }
        m.up(y); return y;
    }
    u32 tree(Bit* m, int bits, u32 v) { u32 c = 1; for (int i = bits - 1; i >= 0; --i) c = c << 1 | static_cast<u32>(bit(m[c], static_cast<int>(v >> i & 1))); return c - (1u << bits); }
    u32 gamma(Bit* m, u32 v) { ++v; int n = 0; if (enc) while (v >> (n + 1)) ++n; int k = 0; while (bit(m[k], enc ? k < n : 0)) ++k; u32 r = 1; for (int i = k - 1; i >= 0; --i) r = r << 1 | static_cast<u32>(bit(m[32 + k * 2 + (i == k - 1)], static_cast<int>(v >> i & 1))); return r - 1; }
    void finish() { for (int i = 0; i < 4; ++i) { out.push_back(static_cast<u8>(hi >> 24)); hi <<= 8; } while (!out.empty() && out.back() == 0) out.pop_back(); }
};

// ---- the search model ----
struct Params { int good, lazy, nice, chain; bool slow; int hash; bool too_far; int maxd; };
static const Params kParams[] = {
    {4, 4, 8, 4, false, 15, false, 32506}, {4, 5, 16, 8, false, 15, false, 32506}, {4, 6, 32, 32, false, 15, false, 32506},
    {4, 4, 16, 16, true, 15, true, 32506}, {8, 16, 32, 32, true, 15, true, 32506}, {8, 16, 128, 128, true, 15, true, 32506},
    {8, 32, 128, 256, true, 15, true, 32506}, {32, 128, 258, 1024, true, 15, true, 32506}, {32, 258, 258, 4096, true, 15, true, 32506},
    {258, 258, 258, 4096, true, 24, false, 32768}, {258, 0, 258, 4096, true, 24, false, 32768}, {258, 16, 258, 64, true, 24, false, 32768}, {258, 0, 258, 16, true, 24, false, 32768}, {258, 0, 258, 1, true, 24, false, 32768}, {258, 258, 258, 1, true, 24, false, 32768}, {258, 0, 32, 4, true, 24, false, 32768},
    {4, 4, 8, 4, false, 16, false, 32506}, {4, 5, 16, 8, false, 16, false, 32506}, {4, 6, 32, 32, false, 16, false, 32506}, {4, 4, 16, 16, true, 16, true, 32506}, {8, 16, 32, 32, true, 16, true, 32506}, {8, 16, 128, 128, true, 16, true, 32506}, {8, 32, 128, 256, true, 16, true, 32506}, {32, 128, 258, 1024, true, 16, true, 32506}, {32, 258, 258, 4096, true, 16, true, 32506}};
constexpr int kNumParams = static_cast<int>(sizeof kParams / sizeof kParams[0]);
class Search {
public:
    Search(const u8* d, u32 n, const Params& p) : d_(d), n_(n), p_(p), head_(p.hash == 24 ? 1u << 16 : 1u << p.hash, -1), prev_(std::min<u32>(n, 32768)) {}
    void insert_to(u32 q) { for (; ins_ < q; ++ins_) if (ins_ + 3 <= n_) { i32& h = head_[hash(ins_)]; prev_[ins_ & 32767] = h; h = static_cast<i32>(ins_); } }
    void skip_to(u32 q) { ins_ = std::max(ins_, q); }
    // the best match at q longer than `base`
    Tok find(u32 q, int base, bool shorter) {
        insert_to(q);
        if (q + 3 > n_) return {0, 0};
        int left = shorter ? p_.chain >> 2 : p_.chain; const int look = static_cast<int>(std::min<u32>(258, n_ - q)), nice = std::min(p_.nice, look);
        int best = base; u32 bd = 0;
        const u8* const s = d_ + q; const i32 low = q > static_cast<u32>(p_.maxd) ? static_cast<i32>(q - static_cast<u32>(p_.maxd)) : 0;
        for (i32 c = head_[hash(q)]; c >= low; c = prev_[static_cast<std::size_t>(c) & 32767]) {
            if (left-- <= 0) break;
            const u8* const m = d_ + c;
            if (best < look && m[best] == s[best] && m[best - 1] == s[best - 1] && m[0] == s[0] && m[1] == s[1]) { const int l = same(m, s, look); if (l > best && l >= 3) { best = l; bd = q - static_cast<u32>(c); if (l >= nice) break; } }
        }
        if (!bd) return {0, 0};
        if (p_.too_far && best == 3 && bd > 4096) return {0, 0};
        return {static_cast<u16>(best), static_cast<u16>(bd)};
    }
    // which of the earlier places that match over `len` bytes lies `dist` back
    std::optional<u32> hops(u32 q, int len, u32 dist) { insert_to(q); u32 k = 0; int left = 1 << 15; for (i32 c = head_[hash(q)]; c >= 0 && left--; c = prev_[static_cast<std::size_t>(c) & 32767]) { const u32 d = q - static_cast<u32>(c); if (d > 32768 || d > dist) break; if (d == dist) return k; if (std::memcmp(d_ + c, d_ + q, static_cast<std::size_t>(len)) == 0) ++k; } return std::nullopt; }
    u32 dist_of(u32 q, int len, u32 k) { insert_to(q); for (i32 c = head_[hash(q)]; c >= 0; c = prev_[static_cast<std::size_t>(c) & 32767]) { if (q - static_cast<u32>(c) > 32768) return 0; if (std::memcmp(d_ + c, d_ + q, static_cast<std::size_t>(len)) == 0 && k-- == 0) return q - static_cast<u32>(c); } return 0; }
private:
    static int same(const u8* a, const u8* b, int most) { int l = 0; while (l + 8 <= most) { u64 x, y; std::memcpy(&x, a + l, 8); std::memcpy(&y, b + l, 8); if (x ^= y) return l + (std::countr_zero(x) >> 3); l += 8; } while (l < most && a[l] == b[l]) ++l; return l; }
    u32 hash(u32 q) const { const u32 a = d_[q], b = d_[q + 1], c = d_[q + 2]; return p_.hash == 24 ? (a | b << 8 | c << 16) * 0x9E3779B1u >> 16 : p_.hash == 16 ? ((a << 12) ^ (b << 6) ^ c) & 0xFFFF: ((a << 10) ^ (b << 5) ^ c) & 0x7FFF; }
    const u8* d_; u32 n_; const Params& p_; std::vector<i32> head_, prev_; u32 ins_ = 0;
};

// zlib's code lengths for a set of counts (the algorithm of its trees.c, restated)
static int zlib_lens(const u32* f, int elems, int max_len, u8* out) {
    int heap[2 * 286 + 1], hn = 0, hmax = 573, maxc = -1; std::vector<u32> fr(static_cast<std::size_t>(2 * elems + 2)); std::vector<int> dad(fr.size()), dep(fr.size()), len(fr.size());
    for (int i = 0; i < elems; ++i) { fr[static_cast<std::size_t>(i)] = f[i]; if (f[i]) heap[++hn] = maxc = i; }
    while (hn < 2) { const int nd = heap[++hn] = maxc < 2 ? ++maxc : 0; fr[static_cast<std::size_t>(nd)] = 1; }
    auto less = [&](int a, int b) { return fr[static_cast<std::size_t>(a)] < fr[static_cast<std::size_t>(b)] || (fr[static_cast<std::size_t>(a)] == fr[static_cast<std::size_t>(b)] && dep[static_cast<std::size_t>(a)] <= dep[static_cast<std::size_t>(b)]); };
    auto down = [&](int k) { const int v = heap[k]; int j = k * 2; while (j <= hn) { if (j < hn && less(heap[j + 1], heap[j])) ++j; if (less(v, heap[j])) break; heap[k] = heap[j]; k = j; j *= 2; } heap[k] = v; };
    for (int i = hn / 2; i >= 1; --i) down(i);
    int node = elems;
    do { const int n = heap[1]; heap[1] = heap[hn--]; down(1); const int m = heap[1]; heap[--hmax] = n; heap[--hmax] = m; fr[static_cast<std::size_t>(node)] = fr[static_cast<std::size_t>(n)] + fr[static_cast<std::size_t>(m)]; dep[static_cast<std::size_t>(node)] = std::max(dep[static_cast<std::size_t>(n)], dep[static_cast<std::size_t>(m)]) + 1; dad[static_cast<std::size_t>(n)] = dad[static_cast<std::size_t>(m)] = node; heap[1] = node++; down(1); } while (hn >= 2);
    heap[--hmax] = heap[1];
    int cnt[17] = {}, over = 0; len[static_cast<std::size_t>(heap[hmax])] = 0; int h = hmax + 1;
    for (; h < 573; ++h) { const int n = heap[h]; int b = len[static_cast<std::size_t>(dad[static_cast<std::size_t>(n)])] + 1; if (b > max_len) { b = max_len; ++over; } len[static_cast<std::size_t>(n)] = b; if (n < elems && n <= maxc) ++cnt[b]; }
    if (over > 0) { do { int b = max_len - 1; while (!cnt[b]) --b; --cnt[b]; cnt[b + 1] += 2; --cnt[max_len]; over -= 2; } while (over > 0); h = 573; for (int b = max_len; b; --b) for (int n = cnt[b]; n;) { const int m = heap[--h]; if (m >= elems || m > maxc) continue; len[static_cast<std::size_t>(m)] = b; --n; } }
    for (int i = 0; i < elems; ++i) out[i] = i <= maxc && fr[static_cast<std::size_t>(i)] ? static_cast<u8>(len[static_cast<std::size_t>(i)]) : u8{0};
    return maxc;
}
// the run-length operations zlib writes for code lengths
static std::vector<u16> zlib_ops(const u8* lit, int nl, const u8* dst, int nd) {
    std::vector<u16> r;
    for (int part = 0; part < 2; ++part) {
        const u8* l = part ? dst : lit; const int n = part ? nd : nl; int prev = -1, next = l[0], c = 0, mx = next ? 7 : 138, mn = next ? 4 : 3;
        for (int i = 0; i < n; ++i) {
            const int cur = next; next = i + 1 < n ? l[i + 1] : 255;
            if (++c < mx && cur == next) continue;
            if (c < mn) for (int k = 0; k < c; ++k) r.push_back(static_cast<u16>(cur));
            else if (cur) { if (cur != prev) { r.push_back(static_cast<u16>(cur)); --c; } r.push_back(static_cast<u16>(16 | (c - 3) << 5)); }
            else if (c <= 10) r.push_back(static_cast<u16>(17 | (c - 3) << 5)); else r.push_back(static_cast<u16>(18 | (c - 11) << 5));
            c = 0; prev = cur; if (!next) { mx = 138; mn = 3; } else if (cur == next) { mx = 6; mn = 3; } else { mx = 7; mn = 4; }
        }
    }
    return r;
}

struct Models { Bit same[64], kind[16], lit[4], up[2][1], dist[64], ln[256], esc[2], dlt[80], cnt[80], hdr[8], ld[16][16], op[32], ox[128], cl[16][8], misc[8], b8[256], samelen[4], lz[4][64]; };

// Runs the model over all tokens; encodes `src` or fills `r`. Stops after `limit` tokens when only estimating.
static bool run_tokens(Coder& c, Models& m, const u8* d, u32 n, const Params& pr, std::vector<Tok>& toks, u32 count, const std::vector<std::pair<u32, u32>>& stored) {
    Search s(d, n, pr); u32 q = 0; int base = 2; u32 h = 0; std::size_t st = 0;
    for (u32 i = 0; i < count; ++i) {
        while (st < stored.size() && stored[st].first == i) { q += stored[st].second; base = 2; ++st; }
        Tok t = s.find(q, base, base >= pr.good), want = c.enc ? toks[i] : Tok{};
        int len0 = t.len; bool lazy = false; Tok other{1, 0};
        if (t.len >= 3 && pr.slow && t.len < pr.lazy && q + 1 < n) { const Tok t1 = s.find(q + 1, t.len, t.len >= pr.good); if (t1.len > t.len) { lazy = true; other = t; t = {1, 0}; } }
        if (t.len < 3) t = {1, 0};
        const u32 lb = t.len == 1 ? (lazy ? 1 : 0) : t.len < 4 ? 2 : t.len < 6 ? 3 : t.len < 10 ? 4 : t.len < 32 ? 5 : t.len < 258 ? 6 : 7;
        const int ok = c.bit(m.same[(h & 7) * 8 + lb], want.len == t.len && want.dist == t.dist);
        h = h << 1 | static_cast<u32>(ok);
        Tok got = t;
        if (!ok) {
            const bool pl = t.len == 1;
            bool lit = false;
            if (!pl) lit = c.bit(m.kind[lb], want.len == 1);
            if (lit) got = {1, 0};
            else {
                const Tok ref = pl ? other : t; // the match that was at hand
                bool sl = false; if (ref.len >= 3) sl = c.bit(m.samelen[pl], want.len == ref.len);
                if (sl) got.len = ref.len;
                else if (ref.len >= 3 && c.bit(m.samelen[2 + pl], want.len < ref.len)) got.len = static_cast<u16>(ref.len - 1 - static_cast<int>(c.gamma(m.lz[pl], static_cast<u32>(ref.len - 1 - want.len))));
                else got.len = static_cast<u16>(3 + c.tree(m.ln, 8, static_cast<u32>(want.len - 3)));
                std::optional<u32> k; if (c.enc) k = s.hops(q, want.len, want.dist);
                if (c.bit(m.esc[0], c.enc ? !k.has_value() : 0)) { u32 v = 0; for (int b = 15; b >= 0; --b) { Bit half; v = v << 1 | static_cast<u32>(c.bit(half, want.dist >> b & 1)); } got.dist = static_cast<u16>(v); }
                else { const u32 kk = c.gamma(sl ? m.dist : m.dlt, k.value_or(0)); got.dist = c.enc ? want.dist : static_cast<u16>(s.dist_of(q, got.len, kk)); }
                if (!got.dist) return false;
            }
        }
        if (!c.enc) { toks.push_back(got); }
        if (got.len == 1 && !got.dist) { base = len0 >= 3 ? len0 : 2; ++q; }
        else { base = 2; if (!pr.slow && got.len > pr.lazy) { s.insert_to(q + 1); s.skip_to(q + got.len); } q += got.len; }
        if (q > n) return false;
    }
    return true;
}
static void code_header(Coder& c, Models& m, Block& b, const u32* fl, const u32* fd) {
    u8 pl[320] = {}, pd[32] = {}; const int ml = zlib_lens(fl, 286, 15, pl), md = zlib_lens(fd, 30, 15, pd);
    if (c.enc) { }
    const int same = c.bit(m.hdr[0], c.enc && b.hlit == ml + 1 && b.hdist == md + 1 && !std::memcmp(pl, b.lens, 286) && !std::memcmp(pd, b.lens + 288, 30));
    if (same) { std::memcpy(b.lens, pl, 286); std::memcpy(b.lens + 288, pd, 30); b.hlit = ml + 1; b.hdist = md + 1; }
    else {
        b.hlit = static_cast<int>(c.tree(m.b8, 5, static_cast<u32>(b.hlit - 257))) + 257; b.hdist = static_cast<int>(c.tree(m.b8 + 32, 5, static_cast<u32>(b.hdist - 1))) + 1;
        for (int i = 0; i < b.hlit + b.hdist; ++i) { const bool dd = i >= b.hlit; u8& l = dd ? b.lens[288 + i - b.hlit] : b.lens[i]; const int g = dd ? pd[i - b.hlit] : pl[i]; l = static_cast<u8>(c.tree(m.ld[g], 4, l)); }
    }
    const auto ops = zlib_ops(b.lens, b.hlit, b.lens + 288, b.hdist);
    if (c.bit(m.hdr[1], c.enc && ops == b.ops)) b.ops = ops;
    else { int at = 0; std::size_t i = 0; std::vector<u16> o; while (at < b.hlit + b.hdist) { const u32 v = c.enc ? b.ops[i] : 0; const u32 s = c.tree(m.op, 5, v & 31), x = s < 16 ? 0 : c.tree(m.ox, 7, v >> 5); o.push_back(static_cast<u16>(s | x << 5)); at += s < 16 ? 1 : static_cast<int>((s == 18 ? 11 : 3) + x); ++i; } b.ops = o; }
    u32 fc[19] = {}; for (const u16 o : b.ops) ++fc[o & 31];
    u8 pc[19] = {}; zlib_lens(fc, 19, 7, pc); int hc = 19; while (hc > 4 && !pc[kOrder[hc - 1]]) --hc;
    if (c.bit(m.hdr[2], c.enc && hc == b.hclen && !std::memcmp(pc, b.cl, 19))) { std::memcpy(b.cl, pc, 19); b.hclen = hc; }
    else { b.hclen = static_cast<int>(c.tree(m.b8 + 64, 4, static_cast<u32>(b.hclen - 4))) + 4; for (int i = 0; i < b.hclen; ++i) b.cl[kOrder[i]] = static_cast<u8>(c.tree(m.cl[pc[kOrder[i]]], 3, b.cl[kOrder[i]])); }
}
static Bytes write(const Parsed& r) {
    BitOut o; o.b.reserve(r.data.size() / 3 + 64); std::size_t t = 0, at = 0;
    for (const auto& b : r.blocks) {
        o.put(static_cast<u32>(b.last), 1); o.put(static_cast<u32>(b.type), 2);
        if (!b.type) { if (o.part()) o.put(static_cast<u32>(b.pad), 8 - o.part()); o.put(b.raw, 16); o.put(b.raw ^ 0xFFFF, 16); for (u32 i = 0; i < b.raw; ++i) o.put(r.data[at++], 8); continue; }
        u8 l[320]; std::memcpy(l, b.lens, 320); u16 lc[288] = {}, dc[30] = {};
        if (b.type == 1) fixed_lens(l);
        else { u16 cc[19] = {}; codes(b.cl, 19, cc); o.put(static_cast<u32>(b.hlit - 257), 5); o.put(static_cast<u32>(b.hdist - 1), 5); o.put(static_cast<u32>(b.hclen - 4), 4); for (int i = 0; i < b.hclen; ++i) o.put(b.cl[kOrder[i]], 3); for (const u16 v : b.ops) { const int s = v & 31; o.put(cc[s], b.cl[s]); if (s > 15) o.put(v >> 5, s == 16 ? 2 : s == 17 ? 3 : 7); } }
        codes(l, 288, lc); codes(l + 288, 30, dc);
        for (u32 i = 0; i < b.toks; ++i, ++t) { const Tok k = r.toks[t]; if (!k.dist) { const u8 v = r.data[at]; o.put(lc[v], l[v]); } else { const int a = len_code(k.len), e = dist_code(k.dist); o.put(lc[257 + a], l[257 + a]); o.put(static_cast<u32>(k.len - kLenBase[a]), kLenExtra[a]); o.put(dc[e], l[288 + e]); o.put(static_cast<u32>(k.dist - kDistBase[e]), kDistExtra[e]); } at += k.len; }
        o.put(lc[256], l[256]);
    }
    if (o.part()) o.put(static_cast<u32>(r.pad), 8 - o.part());
    o.flush();
    return std::move(o.b);
}
static void counts(const Parsed& r, const Block& b, std::size_t t, std::size_t at, u32* fl, u32* fd) {
    for (u32 i = 0; i < b.toks; ++i) { const Tok k = r.toks[t + i]; if (!k.dist) ++fl[r.data[at]]; else { ++fl[257 + len_code(k.len)]; ++fd[dist_code(k.dist)]; } at += k.len; } fl[256] = 1; }
static bool code_all(Coder& c, Parsed& r, int param, u32 size) { // everything but the parameter byte
    static thread_local Models* mp = nullptr; delete mp; mp = new Models; Models& m = *mp;
    u32 nb = c.gamma(m.cnt, static_cast<u32>(r.blocks.size())); if (!c.enc) r.blocks.resize(nb);
    u32 last = 16383, total = 0; std::vector<std::pair<u32, u32>> stored;
    for (u32 i = 0; i < nb; ++i) { Block& b = r.blocks[i]; b.last = i + 1 == nb; b.type = static_cast<int>(c.tree(m.b8 + 96, 2, static_cast<u32>(b.type)));
        if (!b.type) { b.raw = c.gamma(m.cnt, b.raw); b.pad = static_cast<int>(c.tree(m.b8 + 100, 3, static_cast<u32>(b.pad))); stored.push_back({total, b.raw}); continue; }
        if (!c.bit(m.misc[0], b.toks == last)) { b.toks = c.gamma(m.cnt, b.toks); if (i + 1 < nb) last = b.toks; } else b.toks = last;
        total += b.toks; }
    r.pad = static_cast<int>(c.tree(m.b8 + 112, 7, static_cast<u32>(r.pad)) );
    if (!run_tokens(c, m, r.data.data(), size, kParams[param], r.toks, total, stored)) return false;
    std::size_t t = 0, at = 0;
    for (auto& b : r.blocks) { if (!b.type) { at += b.raw; continue; } u32 fl[288] = {}, fd[30] = {}; counts(r, b, t, at, fl, fd); if (b.type == 2) code_header(c, m, b, fl, fd); for (u32 i = 0; i < b.toks; ++i) at += r.toks[t + i].len; t += b.toks; }
    return true;
}
static int choose(const Parsed& r, bool show = false) { // a short look at every model, a longer one at those that did nearly as well as the best
    const bool cut = show; std::vector<int> left(static_cast<std::size_t>(kNumParams)); for (int i = 0; i < kNumParams; ++i) left[static_cast<std::size_t>(i)] = i;
    auto& toks = const_cast<std::vector<Tok>&>(r.toks); // read only while encoding
    int best = 0;
    for (const u32 most : {u32{1500}, u32{20000}}) {
        u32 lim = 0, total = 0; std::size_t q = 0; std::vector<std::pair<u32, u32>> stored;
        for (const auto& b : r.blocks) { if (b.type) total += b.toks; else if (total < most) { stored.push_back({total, b.raw}); q += b.raw; } }
        while (lim < r.toks.size() && lim < most) q += r.toks[lim++].len;
        std::vector<std::pair<std::size_t, int>> got;
        for (const int i : left) { Coder c; auto m = std::make_unique<Models>(); run_tokens(c, *m, r.data.data(), static_cast<u32>(std::min<std::size_t>(r.data.size(), q + 600)), kParams[i], toks, lim, stored); if (show) std::printf(" %d:%zu", i, c.out.size()); got.push_back({c.out.size(), i}); }
        std::sort(got.begin(), got.end()); best = got[0].second;
        if (r.toks.size() <= most) break;
        left.clear(); for (const auto& [n, i] : got) if (left.size() < 4 && n <= got[0].first + got[0].first / 5 + 8) left.push_back(i);
        if (left.size() == 1 && !cut) break;
    }
    return best;
}
static Bytes fix_of(Parsed& r, int& param) { param = choose(r); Coder c; if (!code_all(c, r, param, static_cast<u32>(r.data.size()))) return {}; c.finish(); Bytes o{static_cast<u8>(param)}; o.insert(o.end(), c.out.begin(), c.out.end()); return o; }
static Bytes rebuild(const Bytes& data, const Bytes& fix) { Parsed r; r.data = data; const Bytes rest(fix.begin() + 1, fix.end()); Coder c(rest); if (!code_all(c, r, fix[0], static_cast<u32>(data.size()))) return {}; return write(r); }
static Bytes read(const char* f) { Bytes v; if (std::FILE* p = std::fopen(f, "rb")) { std::fseek(p, 0, SEEK_END); v.resize(static_cast<std::size_t>(std::ftell(p))); std::rewind(p); if (std::fread(v.data(), 1, v.size(), p) != v.size()) v.clear(); std::fclose(p); } return v; }
#ifndef DFX_NO_MAIN
int main(int argc, char** argv) {
    std::size_t tb = 0, td = 0, tf = 0, bad = 0, n = 0; double es = 0, xs = 0; using C = std::chrono::steady_clock;
    for (int i = 2; i < argc; ++i) {
        const Bytes in = read(argv[i]); auto r = parse(in.data(), in.size());
        if (!r) { std::printf("%-28s not parsed (%zu)\n", argv[i], in.size()); ++bad; continue; }
        if (argv[1][0] == 'd') { std::printf("%s body %zu data %zu ", argv[i], r->body, r->data.size()); for (const auto& b : r->blocks) std::printf("[%d %s%u hl%d hd%d hc%d]", b.type, b.type ? "t" : "r", b.type ? b.toks : b.raw, b.hlit, b.hdist, b.hclen); std::printf("\n  "); choose(*r, true); std::printf("\n   "); std::size_t at = 0; for (std::size_t k = 0; k < r->toks.size() && k < 60; ++k) { const Tok t = r->toks[k]; if (t.dist) std::printf("<%u,%u>", t.len, t.dist); else std::printf("%c", r->data[at] < 32 || r->data[at] > 126 ? '.' : r->data[at]); at += t.len; } std::printf("\n"); continue; }
        const auto t0 = C::now(); int p = 0; const Bytes fix = fix_of(*r, p); const auto t1 = C::now(); const Bytes back = fix.empty() ? Bytes{} : rebuild(r->data, fix); const auto t2 = C::now();
        const bool ok = back.size() == r->body && std::equal(back.begin(), back.end(), in.begin());
        es += std::chrono::duration<double>(t1 - t0).count(); xs += std::chrono::duration<double>(t2 - t1).count();
        if (argv[1][1] != 'q' || !ok) std::printf("%-28s body %8zu data %9zu fix %7zu (%5.2f%%) blocks %4zu model %2d %s\n", argv[i], r->body, r->data.size(), fix.size(), 100.0 * static_cast<double>(fix.size()) / static_cast<double>(r->body), r->blocks.size(), p, ok ? "ok" : "NOT EQUAL");
        if (const char* dir = std::getenv("DFX_OUT")) { std::string b = argv[i]; b = b.substr(b.find_last_of('/') + 1); auto w = [&](const char* e, const Bytes& v) { if (std::FILE* f = std::fopen((std::string(dir) + e + b).c_str(), "wb")) { std::fwrite(v.data(), 1, v.size(), f); std::fclose(f); } }; w("/data/", r->data); w("/fix/", fix); }
        ++n; tb += r->body; td += r->data.size(); tf += fix.size(); bad += !ok;
    }
    std::printf("TOTAL %zu streams, body %zu, data %zu, corrections %zu (%.2f%%), failed %zu, forward %.2f s, inverse %.2f s\n", n, tb, td, tf, 100.0 * static_cast<double>(tf) / static_cast<double>(std::max<std::size_t>(tb, 1)), bad, es, xs);
    return bad != 0;
}
#endif
