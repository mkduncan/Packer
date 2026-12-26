#include "core/erasure_code.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#include <wmmintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#define PACKER_CLMUL_X86 1
#if defined(__GNUC__) || defined(__clang__)
#define PACKER_CLMUL_TARGET __attribute__((target("pclmul,sse2")))
#else
#define PACKER_CLMUL_TARGET
#endif
#elif defined(__aarch64__) && defined(__ARM_FEATURE_AES)
#include <arm_neon.h>
#define PACKER_CLMUL_NEON 1
#define PACKER_CLMUL_TARGET
#endif

namespace packer::erasure {

const std::array<Word, 32> kBasis = {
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

Word multiply_bits(Word a, Word b) noexcept {
    Word r = 0;
    for (; b; b >>= 1, a = times_x(a))
        r ^= a & (0 - (b & 1));
    return r;
}

// Products with one factor, from a table for each four bits of the other.
class Table {
public:
    explicit Table(Word factor) noexcept {
        for (auto& t : products_) {
            for (std::size_t bit = 1; bit < 16; bit *= 2, factor = times_x(factor))
                for (std::size_t low = 0; low < bit; ++low)
                    t[bit + low] = t[low] ^ factor;
        }
    }
    Word operator()(Word a) const noexcept {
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

// What a pair of rows goes through in one step of a transform.
enum class Step : std::uint8_t { values, coefficients };

void step_tables(Word* a, Word* b, Word factor, std::size_t words, Step step) noexcept {
    const auto run = [&](const auto& product) {
        for (std::size_t i = 0; i < words; ++i) {
            if (step == Step::values) {
                a[i] ^= product(b[i]);
                b[i] ^= a[i];
            } else {
                b[i] ^= a[i];
                a[i] ^= product(b[i]);
            }
        }
    };
    if (words < 32) // a table costs 256 products of its own
        run([factor](Word w) { return multiply_bits(w, factor); });
    else
        run(Table(factor));
}

#if defined(PACKER_CLMUL_X86)
using Pair = __m128i; // two words

bool have_clmul() noexcept {
#if defined(_MSC_VER)
    int r[4];
    __cpuid(r, 1);
    return (r[2] & 2) != 0;
#else
    return __builtin_cpu_supports("pclmul") != 0;
#endif
}
PACKER_CLMUL_TARGET inline Pair load(const Word* p) noexcept {
    return _mm_loadu_si128(reinterpret_cast<const Pair*>(p));
}
PACKER_CLMUL_TARGET inline void store(Word* p, Pair v) noexcept {
    _mm_storeu_si128(reinterpret_cast<Pair*>(p), v);
}
PACKER_CLMUL_TARGET inline Pair both(Word w) noexcept {
    return _mm_set1_epi64x(static_cast<long long>(w));
}
PACKER_CLMUL_TARGET inline Pair sum(Pair a, Pair b) noexcept {
    return _mm_xor_si128(a, b);
}
template <int N>
PACKER_CLMUL_TARGET inline Pair left(Pair a) noexcept {
    return _mm_slli_epi64(a, N);
}
template <int N>
PACKER_CLMUL_TARGET inline Pair right(Pair a) noexcept {
    return _mm_srli_epi64(a, N);
}
PACKER_CLMUL_TARGET inline void products(Pair a, Pair factor, Pair& low, Pair& high) noexcept {
    const Pair p = _mm_clmulepi64_si128(a, factor, 0x00), q = _mm_clmulepi64_si128(a, factor, 0x11);
    low = _mm_unpacklo_epi64(p, q);
    high = _mm_unpackhi_epi64(p, q);
}
#elif defined(PACKER_CLMUL_NEON)
using Pair = uint64x2_t;

bool have_clmul() noexcept {
    return true;
}
inline Pair load(const Word* p) noexcept {
    return vld1q_u64(p);
}
inline void store(Word* p, Pair v) noexcept {
    vst1q_u64(p, v);
}
inline Pair both(Word w) noexcept {
    return vdupq_n_u64(w);
}
inline Pair sum(Pair a, Pair b) noexcept {
    return veorq_u64(a, b);
}
template <int N>
inline Pair left(Pair a) noexcept {
    return vshlq_n_u64(a, N);
}
template <int N>
inline Pair right(Pair a) noexcept {
    return vshrq_n_u64(a, N);
}
inline void products(Pair a, Pair factor, Pair& low, Pair& high) noexcept {
    const poly64x2_t x = vreinterpretq_p64_u64(a), y = vreinterpretq_p64_u64(factor);
    const Pair p = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(x, 0), vgetq_lane_p64(y, 0)));
    const Pair q = vreinterpretq_u64_p128(vmull_high_p64(x, y));
    low = vtrn1q_u64(p, q);
    high = vtrn2q_u64(p, q);
}
#endif

#if defined(PACKER_CLMUL_TARGET)
PACKER_CLMUL_TARGET inline Pair product(Pair a, Pair factor) noexcept {
    Pair low, high;
    products(a, factor, low, high);
    // high * x^64 is high * (x^4 + x^3 + x + 1), whose bits above 63 fold back once more.
    high = sum(sum(high, right<63>(high)), sum(right<61>(high), right<60>(high)));
    return sum(sum(low, high), sum(left<1>(high), sum(left<3>(high), left<4>(high))));
}

PACKER_CLMUL_TARGET void step_clmul(Word* a, Word* b, Word factor, std::size_t words, Step step) noexcept {
    const Pair f = both(factor);
    std::size_t i = 0;
    for (; i + 2 <= words; i += 2) {
        Pair x = load(a + i), y = load(b + i);
        if (step == Step::values) {
            x = sum(x, product(y, f));
            y = sum(y, x);
        } else {
            y = sum(y, x);
            x = sum(x, product(y, f));
        }
        store(a + i, x);
        store(b + i, y);
    }
    if (i < words) {
        Word last[2] = {a[i], 0}, other[2] = {b[i], 0};
        Pair x = load(last), y = load(other);
        if (step == Step::values) {
            x = sum(x, product(y, f));
            y = sum(y, x);
        } else {
            y = sum(y, x);
            x = sum(x, product(y, f));
        }
        store(last, x);
        store(other, y);
        a[i] = last[0];
        b[i] = other[0];
    }
}

PACKER_CLMUL_TARGET void scale_clmul(Word* a, Word factor, std::size_t words) noexcept {
    const Pair f = both(factor);
    std::size_t i = 0;
    for (; i + 2 <= words; i += 2)
        store(a + i, product(load(a + i), f));
    if (i < words) {
        Word last[2] = {a[i], 0};
        store(last, product(load(last), f));
        a[i] = last[0];
    }
}
#else
bool have_clmul() noexcept {
    return false;
}
#endif

std::atomic<bool> g_clmul{have_clmul()};

void step_pair(Word* a, Word* b, Word factor, std::size_t words, Step step) noexcept {
    if (factor == 0) {
        for (std::size_t i = 0; i < words; ++i)
            b[i] ^= a[i];
        return;
    }
#if defined(PACKER_CLMUL_TARGET)
    if (g_clmul.load(std::memory_order_relaxed))
        return step_clmul(a, b, factor, words, step);
#endif
    step_tables(a, b, factor, words, step);
}

// Works through one half after the other, so that the rows of the lower steps
// are still in the cache.
void transform(Word* rows, std::size_t stride, std::size_t words, unsigned log, std::uint64_t position,
               Step step) noexcept {
    if (log == 0)
        return;
    const std::size_t half = std::size_t{1} << (log - 1);
    Word* const upper = rows + half * stride;
    if (step == Step::coefficients) {
        transform(rows, stride, words, log - 1, position, step);
        transform(upper, stride, words, log - 1, position + half, step);
    }
    const Word factor = point(position >> (log - 1));
    for (std::size_t r = 0; r < half; ++r)
        step_pair(rows + r * stride, upper + r * stride, factor, words, step);
    if (step == Step::values) {
        transform(rows, stride, words, log - 1, position, step);
        transform(upper, stride, words, log - 1, position + half, step);
    }
}

Rows column(std::vector<Word>& values) noexcept {
    return {values.data(), 1, 1, static_cast<unsigned>(std::countr_zero(values.size()))};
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
    to_values(column(a.low), 0);
    to_values(column(b.low), 0);
    for (std::size_t i = 0; i < a.low.size(); ++i)
        a.low[i] = multiply(a.low[i], b.low[i]);
    to_coefficients(column(a.low), 0);
    a.lead = multiply(a.lead, b.lead);
    return a;
}

} // namespace

Word multiply(Word a, Word b) noexcept {
#if defined(PACKER_CLMUL_TARGET)
    if (g_clmul.load(std::memory_order_relaxed)) {
        scale_clmul(&a, b, 1);
        return a;
    }
#endif
    return multiply_bits(a, b);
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

void to_coefficients(const Rows& rows, std::uint64_t position) noexcept {
    transform(rows.first, rows.stride, rows.words, rows.log, position, Step::coefficients);
}

void to_values(const Rows& rows, std::uint64_t position) noexcept {
    transform(rows.first, rows.stride, rows.words, rows.log, position, Step::values);
}

void scale(std::span<Word> row, Word factor) noexcept {
#if defined(PACKER_CLMUL_TARGET)
    if (g_clmul.load(std::memory_order_relaxed))
        return scale_clmul(row.data(), factor, row.size());
#endif
    const Table product(factor);
    for (Word& w : row)
        w = product(w);
}

void add(std::span<Word> to, std::span<const Word> from) noexcept {
    for (std::size_t i = 0; i < to.size(); ++i)
        to[i] ^= from[i];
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
    to_values(column(f.parity), 0);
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
            to_values(column(values), group << log);
        }
        f.data.push_back(inverse(multiply(values[static_cast<std::size_t>(p & (parity - 1))], point(group))));
    }
    return f;
}

bool uses_carryless_multiply() noexcept {
    return g_clmul.load(std::memory_order_relaxed);
}

void testing::use_tables(bool on) noexcept {
    g_clmul.store(!on && have_clmul(), std::memory_order_relaxed);
}

} // namespace packer::erasure
