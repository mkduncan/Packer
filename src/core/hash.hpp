// Integrity primitives (D-0010): BLAKE3-256 content digests, XXH3-64 structure
// checksums. Unkeyed digests detect accidental corruption only; they do not
// authenticate an archive against deliberate modification (Section 24).
#pragma once

#include "core/bytes.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace packer {

using Digest256 = std::array<std::uint8_t, 32>;

std::string to_hex(ByteSpan b);
inline std::string to_hex(const Digest256& d) {
    return to_hex(ByteSpan(d.data(), d.size()));
}

class Blake3 {
public:
    Blake3();
    ~Blake3();
    Blake3(const Blake3&) = delete;
    Blake3& operator=(const Blake3&) = delete;
    Blake3(Blake3&&) noexcept;
    Blake3& operator=(Blake3&&) noexcept;

    void update(ByteSpan data);
    [[nodiscard]] Digest256 finalize() const;
    void reset();

    static Digest256 hash(ByteSpan data);

private:
    struct State;
    std::unique_ptr<State> state_;
};

std::uint32_t xxh32(ByteSpan data, std::uint32_t seed = 0) noexcept;
std::uint64_t xxh3_64(ByteSpan data, std::uint64_t seed = 0) noexcept;

// Incremental XXH3-64 for streaming structure checksums.
class Xxh3Stream {
public:
    explicit Xxh3Stream(std::uint64_t seed = 0);
    ~Xxh3Stream();
    Xxh3Stream(const Xxh3Stream&) = delete;
    Xxh3Stream& operator=(const Xxh3Stream&) = delete;
    void update(ByteSpan data);
    [[nodiscard]] std::uint64_t digest() const;

private:
    void* state_;
};

} // namespace packer
