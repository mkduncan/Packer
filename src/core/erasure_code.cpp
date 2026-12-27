#include "core/erasure_code.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#define PACKER_CLMUL_X86 1
#elif defined(__aarch64__) && defined(__ARM_FEATURE_AES)
#include <arm_neon.h>
#define PACKER_CLMUL_NEON 1
#endif

namespace packer::erasure {

constexpr std::array<Word, 32> kBasis = {
    0x0000000000000001, 0x19C9369F278ADC02, 0xA181E7D66F5FF794, 0x5DB84357CE785D08, 0xB973D466F5C9D0CA,
    0x521AC889831A075E, 0x033CE8BEDDC8A656, 0xB5846C4E07B91010, 0x4087B8CBB37A32EC, 0x00D0D3888C0AE17C,
    0xAFD5AC70237F2222, 0xE3F5AF99CC3AAAF8, 0x5A1DB3B16A0B58B8, 0x09947C54FE7EE248, 0x0E8EAF0E0068F544,
    0xA2A113500B4B4F5A, 0xE96F9805D6CE0BB0, 0x53496F8B5C9EDD4C, 0xAD325CB6F4AC2A9E, 0x4A8DCF8BD7EDE826,
    0xA3E9C552B6434210, 0x5FA92AD9C9BC7ED0, 0xA389F910CD7734DE, 0xE916F3DFCA4609D8, 0xF89578714BD28F96,
    0x564DDA59237A3352, 0xAD33BC6CC75AED38, 0x57A3104FCD0E5F34, 0xB0F502E4CD60039A, 0xEB42E79F91F49F8C,
    0x54E5BF3774B3F850, 0xB66864E6EC14B4D2};

namespace {

// a * x
Word times_x(Word a) noexcept {
    return (a << 1) ^ ((a >> 63) * 0x1B);
}

enum class Step : std::uint8_t { values, coefficients };

struct Kernel {
    void (*transform)(Line* rows, unsigned log, std::uint64_t position, Step step) noexcept;
    void (*scale)(Line* rows, std::size_t count, Word factor) noexcept;
};

// kRuns[k] is the sum of the first k + 1 basis elements.
constexpr std::array<Word, 32> kRuns = [] {
    std::array<Word, 32> r = kBasis;
    for (std::size_t i = 1; i < r.size(); ++i)
        r[i] ^= r[i - 1];
    return r;
}();

// point(n << shift) + point((n + 1) << shift), for shift 1 and 2.
Word next_point(std::size_t n, unsigned shift) noexcept {
    return kRuns[static_cast<std::size_t>(std::countr_one(n)) + shift] ^ kRuns[shift - 1];
}

namespace tables {
#define PACKER_TARGET
using V = Word;
constexpr std::size_t kLanes = 1;
V load(const Word* p) noexcept {
    return *p;
}
void store(Word* p, V v) noexcept {
    *p = v;
}
V sum(V a, V b) noexcept {
    return a ^ b;
}
// The products of the factor with every value of each four bits.
class Factor {
public:
    explicit Factor(Word factor) noexcept {
        for (auto& t : products_) {
            for (std::size_t bit = 1; bit < 16; bit *= 2, factor = times_x(factor))
                for (std::size_t low = 0; low < bit; ++low)
                    t[bit + low] = t[low] ^ factor;
        }
    }
    [[nodiscard]] Word times(Word a) const noexcept {
        Word r = 0;
        for (const auto& t : products_) {
            r ^= t[a & 15];
            a >>= 4;
        }
        return r;
    }

private:
    std::array<std::array<Word, 16>, 16> products_{};
};
V product(V a, const Factor& f) noexcept {
    return f.times(a);
}
#include "core/erasure_kernel.inc"
#undef PACKER_TARGET
} // namespace tables

// A product has 128 bits. Those above the lower 64 stand for multiples of x^64,
// which is x^4 + x^3 + x + 1 = (x + 1)(x^3 + 1); its own bits above 63 fold back once more.

#if defined(PACKER_CLMUL_X86)
// For the upper four bits of a word: that word times (x^4 + x^3 + x + 1), above bit 63.
#define PACKER_FOLDS 0, 1, 3, 2, 6, 7, 5, 4, 13, 12, 14, 15, 11, 10, 8, 9
#if defined(__GNUC__) || defined(__clang__)
#define PACKER_TARGET_FOR(instructions) __attribute__((target(instructions)))
#else
#define PACKER_TARGET_FOR(instructions)
#endif

namespace narrow {
#define PACKER_TARGET PACKER_TARGET_FOR("pclmul,ssse3")
using V = __m128i;
constexpr std::size_t kLanes = 2;
PACKER_TARGET inline V load(const Word* p) noexcept {
    return _mm_load_si128(reinterpret_cast<const V*>(p));
}
PACKER_TARGET inline void store(Word* p, V v) noexcept {
    _mm_store_si128(reinterpret_cast<V*>(p), v);
}
PACKER_TARGET inline V sum(V a, V b) noexcept {
    return _mm_xor_si128(a, b);
}
struct Factor {
    PACKER_TARGET explicit Factor(Word w) noexcept : v(_mm_set1_epi64x(static_cast<long long>(w))) {}
    V v;
};
PACKER_TARGET inline V product(V a, const Factor& f) noexcept {
    const V p = _mm_clmulepi64_si128(a, f.v, 0x00), q = _mm_clmulepi64_si128(a, f.v, 0x11);
    V high = _mm_unpackhi_epi64(p, q);
    const V folds = _mm_setr_epi8(PACKER_FOLDS);
    high = sum(high, _mm_shuffle_epi8(folds, _mm_srli_epi64(high, 60)));
    high = sum(high, _mm_slli_epi64(high, 1));
    return sum(_mm_unpacklo_epi64(p, q), sum(high, _mm_slli_epi64(high, 3)));
}
#include "core/erasure_kernel.inc"
#undef PACKER_TARGET
} // namespace narrow

namespace wide {
#define PACKER_TARGET PACKER_TARGET_FOR("vpclmulqdq,avx2")
using V = __m256i;
constexpr std::size_t kLanes = 4;
PACKER_TARGET inline V load(const Word* p) noexcept {
    return _mm256_load_si256(reinterpret_cast<const V*>(p));
}
PACKER_TARGET inline void store(Word* p, V v) noexcept {
    _mm256_store_si256(reinterpret_cast<V*>(p), v);
}
PACKER_TARGET inline V sum(V a, V b) noexcept {
    return _mm256_xor_si256(a, b);
}
struct Factor {
    PACKER_TARGET explicit Factor(Word w) noexcept : v(_mm256_set1_epi64x(static_cast<long long>(w))) {}
    V v;
};
PACKER_TARGET inline V product(V a, const Factor& f) noexcept {
    const V p = _mm256_clmulepi64_epi128(a, f.v, 0x00), q = _mm256_clmulepi64_epi128(a, f.v, 0x11);
    V high = _mm256_unpackhi_epi64(p, q);
    const V folds = _mm256_setr_epi8(PACKER_FOLDS, PACKER_FOLDS);
    high = sum(high, _mm256_shuffle_epi8(folds, _mm256_srli_epi64(high, 60)));
    high = sum(high, _mm256_slli_epi64(high, 1));
    return sum(_mm256_unpacklo_epi64(p, q), sum(high, _mm256_slli_epi64(high, 3)));
}
#include "core/erasure_kernel.inc"
#undef PACKER_TARGET
} // namespace wide

#if defined(_MSC_VER)
PACKER_TARGET_FOR("xsave") Products best_products() noexcept {
    int r[4];
    __cpuid(r, 0);
    const int leaves = r[0];
    __cpuid(r, 1);
    if (!(r[2] & (1 << 1)) || !(r[2] & (1 << 9)))
        return Products::tables;
    // The system has to save the wider registers (OSXSAVE, XCR0).
    if (leaves < 7 || !(r[2] & (1 << 27)) || (_xgetbv(0) & 6) != 6)
        return Products::narrow;
    __cpuidex(r, 7, 0);
    return (r[1] & (1 << 5)) && (r[2] & (1 << 10)) ? Products::wide : Products::narrow;
}
#else
Products best_products() noexcept {
    if (!__builtin_cpu_supports("pclmul") || !__builtin_cpu_supports("ssse3"))
        return Products::tables;
    return __builtin_cpu_supports("vpclmulqdq") && __builtin_cpu_supports("avx2") ? Products::wide
                                                                                  : Products::narrow;
}
#endif
#elif defined(PACKER_CLMUL_NEON)
namespace narrow {
#define PACKER_TARGET
using V = uint64x2_t;
constexpr std::size_t kLanes = 2;
inline V load(const Word* p) noexcept {
    return vld1q_u64(p);
}
inline void store(Word* p, V v) noexcept {
    vst1q_u64(p, v);
}
inline V sum(V a, V b) noexcept {
    return veorq_u64(a, b);
}
struct Factor {
    explicit Factor(Word w) noexcept : v(vdupq_n_u64(w)) {}
    V v;
};
inline V product(V a, const Factor& f) noexcept {
    const poly64x2_t x = vreinterpretq_p64_u64(a), y = vreinterpretq_p64_u64(f.v);
    const V p = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(x, 0), vgetq_lane_p64(y, 0)));
    const V q = vreinterpretq_u64_p128(vmull_high_p64(x, y));
    V high = vtrn2q_u64(p, q);
    high = sum(sum(high, vshrq_n_u64(high, 63)), sum(vshrq_n_u64(high, 61), vshrq_n_u64(high, 60)));
    high = sum(high, vshlq_n_u64(high, 1));
    return sum(vtrn1q_u64(p, q), sum(high, vshlq_n_u64(high, 3)));
}
#include "core/erasure_kernel.inc"
#undef PACKER_TARGET
} // namespace narrow

