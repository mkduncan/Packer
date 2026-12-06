// Explicit little-endian binary serialization (Section 17): no raw object
// memory is ever written. Readers are bounds-checked and reject non-minimal
// varints so that every value has exactly one encoding.
#pragma once

#include "core/bytes.hpp"
#include "core/error.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace packer {

class Writer {
public:
    void u8(std::uint8_t v) { buf_.push_back(v); }
    void u16(std::uint16_t v) { put_le(v, 2); }
    void u32(std::uint32_t v) { put_le(v, 4); }
    void u64(std::uint64_t v) { put_le(v, 8); }
    void i64(std::int64_t v) { put_le(static_cast<std::uint64_t>(v), 8); }
    // Unsigned LEB128, at most 10 bytes, minimal encoding.
    void varint(std::uint64_t v) {
        while (v >= 0x80) {
            buf_.push_back(static_cast<std::uint8_t>(v | 0x80));
            v >>= 7;
        }
        buf_.push_back(static_cast<std::uint8_t>(v));
    }
    // ZigZag-mapped signed varint.
    void svarint(std::int64_t v) {
        varint((static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63));
    }
    void raw(ByteSpan b) { buf_.insert(buf_.end(), b.begin(), b.end()); }
    void bytes(ByteSpan b) {
        varint(b.size());
        raw(b);
    }
    void str(std::string_view s) { bytes(as_bytes(s)); }
    template <std::size_t N>
    void fixed(const std::array<std::uint8_t, N>& a) {
        buf_.insert(buf_.end(), a.begin(), a.end());
    }

    [[nodiscard]] const Bytes& data() const noexcept { return buf_; }
    [[nodiscard]] Bytes take() noexcept { return std::move(buf_); }
    [[nodiscard]] std::size_t size() const noexcept { return buf_.size(); }
    // Overwrites 8 bytes at an earlier position (used for header checksums).
    void patch_u64(std::size_t pos, std::uint64_t v) {
        for (int i = 0; i < 8; ++i)
            buf_[pos + i] = static_cast<std::uint8_t>(v >> (8 * i));
    }

private:
    void put_le(std::uint64_t v, int n) {
        for (int i = 0; i < n; ++i)
            buf_.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    Bytes buf_;
};

class Reader {
public:
    explicit Reader(ByteSpan data, std::string_view context = "data") : data_(data), context_(context) {}

    Result<std::uint8_t> u8() { return read_le<std::uint8_t>(1); }
    Result<std::uint16_t> u16() { return read_le<std::uint16_t>(2); }
    Result<std::uint32_t> u32() { return read_le<std::uint32_t>(4); }
    Result<std::uint64_t> u64() { return read_le<std::uint64_t>(8); }
    Result<std::int64_t> i64() {
        auto v = read_le<std::uint64_t>(8);
        if (!v)
            return std::unexpected(v.error());
        return static_cast<std::int64_t>(*v);
    }
    Result<std::uint64_t> varint() {
        std::uint64_t v = 0;
        for (int i = 0; i < 10; ++i) {
            if (pos_ >= data_.size())
                return truncated();
            const std::uint8_t b = data_[pos_++];
            if (i == 9 && b > 1)
                return fail("varint overflow");
            v |= static_cast<std::uint64_t>(b & 0x7F) << (7 * i);
            if ((b & 0x80) == 0) {
                if (b == 0 && i > 0)
                    return fail("non-minimal varint");
                return v;
            }
        }
        return fail("varint too long");
    }
    Result<std::int64_t> svarint() {
        auto u = varint();
        if (!u)
            return std::unexpected(u.error());
        return static_cast<std::int64_t>((*u >> 1) ^ (~(*u & 1) + 1));
    }
    // Varint that must not exceed `max` (count/length limits).
    Result<std::uint64_t> varint_max(std::uint64_t max, std::string_view what) {
        auto v = varint();
        if (!v)
            return v;
        if (*v > max)
            return fail(std::string(what) + " exceeds limit");
        return v;
    }
    Result<ByteSpan> raw(std::size_t n) {
        if (n > remaining())
            return truncated();
        ByteSpan s = data_.subspan(pos_, n);
        pos_ += n;
        return s;
    }
    Result<ByteSpan> bytes(std::uint64_t max_len) {
        auto n = varint_max(max_len, "length");
        if (!n)
            return std::unexpected(n.error());
        return raw(static_cast<std::size_t>(*n));
    }
    Result<std::string> str(std::uint64_t max_len) {
        auto b = bytes(max_len);
        if (!b)
            return std::unexpected(b.error());
        return std::string(as_string_view(*b));
    }
    template <std::size_t N>
    Result<std::array<std::uint8_t, N>> fixed() {
        auto s = raw(N);
        if (!s)
            return std::unexpected(s.error());
        std::array<std::uint8_t, N> a{};
        std::memcpy(a.data(), s->data(), N);
        return a;
    }

    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() - pos_; }
    [[nodiscard]] std::size_t position() const noexcept { return pos_; }
    [[nodiscard]] bool at_end() const noexcept { return pos_ == data_.size(); }
    Status expect_end() {
        if (!at_end())
            return fail("trailing bytes");
        return {};
    }
    std::unexpected<Error> fail(std::string what) const {
        return make_error(ErrorCode::corrupt,
                          std::string(context_) + ": " + what + " at offset " + std::to_string(pos_));
    }

private:
    template <typename T>
    Result<T> read_le(int n) {
        if (remaining() < static_cast<std::size_t>(n))
            return truncated();
        std::uint64_t v = 0;
        for (int i = 0; i < n; ++i)
            v |= static_cast<std::uint64_t>(data_[pos_ + i]) << (8 * i);
        pos_ += static_cast<std::size_t>(n);
        return static_cast<T>(v);
    }
    std::unexpected<Error> truncated() const { return fail("unexpected end"); }

    ByteSpan data_;
    std::size_t pos_ = 0;
    std::string_view context_;
};

// Fixed-width little-endian helpers for in-place header fields.
inline std::uint64_t load_le64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i)
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    return v;
}
inline void store_le64(std::uint8_t* p, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

} // namespace packer
