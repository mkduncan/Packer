// Input layout of the transform fuzz target, shared with the seed generator:
//   byte 0     bit 7: forward mode; bits 0-6: transform (index into
//              transform_list(), modulo its size; in forward mode, eight extra
//              slots run png_reencode, gzip_reencode, zstd_reencode,
//              bzip2_reencode, xz_reencode, zip_reencode, webp_reencode, and
//              jxl_reencode)
// Inverse mode (decoding stored parts and parameters):
//   bytes 1-3  recorded size, 24-bit little endian, modulo kMaxExpected + 1
//   byte 4     part count, modulo kMaxParts + 1
//   bytes 5-6  parameter length, 16-bit little endian
//   3 bytes per part but the last: its length, 24-bit little endian
//   rest       parameters, then the parts in order (the last part takes the
//              remainder); lengths are clamped to the bytes present
// Forward mode: for a transform that reads a hint (hint_bytes()), its first
// bytes are TransformContext::hint; the rest (up to kMaxForward bytes) is the
// stream to transform.
#pragma once

#include "registry/registry.hpp"

#include <vector>

namespace packer::fuzz {

inline constexpr std::size_t kMaxExpected = 1u << 20; // inverse output size
inline constexpr std::size_t kMaxParts = 4;
inline constexpr std::size_t kMaxForward = 64u << 10;

// Every stream transform this build can run, in registry order.
inline const std::vector<const MethodEntry*>& transform_list() {
    static const std::vector<const MethodEntry*> list = [] {
        std::vector<const MethodEntry*> v;
        for (const auto& e : Registry::instance().methods())
            if (e.transform && e.info.kind == MethodKind::transform &&
                e.availability == Availability::available)
                v.push_back(&e);
        return v;
    }();
    return list;
}

inline std::uint32_t crc32_ieee(ByteSpan d) {
    std::uint32_t c = 0xFFFFFFFFu;
    for (const std::uint8_t x : d) {
        c ^= x;
        for (int b = 0; b < 8; ++b)
            c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
    }
    return ~c;
}

// TAK-X checks a CRC-32 over its header, each chunk, and its footer, which a
// mutated stream does not pass. With these repaired, what the decoder does
// with the values behind them is tested too.
inline Bytes with_right_takx_checksums(ByteSpan stream) {
    Bytes b(stream.begin(), stream.end());
    const auto put = [&](std::size_t begin, std::size_t end) {
        const std::uint32_t crc = crc32_ieee(ByteSpan(b).subspan(begin, end - begin));
        for (int i = 0; i < 4; ++i)
            b[end + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(crc >> (8 * i));
    };
    constexpr std::size_t kHeader = 34, kFooter = 49, kChunkHead = 9;
    if (b.size() < kHeader)
        return b;
    put(0, 30);
    for (std::size_t at = kHeader; b.size() - at >= kChunkHead + 4;) {
        if (b.size() - at == kFooter) {
            put(at, at + 41);
            break;
        }
        std::uint64_t n = 0;
        for (int i = 0; i < 8; ++i)
            n |= std::uint64_t{b[at + 1 + static_cast<std::size_t>(i)]} << (8 * i);
        if (n > b.size() - at - kChunkHead - 4)
            break;
        const std::size_t end = at + kChunkHead + static_cast<std::size_t>(n);
        put(at, end);
        at = end + 4;
    }
    return b;
}

inline Bytes make_inverse_input(std::size_t index, std::uint32_t expected, ByteSpan params,
                                const std::vector<Bytes>& parts) {
    Bytes b;
    b.push_back(static_cast<std::uint8_t>(index));
    for (int i = 0; i < 3; ++i)
        b.push_back(static_cast<std::uint8_t>(expected >> (8 * i)));
    b.push_back(static_cast<std::uint8_t>(parts.size()));
    b.push_back(static_cast<std::uint8_t>(params.size()));
    b.push_back(static_cast<std::uint8_t>(params.size() >> 8));
    for (std::size_t p = 0; p + 1 < parts.size(); ++p)
        for (int i = 0; i < 3; ++i)
            b.push_back(static_cast<std::uint8_t>(parts[p].size() >> (8 * i)));
    b.insert(b.end(), params.begin(), params.end());
    for (const auto& p : parts)
        b.insert(b.end(), p.begin(), p.end());
    return b;
}

// Hint bytes forward mode passes to `e`: png-unfilter's image header (IHDR
// data, D-0058); none for the other transforms.
inline std::size_t hint_bytes(const MethodEntry& e) {
    return e.info.key == "png-unfilter" ? 13 : 0;
}

inline Bytes make_forward_input(std::size_t index, ByteSpan stream, ByteSpan hint = {}) {
    Bytes b{static_cast<std::uint8_t>(index | 0x80u)};
    b.insert(b.end(), hint.begin(), hint.end());
    b.insert(b.end(), stream.begin(), stream.end());
    return b;
}

} // namespace packer::fuzz