Products best_products() noexcept {
    return Products::narrow;
}
#else
Products best_products() noexcept {
    return Products::tables;
}
#endif

const Kernel& kernel_of(Products p) noexcept {
#if defined(PACKER_CLMUL_X86)
    if (p == Products::wide)
        return wide::kKernel;
#endif
#if defined(PACKER_CLMUL_X86) || defined(PACKER_CLMUL_NEON)
    if (p != Products::tables)
        return narrow::kKernel;
#endif
    return tables::kKernel;
}

std::atomic<const Kernel*> g_kernel{&kernel_of(best_products())};

const Kernel& kernel() noexcept {
    return *g_kernel.load(std::memory_order_relaxed);
}

// A column as lines of eight of its rows: every step between rows eight or more
// apart is one between lines, and the other three stay within a line.
void transform_column(std::span<Word> column, std::uint64_t position, Step step) {
    constexpr unsigned kInLine = std::countr_zero(kLineWords);
    const unsigned log = static_cast<unsigned>(std::countr_zero(column.size()));
    const auto within = [&](unsigned l) {
        const std::size_t h = std::size_t{1} << l;
        for (std::size_t first = 0; first < column.size(); first += 2 * h) {
            const Word factor = point((position + first) >> l);
            for (std::size_t r = first; r < first + h; ++r) {
                if (step == Step::coefficients)
                    column[r + h] ^= column[r];
                column[r] ^= multiply(column[r + h], factor);
                if (step == Step::values)
                    column[r + h] ^= column[r];
            }
        }
    };
    const auto between = [&] {
        std::vector<Line> lines(column.size() / kLineWords);
        for (std::size_t r = 0; r < column.size(); ++r)
            lines[r / kLineWords].w[r % kLineWords] = column[r];
        kernel().transform(lines.data(), log - kInLine, position >> kInLine, step);
        for (std::size_t r = 0; r < column.size(); ++r)
            column[r] = lines[r / kLineWords].w[r % kLineWords];
    };
    if (step == Step::values && log > kInLine)
        between();
    for (unsigned l = 0; l < std::min(log, kInLine); ++l)
        within(step == Step::values ? std::min(log, kInLine) - 1 - l : l);
    if (step == Step::coefficients && log > kInLine)
        between();
}

