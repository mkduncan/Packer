// Accessors for every compiled stream transform. The list in
// registry/registry.cpp is the single place where modules are registered.
#pragma once

#include "registry/method.hpp"

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace packer::transforms {

// DEFLATE reconstruction on the pinned reference zlib 1.3.1 (deflate_rebuild.cpp).
const StreamTransform& deflate_rebuild();
// Like its forward() when one stream table holds all DEFLATE streams of `input`.
// When they need more, nothing, and `sections` are the input in consecutive
// pieces, each with its own output (D-0112).
struct DeflateSection {
    std::uint64_t offset = 0, length = 0;
    TransformOutput out;
};
Result<std::optional<TransformOutput>> deflate_rebuild_sections(ByteSpan input, const TransformContext& ctx,
                                                                std::vector<DeflateSection>& sections);

// Lossless JPEG repacking with the pinned Brunsli decoder (jpeg_brunsli.cpp).
const StreamTransform& jpeg_brunsli();

// Lossless JPEG bitstream transcoding via ISO/IEC 18181 JPEG XL (jpeg_jxl.cpp).
const StreamTransform& jpeg_jxl();

// Container decomposition (container_split.cpp): a skeleton and separated
// pieces, interleaved again by the inverse.
const StreamTransform& container_split();

// BCJ2 x86 branch conversion from the LZMA SDK (bcj2.cpp): four parts, the
// 7z BCJ2 streams MAIN, CALL, JUMP, and RC.
const StreamTransform& bcj2_x86();

// PNG scanline unfiltering (png_unfilter.cpp): applies to inflated PNG image
// data with its image header as the hint (TransformContext::hint).
const StreamTransform& png_unfilter();

// bzip2 reconstruction on the pinned libbzip2 1.0.8 (bzip2_rebuild.cpp).
const StreamTransform& bzip2_rebuild();

// WAVE PCM samples as a FLAC stream (wav_flac.cpp): two parts, the file
// without its samples and the FLAC stream.
const StreamTransform& wav_flac();

// WAVE PCM samples as a TAK-X stream (wav_takx.cpp): two parts, the file
// without its samples and the TKX2 stream.
const StreamTransform& wav_takx();

// GIF image data as pixels (gif_rebuild.cpp): two parts, the file without the
// LZW codes of its images and one byte per pixel.
const StreamTransform& gif_rebuild();

// Base64 in a text, decoded (base64_split.cpp): the text without its long runs
// of Base64, and a part for each of them.
const StreamTransform& base64_split();
// Whether base64-split finds a run in `text`.
bool has_base64_run(ByteSpan text);

// Delimited text and JSON with a record in each line, stored by columns
// (column_split.cpp): the layout, the cells, and the lines that have none.
const StreamTransform& column_split();
// Whether column-split may apply to a text that begins with `head`.
bool has_columns(ByteSpan head, std::uint64_t file_size);

// Zstandard frame reconstruction on the pinned zstd 1.6.0 (zstd_rebuild.cpp).
const StreamTransform& zstd_rebuild();

// LZ4 frame reconstruction on the pinned lz4 1.10.0 (lz4_rebuild.cpp).
const StreamTransform& lz4_rebuild();

// XZ stream reconstruction on the pinned liblzma 5.8.4 (xz_rebuild.cpp).
const StreamTransform& xz_rebuild();

// Brotli stream reconstruction on the pinned brotli 1.2.1 (brotli_rebuild.cpp).
const StreamTransform& brotli_rebuild();

// Snappy framed stream reconstruction on the pinned snappy 1.3.1 (snappy_rebuild.cpp).
const StreamTransform& snappy_rebuild();

// LZMA1 / lzip / ZIP-14 stream reconstruction on the pinned liblzma 5.8.4 (lzma_rebuild.cpp).
const StreamTransform& lzma_rebuild();

// Lossless 2D MED + green spatial decorrelation, JPEG-LS, WebP VP8L, or JPEG XL Modular for
// BMP/TGA/PNM/hinted rasters (image_filter.cpp).
const StreamTransform& image_filter();

// Lossless WebP (VP8L) stream reconstruction on the pinned libwebp 1.6.0 (webp_rebuild.cpp).
const StreamTransform& webp_rebuild();

// Lossless JPEG XL stream reconstruction on the pinned libjxl 0.13.0 (jxl_rebuild.cpp).
const StreamTransform& jxl_rebuild();
struct Piece {
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
};
// Pieces a container offers for separation: regular TAR members, stored
// (method 0) ZIP entries, Debian package members, each at least 64 bytes, or
// ar members (object files in static libraries) of at least 512 bytes, sorted
// and disjoint.
struct ContainerLayout {
    std::string kind; // "TAR", "ZIP", "deb", "ar", "RPM", etc.
    std::vector<Piece> pieces;
    bool deflated_entries = false; // ZIP: entries compressed with DEFLATE remain in the skeleton
    // ZIP: ordered transforms to try on compressed entries remaining in the skeleton.
    std::vector<std::string_view> skeleton_transforms;
    // ar: the members are separated for sharing with identical streams (the
    // object files a library was built from), not for a transformation.
    bool for_deduplication = false;
};
std::optional<ContainerLayout> container_layout(ByteSpan input, const TransformContext* ctx = nullptr);
// The container-split output separating `pieces` (sorted, disjoint, within
// `input`) from the rest; pieces beyond the parameter limit stay in the
// skeleton.
Result<TransformOutput> container_split_output(ByteSpan input, std::span<const Piece> pieces);

// Raw DEFLATE body of `data` as the pinned encoder produces it (known-answer
// vectors and tests): level 1-9, mem_level 1-9, window_bits 9-15, strategy 0-4.
Result<Bytes> pinned_deflate(ByteSpan data, int level, int mem_level, int window_bits, int strategy);

// Per-buffer DEFLATE reconstruction accounting for benchmark reporting.
struct DeflateShare {
    std::uint64_t deflate_bytes_total = 0;         // compressed body bytes of streams >= kMinBody that shrink
    std::uint64_t deflate_bytes_rebuilt = 0;       // subset reproduced byte-for-byte by deflate-rebuild
    std::uint64_t deflate_bytes_skipped_small = 0; // compressed body bytes below kMinBody
    std::uint64_t deflate_streams_total = 0;
    std::uint64_t deflate_streams_rebuilt = 0;
};
// Scans `input` (PNG, gzip, ZIP, zlib) with the same matcher as deflate-rebuild
// and returns how many DEFLATE bytes were found and reproduced.
DeflateShare deflate_share(ByteSpan input, const TransformContext& ctx);

// Pinned Zstandard frame, LZ4 frame, and XZ stream writers (known-answer
// vectors, fuzz seeds, and tests).
Result<Bytes> pinned_zstd_frame(ByteSpan data, int level, bool content_size = true, bool checksum = false,
                                bool one_shot = true);
Result<Bytes> pinned_lz4_frame(ByteSpan data, int level, std::uint8_t bd = 0x70, bool linked = false,
                               bool block_checksum = false, bool content_size = false,
                               bool content_checksum = true);
Result<Bytes> pinned_xz_stream(ByteSpan data, int preset, bool extreme = false, std::uint8_t check = 4);
Result<Bytes> pinned_brotli_stream(ByteSpan data, int quality = 6, std::uint8_t lgwin = 22,
                                   std::uint8_t mode = 0, bool large_window = false, bool streamed = false);
Result<Bytes> pinned_snappy_framed(ByteSpan data, int level = 1, bool always_compressed = false);
Result<Bytes> pinned_lzip_member(ByteSpan data, int preset = 6, bool extreme = false);
Result<Bytes> pinned_lzma_alone(ByteSpan data, int preset = 6, bool extreme = false, bool known_size = false,
                                bool with_eopm = true);
Result<Bytes> pinned_webp_lossless(ByteSpan pixels, std::uint32_t width, std::uint32_t height,
                                   std::uint8_t channels, int preset = 6, bool exact = true);
Result<Bytes> pinned_jxl_lossless(ByteSpan pixels, std::uint32_t width, std::uint32_t height,
                                  std::uint8_t channels, std::uint8_t depth = 8, int effort = 7);

// Content fidelity (D-0069): `input`, a well-formed PNG file (signature,
// IHDR first, valid CRCs, one run of IDAT chunks holding a complete zlib
// stream that inflates to at most `max_inflated` bytes, IEND last with
// nothing after it), with its image data deflated again by the pinned zlib
// at level 6 (window 15, memLevel 8, default strategy) into one IDAT chunk
// and every other chunk unchanged; nothing when `input` is not such a file
// or is already in that form. The result is parsed again and its image
// data inflated and compared with the original's before it is returned.
std::optional<Bytes> png_reencode(ByteSpan input, std::uint64_t max_inflated);

// Content fidelity for single-member gzip files (D-0085, ContentOrigin kind 2):
// preserves header metadata, verifies CRC-32 and ISIZE, re-deflates the payload
// with the pinned zlib 1.3.1 at level 6, and verifies decoded-byte equality.
std::optional<Bytes> gzip_reencode(ByteSpan input, std::uint64_t max_inflated);

// Content fidelity for single-frame Zstandard files (D-0085, ContentOrigin
// kind 3): decompresses one dictionary-free Zstandard frame, re-compresses it
// with the pinned zstd 1.6.0 at level 3 (preserving checksum presence and
// recording content size), and verifies decoded-byte equality.
std::optional<Bytes> zstd_reencode(ByteSpan input, std::uint64_t max_decompressed);

// Content fidelity for single-stream bzip2 files (ContentOrigin kind 4):
// decompresses one bzip2 stream, re-compresses it with pinned libbzip2 1.0.8
// at block size 9, and verifies decoded-byte equality.
std::optional<Bytes> bzip2_reencode(ByteSpan input, std::uint64_t max_decompressed);

// Content fidelity for single-stream .xz files (ContentOrigin kind 5):
// decompresses one .xz stream, re-compresses it with pinned liblzma 5.8.4 at
// preset 6 (preserving the integrity check type), and verifies decoded-byte
// equality.
std::optional<Bytes> xz_reencode(ByteSpan input, std::uint64_t max_decompressed);

// Content fidelity for single-volume non-encrypted .zip archives (ContentOrigin
// kind 6): re-deflates method-8 entries with pinned zlib 1.3.1 at level 6
// (canonicalizing streaming data descriptors while preserving entry names,
// timestamps, attributes, extra fields, and comments) and verifies CRC-32 and
// decoded-byte equality of every entry.
std::optional<Bytes> zip_reencode(ByteSpan input, std::uint64_t max_inflated);

// Content fidelity for single-frame lossless WebP files (ContentOrigin kind 7):
// preserves RIFF/VP8X/ICCP/EXIF/XMP metadata, re-encodes RGBA pixels with
// pinned libwebp 1.6.0 at lossless preset 6 (exact=true), and verifies RGBA
// pixel and metadata equality.
std::optional<Bytes> webp_reencode(ByteSpan input, std::uint64_t max_decoded);

// Content fidelity for single-frame lossless sRGB JPEG XL files (ContentOrigin
// kind 8): preserves ISOBMFF metadata boxes, re-encodes 8/16-bit integer pixels
// with pinned libjxl 0.13.0 lossless modular at effort 7, and verifies pixel
// and metadata equality.
std::optional<Bytes> jxl_reencode(ByteSpan input, std::uint64_t max_decoded);

} // namespace packer::transforms
