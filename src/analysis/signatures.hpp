// Signature database (D-0073): content signatures and text formats that
// extend the hand-written detectors in identify.cpp.
//
// A signature is a set of clauses that must all match the first bytes of a
// file: "offset=hex" (the bytes at exactly that offset) or
// "offset~end=hex" (the bytes anywhere in [offset, end)), separated by
// ';'. Hex is lowercase byte pairs; "??" matches any byte. A signature
// with a parent ("refines") is tried only after the hand-written detector
// that reports that key matched, and then names the format more exactly.
// A text format is chosen by extension once the content was found to be
// text (or JSON, or XML). Extensions alone are only a hint.
#pragma once

#include "analysis/identify.hpp"

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace packer::analysis {

struct Signature {
    std::string_view key, description, mime;
    Category category;
    std::string_view compression; // what the content already uses ("none", "deflate", ...)
    std::string_view extensions;  // space-separated, lowercase, without dots
    std::string_view refines;     // key of the hand-written result this refines; empty if standalone
    std::string_view pattern;     // clauses, see above
    Confidence confidence;
};

struct TextFormat {
    std::string_view key, description, mime;
    Category category;
    std::string_view content;    // "text", "json", or "xml"
    std::string_view extensions; // space-separated, lowercase, without dots
};

std::span<const Signature> signatures() noexcept;
std::span<const TextFormat> text_formats() noexcept;

// Whether a signature's pattern is well formed (every entry is checked by
// the tests; a malformed one is never matched).
bool pattern_valid(std::string_view pattern);

// The most specific signature with this parent ("" for standalone ones)
// whose clauses all match `head`; specificity is the number of fixed bytes.
// When `head_is_text`, signatures of fewer than 8 fixed bytes that are all
// printable text are skipped: text that merely begins with such a magic
// ("DOS", "MAC ") stays text.
const Signature* match_signature(ByteSpan head, std::string_view parent, bool head_is_text = false);

// Whether `head_is_text` makes match_signature skip this signature.
bool textual_signature(const Signature& s);

// The text format with this extension for content of this kind.
const TextFormat* text_format_for(std::string_view ext, std::string_view content);

// The standalone signature whose extension list alone names `ext`, for
// hints when the content matched nothing.
const Signature* signature_for_extension(std::string_view ext);

// Places every clause's bytes at its offset into `base` (extended with
// `fill` as needed); for tests and fuzz seeds.
Bytes apply_pattern(Bytes base, std::string_view pattern, std::uint8_t fill = 0);

// Every format the classifier can report.
struct FormatInfo {
    std::string key, description;
    Category category;
    std::string basis; // "detector", "signature", "refinement", or "text by extension"
    std::string extensions;
};
std::vector<FormatInfo> known_formats();

} // namespace packer::analysis
