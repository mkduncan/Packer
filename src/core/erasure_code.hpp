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

// 2^log rows of a buffer, `stride` words apart, of which `words` are worked on.
// Threads may work on different columns of the same rows.
struct Rows {
    Word* first = nullptr;
    std::size_t stride = 0;
    std::size_t words = 0;
    unsigned log = 0;
};

// Between the values of polynomials of degree below 2^log at the positions
// [position, position + 2^log) and their coefficients. `position` is a multiple of 2^log.
void to_coefficients(const Rows& rows, std::uint64_t position) noexcept;
void to_values(const Rows& rows, std::uint64_t position) noexcept;

// row[i] *= factor
void scale(std::span<Word> row, Word factor) noexcept;
// to[i] ^= from[i]
void add(std::span<Word> to, std::span<const Word> from) noexcept;

// What the rows are multiplied by while lost ones are computed.
struct ErasureFactors {
    std::vector<Word> parity; // for each of the 2^log parity positions; 0 for a lost one
    std::vector<Word> data;   // for each lost data position, in the order given
};
// `lost` holds different positions, at most 2^log: parity positions (below 2^log) first.
ErasureFactors erasure_factors(unsigned log, std::span<const std::uint64_t> lost);

// Whether products use the processor's carry-less multiplication.
bool uses_carryless_multiply() noexcept;
namespace testing {
void use_tables(bool on) noexcept; // the code for processors without it
} // namespace testing

} // namespace packer::erasure
