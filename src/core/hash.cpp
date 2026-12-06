#include "core/hash.hpp"

#include <blake3.h>
#define XXH_INLINE_ALL
#include <stdexcept>
#include <xxhash.h>

namespace packer {

std::string to_hex(ByteSpan b) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2);
    for (std::uint8_t c : b) {
        s.push_back(digits[c >> 4]);
        s.push_back(digits[c & 15]);
    }
    return s;
}

struct Blake3::State {
    blake3_hasher h;
};

Blake3::Blake3() : state_(std::make_unique<State>()) {
    blake3_hasher_init(&state_->h);
}
Blake3::~Blake3() = default;
Blake3::Blake3(Blake3&&) noexcept = default;
Blake3& Blake3::operator=(Blake3&&) noexcept = default;

void Blake3::update(ByteSpan data) {
    blake3_hasher_update(&state_->h, data.data(), data.size());
}

Digest256 Blake3::finalize() const {
    Digest256 d{};
    blake3_hasher_finalize(&state_->h, d.data(), d.size());
    return d;
}

void Blake3::reset() {
    blake3_hasher_reset(&state_->h);
}

Digest256 Blake3::hash(ByteSpan data) {
    Blake3 h;
    h.update(data);
    return h.finalize();
}

std::uint32_t xxh32(ByteSpan data, std::uint32_t seed) noexcept {
    return XXH32(data.data(), data.size(), seed);
}

std::uint64_t xxh3_64(ByteSpan data, std::uint64_t seed) noexcept {
    return XXH3_64bits_withSeed(data.data(), data.size(), seed);
}

Xxh3Stream::Xxh3Stream(std::uint64_t seed) : state_(XXH3_createState()) {
    if (state_ == nullptr)
        throw std::bad_alloc();
    XXH3_64bits_reset_withSeed(static_cast<XXH3_state_t*>(state_), seed);
}
Xxh3Stream::~Xxh3Stream() {
    XXH3_freeState(static_cast<XXH3_state_t*>(state_));
}
void Xxh3Stream::update(ByteSpan data) {
    XXH3_64bits_update(static_cast<XXH3_state_t*>(state_), data.data(), data.size());
}
std::uint64_t Xxh3Stream::digest() const {
    return XXH3_64bits_digest(static_cast<XXH3_state_t*>(state_));
}

} // namespace packer
