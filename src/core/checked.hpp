// Explicit integer overflow checking (Section 3).
#pragma once

#include <cstdint>
#include <limits>
#include <optional>

namespace packer {

constexpr std::optional<std::uint64_t> checked_add(std::uint64_t a, std::uint64_t b) noexcept {
    if (a > std::numeric_limits<std::uint64_t>::max() - b)
        return std::nullopt;
    return a + b;
}

constexpr std::optional<std::uint64_t> checked_mul(std::uint64_t a, std::uint64_t b) noexcept {
    if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a)
        return std::nullopt;
    return a * b;
}

// True when [offset, offset + length) lies inside [0, size).
constexpr bool range_within(std::uint64_t offset, std::uint64_t length, std::uint64_t size) noexcept {
    return offset <= size && length <= size - offset;
}

// Narrowing to size_t for buffer sizes; fails when the value does not fit.
constexpr std::optional<std::size_t> to_size(std::uint64_t v) noexcept {
    if (v > std::numeric_limits<std::size_t>::max())
        return std::nullopt;
    return static_cast<std::size_t>(v);
}

} // namespace packer
