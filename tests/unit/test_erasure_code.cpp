// The Reed-Solomon code of the recovery record: the field, the transforms
// against evaluation term by term, and the rebuilding of lost words.
#include "core/erasure_code.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <numeric>
#include <random>
#include <string>
#include <vector>

using namespace packer;
using namespace packer::erasure;

namespace {

// Multiplies with nothing better than `most` for as long as it lives.
struct Limit {
    explicit Limit(Products most) { erasure::testing::limit_products(most); }
    ~Limit() { erasure::testing::limit_products(Products::wide); }
    Limit(const Limit&) = delete;
    Limit& operator=(const Limit&) = delete;
};

constexpr Products kAll[] = {Products::tables, Products::narrow, Products::wide};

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

std::vector<Word> random_words(std::size_t n, std::mt19937_64& g) {
    std::vector<Word> v(n);
    for (Word& w : v)
        w = g();
    return v;
}

std::vector<Line> random_lines(std::size_t n, std::mt19937_64& g) {
    std::vector<Line> v(n);
    for (Line& l : v)
        for (Word& w : l.w)
            w = g();
    return v;
}

// One line of a row is as good as a whole sector.
bool same(const std::vector<Line>& a, const std::vector<Line>& b) {
    return std::ranges::equal(a, b, {}, &Line::w, &Line::w);
}

struct Code {
    unsigned log = 0;
    std::vector<Line> parity, data;

    [[nodiscard]] std::size_t rows() const { return std::size_t{1} << log; }

    // The parity that the data asks for.
    [[nodiscard]] std::vector<Line> encode() const {
        std::vector<Line> total(rows());
        for (std::size_t first = 0; first < data.size(); first += rows()) {
            std::vector<Line> part(rows());
            std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(first),
                        std::min(rows(), data.size() - first), part.begin());
            to_coefficients(part, rows() + first);
            add(total, part);
        }
        to_values(total, 0);
        return total;
    }

    // Computes the lost rows (parity rows first) from the others.
    void rebuild(const std::vector<std::uint64_t>& lost) {
        for (const auto p : lost)
            (p < rows() ? parity[p] : data[p - rows()]) = {};
        const ErasureFactors f = erasure_factors(log, lost);
        std::vector<Line> sum = encode();
        add(sum, parity);
        for (std::size_t r = 0; r < rows(); ++r)
            scale(sum[r], f.parity[r]);
        to_coefficients(sum, 0);
        std::size_t k = 0;
        for (const auto p : lost) {
            if (p < rows())
                continue;
            std::vector<Line> values = sum;
            to_values(values, p >> log << log);
            Line& row = values[p & (rows() - 1)];
            scale(row, f.data[k++]);
            data[p - rows()] = row;
        }
        parity = encode();
    }
};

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
    for (const Products most : kAll) {
        const Limit limit(most);
        for (unsigned log = 0; log <= 6; ++log) {
            const std::size_t rows = std::size_t{1} << log;
            for (const std::uint64_t position :
                 {std::uint64_t{0}, std::uint64_t{rows}, std::uint64_t{37} << log}) {
                const std::vector<Word> coefficients = random_words(rows, g);
                std::vector<Word> values = coefficients;
                to_values(values, position);
                for (std::size_t r = 0; r < rows; ++r) {
                    Word expected = 0;
                    for (std::size_t i = 0; i < rows; ++i)
                        expected ^= multiply(coefficients[i], basis_polynomial(i, point(position + r)));
                    EXPECT_EQ(values[r], expected) << log << " " << position << " " << r;
                }
                to_coefficients(values, position);
                EXPECT_EQ(values, coefficients);
            }
        }
    }
}

// Every column of the lines goes through the transform of a single column,
// whichever instructions multiply and whether or not the rows fit into the cache.
TEST(ErasureCode, LinesColumnsAndProcessorsAgree) {
    std::mt19937_64 g(3);
    for (unsigned log = 0; log <= 12; ++log) {
        const std::size_t rows = std::size_t{1} << log;
        const std::uint64_t position = std::uint64_t{37} << log;
        const std::vector<Line> start = random_lines(rows, g);
        std::vector<Line> expected = start;
        for (std::size_t w = 0; w < kLineWords; ++w) {
            std::vector<Word> column(rows);
            std::ranges::transform(start, column.begin(), [&](const Line& l) { return l.w[w]; });
            to_values(column, position);
            for (std::size_t r = 0; r < rows; ++r)
                expected[r].w[w] = multiply(column[r], 0x123456789ABCDEFull);
        }
        for (const Products most : kAll) {
            const Limit limit(most);
            std::vector<Line> lines = start;
            to_values(lines, position);
            std::vector<Line> back = lines;
            for (Line& l : lines)
                scale(l, 0x123456789ABCDEFull);
            EXPECT_TRUE(same(lines, expected)) << log << " " << static_cast<int>(most);
            to_coefficients(back, position);
            EXPECT_TRUE(same(back, start)) << log << " " << static_cast<int>(most);
        }
    }
}

TEST(ErasureCode, AnyLostWordsUpToTheParityAreRebuilt) {
    std::mt19937_64 g(4);
    for (int round = 0; round < 300; ++round) {
        Code c;
        c.log = static_cast<unsigned>(g() % 5);
        c.data = random_lines(1 + g() % 70, g);
        c.parity = c.encode();
        const Code whole = c;
        std::vector<std::uint64_t> all(c.rows() + c.data.size());
        std::iota(all.begin(), all.end(), std::uint64_t{0});
        std::ranges::shuffle(all, g);
        // Every third round loses as much as there is parity.
        all.resize(std::min<std::size_t>(all.size(), round % 3 ? g() % (c.rows() + 1) : c.rows()));
        std::ranges::sort(all);
        c.rebuild(all);
        ASSERT_TRUE(same(c.data, whole.data)) << round;
        ASSERT_TRUE(same(c.parity, whole.parity)) << round;
    }
}
