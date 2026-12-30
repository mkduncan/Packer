// Permanent method identifiers. An identifier is never
// reused for a different bitstream format, and a retired identifier stays
// reserved forever. Ranges:
//   0x0000-0x003F  block codecs
//   0x0040-0x007F  block filters
//   0x0080-0x00FF  stream transforms (precompression / repacking)
//   0x0100-0x3FFF  reserved for future standard methods
//   0x4000-0x7FFF  experimental methods (never in the Preservation profile)
//   0x8000-0xFFFF  private use (never produced by official builds)
// docs/format/format-v1.md mirrors this table.
#pragma once

#include <cstdint>

namespace packer::method_id {

// Codecs
inline constexpr std::uint16_t store = 0x0000;
inline constexpr std::uint16_t zstd = 0x0001;
inline constexpr std::uint16_t lz4 = 0x0002;
inline constexpr std::uint16_t brotli = 0x0003;
inline constexpr std::uint16_t lzma2 = 0x0004;
inline constexpr std::uint16_t deflate = 0x0005;
inline constexpr std::uint16_t snappy = 0x0006;
inline constexpr std::uint16_t bsc = 0x0007;
inline constexpr std::uint16_t bzip2 = 0x0008;
inline constexpr std::uint16_t ppmd = 0x0009;
inline constexpr std::uint16_t zpaq = 0x000A;
inline constexpr std::uint16_t bzip3_reserved = 0x000B; // not compiled (LGPL)
inline constexpr std::uint16_t deflate64 = 0x000C;
inline constexpr std::uint16_t zopfli = 0x000D; // raw DEFLATE from the Zopfli encoder
inline constexpr std::uint16_t lzfse = 0x000E;
inline constexpr std::uint16_t kanzi = 0x000F;
inline constexpr std::uint16_t lzma = 0x0010; // raw LZMA1 with 5-byte properties header + EOPM

// Filters
inline constexpr std::uint16_t delta = 0x0040;
inline constexpr std::uint16_t byte_shuffle = 0x0041;
inline constexpr std::uint16_t bit_shuffle = 0x0042;
inline constexpr std::uint16_t bcj_x86 = 0x0043;
inline constexpr std::uint16_t bcj_arm = 0x0044;
inline constexpr std::uint16_t bcj_armthumb = 0x0045;
inline constexpr std::uint16_t bcj_arm64 = 0x0046;
inline constexpr std::uint16_t bcj_riscv = 0x0047;
inline constexpr std::uint16_t rle = 0x0048;
inline constexpr std::uint16_t delta_of_delta = 0x0049;
inline constexpr std::uint16_t xor_delta = 0x004A;
inline constexpr std::uint16_t int_delta = 0x004B;
inline constexpr std::uint16_t bcj_ppc = 0x004C;
inline constexpr std::uint16_t bcj_sparc = 0x004D;
inline constexpr std::uint16_t bcj_ia64 = 0x004E;
inline constexpr std::uint16_t endian_swap = 0x004F;

// Stream transforms
inline constexpr std::uint16_t deflate_rebuild = 0x0080;   // reference-zlib exact reconstruction
inline constexpr std::uint16_t preflate_reserved = 0x0081; // diff-based DEFLATE reconstruction
inline constexpr std::uint16_t jpeg_brunsli = 0x0082;      // Brunsli lossless JPEG repacking
inline constexpr std::uint16_t jpeg_jxl = 0x0083;          // ISO/IEC 18181 JPEG XL lossless JPEG transcoding
inline constexpr std::uint16_t jpeg_jxl_reserved = jpeg_jxl;
inline constexpr std::uint16_t mp3_packmp3_reserved = 0x0084;  // not compiled (LGPL)
inline constexpr std::uint16_t jpeg_packjpg_reserved = 0x0085; // not compiled (LGPL)
inline constexpr std::uint16_t container_split = 0x0086;       // structural decomposition
inline constexpr std::uint16_t bcj2_x86 = 0x0087;              // BCJ2 x86 branch conversion (four streams)
inline constexpr std::uint16_t png_unfilter = 0x0088;          // PNG scanline unfiltering
inline constexpr std::uint16_t bzip2_rebuild = 0x0089;         // libbzip2 exact reconstruction
inline constexpr std::uint16_t wav_flac = 0x008A;              // WAVE PCM samples as FLAC
inline constexpr std::uint16_t zstd_rebuild = 0x008B;          // reference-zstd exact frame reconstruction
inline constexpr std::uint16_t lz4_rebuild = 0x008C;           // reference-lz4 exact frame reconstruction
inline constexpr std::uint16_t xz_rebuild = 0x008D;            // liblzma exact .xz stream reconstruction
inline constexpr std::uint16_t brotli_rebuild = 0x008E;        // reference-brotli exact stream reconstruction
inline constexpr std::uint16_t snappy_rebuild = 0x008F;        // snappy framed exact stream reconstruction
inline constexpr std::uint16_t lzma_rebuild = 0x0090; // liblzma exact .lz / .lzma / ZIP-14 reconstruction
inline constexpr std::uint16_t image_filter = 0x0091; // BMP/TGA/PNM/hinted raster spatial decorrelation
inline constexpr std::uint16_t webp_rebuild = 0x0092; // libwebp exact lossless VP8L stream reconstruction
inline constexpr std::uint16_t jxl_rebuild = 0x0093;  // libjxl exact lossless JPEG XL stream reconstruction
inline constexpr std::uint16_t wav_takx_reserved = 0x0094; // not in a release (D-0099)
inline constexpr std::uint16_t gif_rebuild = 0x0095;       // GIF image data as pixels
inline constexpr std::uint16_t base64_split = 0x0096;      // Base64 runs in a text, decoded
inline constexpr std::uint16_t column_split = 0x0097;      // delimited text and JSON lines by columns

inline constexpr std::uint16_t experimental_first = 0x4000;
inline constexpr std::uint16_t private_first = 0x8000;

} // namespace packer::method_id