// The product of (x + point(p)) over the positions: coefficients below degree
// 2^log, and the coefficient of the polynomial of degree 2^log, which is zero at
// the positions below 2^log.
struct Locator {
    std::vector<Word> low;
    Word lead = 0;
};

Locator locator(std::span<const std::uint64_t> positions, unsigned log) {
    if (log == 0)
        return positions.empty() ? Locator{{1}, 0} : Locator{{point(positions[0])}, 1};
    const std::size_t half = std::size_t{1} << (log - 1);
    const auto wider = [&](Locator l) {
        l.low.resize(2 * half);
        l.low[half] = l.lead;
        return l;
    };
    Locator a = wider(locator(positions.first(std::min(half, positions.size())), log - 1));
    if (positions.size() <= half) {
        a.lead = 0;
        return a;
    }
    Locator b = wider(locator(positions.subspan(half), log - 1));
    to_values(a.low, 0);
    to_values(b.low, 0);
    for (std::size_t i = 0; i < a.low.size(); ++i)
        a.low[i] = multiply(a.low[i], b.low[i]);
    to_coefficients(a.low, 0);
    a.lead = multiply(a.lead, b.lead);
    return a;
}

} // namespace

Word multiply(Word a, Word b) noexcept {
    Line line;
    line.w[0] = a;
    kernel().scale(&line, 1, b);
    return line.w[0];
}

