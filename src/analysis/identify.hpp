// Format identification and content inspection (D-0005).
//
// Classification is content-first: signatures are confirmed by structural
// validators where the format allows it, text is recognized by its byte
// statistics, and the filename extension is used only as a hint when the
// content is inconclusive (a disagreement is recorded). The classifier reads
// at most kHeadBytes from the start of the file (in a text it looks for Base64
// up to kBase64HeadBytes) and does work linear in that amount, so both bytes
// read and time are bounded per file.
//
// Identification is advisory: it orders and filters compression candidates
// and groups similar content into blocks. Every representation chosen from it
// is verified before commit, so a wrong classification can cost compression
// ratio but never correctness.
#pragma once

#include "core/bytes.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace packer::analysis {

// Bytes from the start of a file that classify() may inspect.
inline constexpr std::size_t kHeadBytes = std::size_t{64} * 1024;
// Base64 is looked for in so much of a text.
inline constexpr std::size_t kBase64HeadBytes = std::size_t{1} << 20;

enum class Category : std::uint8_t {
    text,        // plain text in any common encoding
    source_code, // program source and scripts
    structured,  // JSON, XML, CSV, YAML, HTML and similar markup
    document,    // PDF, office documents, PostScript, RTF
    image,
    audio,
    video,
    archive,    // multi-file containers (ZIP, 7z, TAR, ...)
    compressed, // single-stream compression (gzip, xz, zstd, ...)
    executable, // programs, libraries, object and byte code
    database,
    scientific, // numerical and scientific data formats
    firmware,   // firmware images and binary resources (fonts, device trees)
    binary,     // unidentified binary data
};
std::string_view category_name(Category c) noexcept;

enum class Confidence : std::uint8_t {
    hint,   // filename extension only
    low,    // weak signature (few bytes) or statistical guess
    medium, // signature matched, structure not checked or partly checked
    high,   // signature and structural validation agree
};
std::string_view confidence_name(Confidence c) noexcept;

enum class Compressibility : std::uint8_t { high, medium, low, none };
std::string_view compressibility_name(Compressibility c) noexcept;

enum class Risk : std::uint8_t { low, medium, high };
std::string_view risk_name(Risk r) noexcept;

// Structured classification record.
struct Classification {
    std::string format = "unknown";      // stable key, e.g. "png", "text", "pe", "docx"
    std::string base_format = "unknown"; // detector key before signature/extension refinement (e.g. "ooxml")
    std::string description = "Unidentified binary data";
    std::string mime = "application/octet-stream";
    Category category = Category::binary;
    Confidence confidence = Confidence::low;
    std::string evidence;                            // what matched, e.g. "signature at 0; IHDR CRC valid"
    std::string structure;                           // structural composition, e.g. "PNG chunks"
    std::string existing_compression;                // "none", "deflate", "lossy (JPEG)", ...
    std::vector<std::string> recommended_transforms; // transformation names (see transform_status)
    std::vector<std::string> candidate_codecs;       // codec keys in suggested order
    double entropy = 0;                              // order-0 bits per byte over the inspected bytes
    std::uint64_t inspected_bytes = 0;
    Compressibility compressibility = Compressibility::medium;
    double estimated_ratio = 1.0; // heuristic compressed/raw for general-purpose coding
    Risk risk = Risk::low;
    std::string risk_reason;
    bool extension_mismatch = false; // content contradicts the extension's usual format
    bool text_content = false;       // the format was found in text (its content group is "text")
    bool bulk = false;               // inflated to many times its document's size (set by Decomposer)
    // What plain data is made of, where the format says so, and the bytes of one of them; else none and 0.
    // A text that its name alone calls a table, because its rows differ, has cells.
    enum class Unit : std::uint8_t { none, utf16, cell, integer, real, sample, pixel };
    Unit unit = Unit::none;
    std::uint8_t unit_bytes = 0;
};

// Classifies a file from its first bytes (at most kHeadBytes are used, and in a
// text at most kBase64HeadBytes to find Base64), its total size, and its name
// (used only for extension hints).
Classification classify(ByteSpan head, std::uint64_t file_size, std::string_view name);

// Order-0 Shannon entropy in bits per byte (0 for empty input).
double entropy(ByteSpan data) noexcept;

// Coarse content group used to place similar content in the same solid
// block: "text", "executable", "object" (COFF object files and static
// libraries), "compressed" (already compressed or encoded media), "mixed"
// (formats such as TIFF and DICOM that hold compressed or plain data, from
// 64 KiB and when their bytes are not those of compressed data), "pixels"
// (palette indices of pictures), "columns" (the cells of tables, column by
// column), or "binary".
std::string_view content_group(const Classification& c) noexcept;

// Whether a content group holds text.
bool holds_text(std::string_view content_group) noexcept;

// The classification of palette indices that a transform unpacked: nothing in
// the bytes themselves shows what they are.
Classification pixel_classification();

// Codec preference order for a content group / optimizer lane; shared between
// Classification::candidate_codecs and the block optimizer.
std::span<const std::string_view> codec_preference(std::string_view content_group) noexcept;

// The registered method that implements a recommended transformation name
// ("deflate-recompress" -> "deflate-rebuild"); the name itself otherwise.
std::string_view transform_method(std::string_view recommendation) noexcept;

// Availability of a recommended transformation in this build: the registry
// transform that implements it, or the phase/limitation that provides it.
std::string transform_status(std::string_view transform);

} // namespace packer::analysis
