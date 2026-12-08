// Shared lossless WebP (VP8L, RFC 9649) and JPEG XL (ISO/IEC 18181 Modular)
// pixel encoders, decoders, and bounded JxlMemoryManager helpers used by the
// image stream transforms and content-fidelity re-encoders.
#pragma once

#include "core/bytes.hpp"
#include "core/error.hpp"

#include <cstdint>
#include <optional>
#include <span>

namespace packer::transforms {

// 15-byte TransformContext::hint format passed from webp-rebuild / jxl-rebuild
// to image-filter when a compressed lossless image's pixel buffer is exposed:
//   bytes 0..3:  'P', 'K', 'R', 2
//   bytes 4..7:  width (LE32)
//   bytes 8..11: height (LE32)
//   byte 12:     channels (1..4)
//   byte 13:     bit depth (8 or 16)
//   byte 14:     flags (bit 0 = big-endian samples)
struct HintedRaster {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t channels = 0;
    std::uint8_t depth = 8;
    bool big_endian = false;
};

Bytes make_raster_hint(std::uint32_t width, std::uint32_t height, std::uint8_t channels,
                       std::uint8_t depth = 8, bool big_endian = false);
std::optional<HintedRaster> parse_raster_hint(ByteSpan hint);

// Encodes 8-bit 3-channel (RGB) or 4-channel (RGBA) pixels into a single-frame
// lossless WebP (RIFF WEBP VP8L) container using libwebp's lossless preset
// (0..9, or 10 for WebPConfigInit default method=4/quality=75) and exact RGB
// preservation flag. Returns empty on unsupported geometry or failure.
Bytes webp_lossless_encode(ByteSpan pixels, std::uint32_t width, std::uint32_t height, std::uint8_t channels,
                           int preset = 6, bool exact = true);

// Decodes a lossless WebP (VP8L) stream into `expected_bytes` of 8-bit RGB
// (`channels == 3`) or RGBA (`channels == 4`) pixels after checking dimensions
// and format before allocation.
Result<Bytes> webp_lossless_decode(ByteSpan stream, std::uint32_t width, std::uint32_t height,
                                   std::uint8_t channels, std::uint64_t expected_bytes);

// Encodes 8-bit or 16-bit 1/2/3/4-channel integer pixels into a lossless
// JPEG XL (ISO/IEC 18181 Modular) stream at effort 1..9 (bare FF 0A codestream
// for 8-bit, or minimal level-10 ISOBMFF container for >12-bit samples).
Bytes jxl_lossless_encode(ByteSpan pixels, std::uint32_t width, std::uint32_t height, std::uint8_t channels,
                          std::uint8_t depth, bool big_endian = false, int effort = 7);

// Extracts the single bare FF 0A codestream slice from either a bare JPEG XL
// codestream or a well-formed ISOBMFF JXL container with one jxlc box; returns
// an empty span otherwise.
ByteSpan jxl_codestream_of(ByteSpan stream);

// Decodes a lossless JPEG XL stream into `expected_bytes` of 8-bit or
// 16-bit 1/2/3/4-channel integer pixels under a bounded memory manager.
Result<Bytes> jxl_lossless_decode(ByteSpan stream, std::uint32_t width, std::uint32_t height,
                                  std::uint8_t channels, std::uint8_t depth, bool big_endian,
                                  std::uint64_t expected_bytes);

// Verifies a JPEG-LS codestream ends at its first EOI marker (FF D9) with no
// trailing bytes (CharLS stops at EOI without checking remaining input).
bool jls_ends_at_eoi(ByteSpan s);

} // namespace packer::transforms