Word inverse(Word a) noexcept {
    // a^(2^64 - 2)
    Word r = 1;
    for (int i = 1; i < 64; ++i) {
        a = multiply(a, a);
        r = multiply(r, a);
    }
    return r;
}

Word point(std::uint64_t position) noexcept {
    Word r = 0;
    for (; position; position &= position - 1)
        r ^= kBasis[static_cast<std::size_t>(std::countr_zero(position))];
    return r;
}

void to_coefficients(std::span<Line> rows, std::uint64_t position) noexcept {
    kernel().transform(rows.data(), static_cast<unsigned>(std::countr_zero(rows.size())), position,
                       Step::coefficients);
}

void to_values(std::span<Line> rows, std::uint64_t position) noexcept {
    kernel().transform(rows.data(), static_cast<unsigned>(std::countr_zero(rows.size())), position,
                       Step::values);
}

void to_coefficients(std::span<Word> column, std::uint64_t position) {
    transform_column(column, position, Step::coefficients);
}

void to_values(std::span<Word> column, std::uint64_t position) {
    transform_column(column, position, Step::values);
}

void scale(Line& line, Word factor) noexcept {
    kernel().scale(&line, 1, factor);
}

void add(std::span<Line> to, std::span<const Line> from) noexcept {
    for (std::size_t r = 0; r < to.size(); ++r)
        for (std::size_t i = 0; i < kLineWords; ++i)
            to[r].w[i] ^= from[r].w[i];
}

ErasureFactors erasure_factors(unsigned log, std::span<const std::uint64_t> lost) {
    const std::uint64_t parity = std::uint64_t{1} << log;
    Locator l = locator(lost, log);
    // The derivative: that of each basis polynomial is the sum of the ones
    // with one of its factors left out.
    std::vector<Word> derivative(l.low.size());
    derivative[0] = l.lead;
    for (std::size_t i = 1; i < l.low.size(); ++i)
        for (std::size_t bits = i; bits; bits &= bits - 1)
            derivative[i ^ (bits & (0 - bits))] ^= l.low[i];
    ErasureFactors f;
    f.parity = std::move(l.low);
    to_values(f.parity, 0);
    std::vector<Word> values;
    std::uint64_t group = 0; // the 2^log positions that `values` belongs to; 0 at first
    for (const std::uint64_t p : lost) {
        if (p < parity) {
            f.parity[static_cast<std::size_t>(p)] = 0;
            continue;
        }
        if (p >> log != group) {
            group = p >> log;
            values = derivative;
            to_values(values, group << log);
        }
        f.data.push_back(inverse(multiply(values[static_cast<std::size_t>(p & (parity - 1))], point(group))));
    }
    return f;
}

Products testing::limit_products(Products most) noexcept {
    const Products p = std::min(most, best_products());
    g_kernel.store(&kernel_of(p), std::memory_order_relaxed);
    return p;
}

} // namespace packer::erasure
