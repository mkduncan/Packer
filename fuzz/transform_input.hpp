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
