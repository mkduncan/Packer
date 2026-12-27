// Reed-Solomon erasure code over GF(2^64) for the recovery record
// (docs/format/format-v1.md Section 14). A codeword has 2^log parity positions
// followed by any number of data positions, and any 2^log lost words of it can
// be computed from the rest. The transforms are the additive FFT of Lin, Chung
// and Han on a Cantor basis, so the work grows with n log m.
#pragma once

#include "core/bytes.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace packer::erasure {

using Word = std::uint64_t; // an element of GF(2)[x] / (x^64 + x^4 + x^3 + x + 1)

// Positions a codeword may have.
inline constexpr std::uint64_t kMaxPositions = 1ull << 32;

// basis[0] = 1, and basis[i + 1] is the root of y^2 + y = basis[i] with bit 0 clear.
extern const std::array<Word, 32> kBasis;

Word multiply(Word a, Word b) noexcept;
Word inverse(Word a) noexcept; // of a non-zero element
// The element a position stands for: the sum of the basis elements at its set bits.
Word point(std::uint64_t position) noexcept;

// Eight neighbouring words of a row, a cache line. The transforms work on the
// same line of many rows, which lie one after the other.
inline constexpr std::size_t kLineWords = 8;
struct alignas(64) Line {
    std::array<Word, kLineWords> w{};
};

// Between the values of polynomials of degree below rows.size(), a power of two,
// at the positions [position, position + rows.size()) and their coefficients.
// `position` is a multiple of rows.size().
void to_coefficients(std::span<Line> rows, std::uint64_t position) noexcept;
void to_values(std::span<Line> rows, std::uint64_t position) noexcept;
// The same for a single column of words.
void to_coefficients(std::span<Word> column, std::uint64_t position);
void to_values(std::span<Word> column, std::uint64_t position);

void scale(Line& line, Word factor) noexcept;
// to[i] ^= from[i]
void add(std::span<Line> to, std::span<const Line> from) noexcept;

// What the rows are multiplied by while lost ones are computed.
struct ErasureFactors {
    std::vector<Word> parity; // for each of the 2^log parity positions; 0 for a lost one
    std::vector<Word> data;   // for each lost data position, in the order given
};
// `lost` holds different positions, at most 2^log: parity positions (below 2^log) first.
ErasureFactors erasure_factors(unsigned log, std::span<const std::uint64_t> lost);

// How products are computed: from tables, or with the processor's carry-less
// multiplication of one word or of two words at a time.
enum class Products : std::uint8_t { tables, narrow, wide };
namespace testing {
// Uses nothing better than `most`, and returns what is used.
Products limit_products(Products most) noexcept;
} // namespace testing

} // namespace packer::erasure
