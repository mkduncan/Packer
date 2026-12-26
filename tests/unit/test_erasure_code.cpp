// The Reed-Solomon code of the recovery record: the field, the transforms
// against evaluation term by term, and the rebuilding of lost words.
#include "core/erasure_code.hpp"

#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <numeric>
#include <random>
#include <string>
#include <vector>

using namespace packer;
using namespace packer::erasure;

namespace {

struct Tables {
    explicit Tables(bool on) { erasure::testing::use_tables(on); }
    ~Tables() { erasure::testing::use_tables(false); }
    Tables(const Tables&) = delete;
    Tables& operator=(const Tables&) = delete;
};

// The polynomial whose coefficient belongs to `index`: the product, over its set
// bits k, of the polynomial that is zero at the first 2^k points and one at point 2^k.
Word basis_polynomial(std::size_t index, Word x) {
    Word r = 1;
    for (; index; index >>= 1) {
        if (index & 1)
            r = multiply(r, x);
        x = multiply(x, x) ^ x;
    }
    return r;
}

struct Code {
    unsigned log = 0;
    std::size_t words = 0; // of a row
    std::vector<Word> parity, data;

    [[nodiscard]] std::size_t parity_rows() const { return std::size_t{1} << log; }
    [[nodiscard]] std::size_t data_rows() const { return data.size() / words; }

    // The parity that the data asks for.
    [[nodiscard]] std::vector<Word> encode() const {
        const std::size_t rows = parity_rows();
        std::vector<Word> total(rows * words);
        for (std::size_t first = 0; first < data_rows(); first += rows) {
            std::vector<Word> part(rows * words);
            std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(first * words),
                        std::min(rows, data_rows() - first) * words, part.begin());
            to_coefficients({part.data(), words, words, log}, rows + first);
            add(total, part);
        }
        to_values({total.data(), words, words, log}, 0);
        return total;
    }

    // Computes the lost rows (parity rows first) from the others.
    void rebuild(const std::vector<std::uint64_t>& lost) {
        const std::size_t rows = parity_rows();
        const auto row = [&](std::vector<Word>& v, std::uint64_t r) {
            return std::span(v).subspan(static_cast<std::size_t>(r) * words, words);
        };
        for (const auto p : lost)
            std::ranges::fill(p < rows ? row(parity, p) : row(data, p - rows), 0);
        const ErasureFactors f = erasure_factors(log, lost);
        std::vector<Word> sum = encode();
        add(sum, parity);
        for (std::size_t r = 0; r < rows; ++r)
            scale(row(sum, r), f.parity[r]);
        to_coefficients({sum.data(), words, words, log}, 0);
        std::size_t k = 0;
        for (const auto p : lost) {
            if (p < rows)
                continue;
            std::vector<Word> values = sum;
            to_values({values.data(), words, words, log}, p >> log << log);
            const auto from = row(values, p & (rows - 1));
            scale(from, f.data[k++]);
            std::ranges::copy(from, row(data, p - rows).begin());
        }
        parity = encode();
    }
};

std::vector<Word> random_words(std::size_t n, std::mt19937_64& g) {
    std::vector<Word> v(n);
    for (Word& w : v)
        w = g();
    return v;
}

} // namespace

TEST(ErasureCode, FieldAndBasisAreTheSpecifiedOnes) {
    EXPECT_EQ(multiply(1ull << 63, 2), 0x1Bu); // x^64 = x^4 + x^3 + x + 1
    EXPECT_EQ(kBasis[0], 1u);
    for (std::size_t i = 0; i + 1 < kBasis.size(); ++i) {
        EXPECT_EQ(multiply(kBasis[i + 1], kBasis[i + 1]) ^ kBasis[i + 1], kBasis[i]) << i;
        EXPECT_EQ(kBasis[i + 1] & 1, 0u) << i;
    }
    EXPECT_EQ(point(0), 0u);
    EXPECT_EQ(point(0b1101), kBasis[0] ^ kBasis[2] ^ kBasis[3]);
    std::mt19937_64 g(1);
    for (int i = 0; i < 200; ++i) {
        const Word a = g(), b = g(), c = g();
        EXPECT_EQ(multiply(a, b), multiply(b, a));
        EXPECT_EQ(multiply(a, b ^ c), multiply(a, b) ^ multiply(a, c));
        EXPECT_EQ(multiply(a, multiply(b, c)), multiply(multiply(a, b), c));
        EXPECT_EQ(multiply(a, inverse(a)), 1u);
    }
}

TEST(ErasureCode, TransformsEvaluateThePolynomial) {
    std::mt19937_64 g(2);
    for (const bool tables : {false, true}) {
        const Tables use(tables);
        for (unsigned log = 0; log <= 5; ++log) {
            const std::size_t rows = std::size_t{1} << log;
            for (const std::uint64_t position :
                 {std::uint64_t{0}, std::uint64_t{rows}, std::uint64_t{37} << log}) {
                const std::vector<Word> coefficients = random_words(rows, g);
                std::vector<Word> values = coefficients;
                to_values({values.data(), 1, 1, log}, position);
                for (std::size_t r = 0; r < rows; ++r) {
                    Word expected = 0;
                    for (std::size_t i = 0; i < rows; ++i)
                        expected ^= multiply(coefficients[i], basis_polynomial(i, point(position + r)));
                    EXPECT_EQ(values[r], expected) << log << " " << position << " " << r;
                }
                to_coefficients({values.data(), 1, 1, log}, position);
                EXPECT_EQ(values, coefficients);
            }
        }
    }
}

// Both ways to multiply give the same words, whatever the number of columns.
TEST(ErasureCode, TablesAndProcessorAgree) {
    std::mt19937_64 g(3);
    for (const std::size_t words : {1u, 2u, 7u, 31u, 32u, 33u, 512u}) {
        const std::vector<Word> start = random_words(8 * words, g);
        std::vector<Word> a = start, b = start;
        {
            const Tables use(false);
            to_values({a.data(), words, words, 3}, 40);
            scale(a, 0x123456789ABCDEFull);
        }
        {
            const Tables use(true);
            EXPECT_FALSE(uses_carryless_multiply());
            to_values({b.data(), words, words, 3}, 40);
            scale(b, 0x123456789ABCDEFull);
        }
        EXPECT_EQ(a, b) << words;
    }
}

TEST(ErasureCode, AnyLostWordsUpToTheParityAreRebuilt) {
    std::mt19937_64 g(4);
    for (int round = 0; round < 300; ++round) {
        Code c;
        c.log = static_cast<unsigned>(g() % 5);
        c.words = 1 + g() % 4;
        const std::size_t rows = 1 + g() % 70;
        c.data = random_words(rows * c.words, g);
        c.parity = c.encode();
        const Code whole = c;
        std::vector<std::uint64_t> all(c.parity_rows() + rows);
        std::iota(all.begin(), all.end(), std::uint64_t{0});
        std::ranges::shuffle(all, g);
        // Every third round loses as much as there is parity.
        all.resize(
            std::min<std::size_t>(all.size(), round % 3 ? g() % (c.parity_rows() + 1) : c.parity_rows()));
        std::ranges::sort(all);
        c.rebuild(all);
        ASSERT_EQ(c.data, whole.data) << round;
        ASSERT_EQ(c.parity, whole.parity) << round;
    }
}
