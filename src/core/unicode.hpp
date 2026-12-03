// UTF-8 everywhere internally (Section 3). Windows names that contain unpaired
// UTF-16 surrogates are carried as WTF-8 (generalised UTF-8 that may encode
// surrogate code points), which converts back to the identical UTF-16 code
// units; POSIX names that are not valid UTF-8 are carried as raw bytes.
#pragma once

#include <string>
#include <string_view>

namespace packer::unicode {

bool is_valid_utf8(std::string_view s) noexcept;
// True when `s` is well-formed WTF-8 (UTF-8 that may contain lone surrogates).
bool is_valid_wtf8(std::string_view s) noexcept;
// Replaces malformed sequences and surrogate code points with U+FFFD.
std::string to_display_utf8(std::string_view s);

std::wstring wtf8_to_wide(std::string_view s);
std::string wide_to_wtf8(std::wstring_view w);
// True when the wide string contains an unpaired surrogate.
bool has_unpaired_surrogate(std::wstring_view w) noexcept;

// Maps arbitrary bytes to WTF-8: valid UTF-8 sequences are kept; every byte of
// an invalid sequence becomes the lone surrogate U+DC00+byte ("surrogate
// escape"), which is lossless and reversible with escaped_wtf8_to_bytes.
std::string bytes_to_escaped_wtf8(std::string_view bytes);
std::string escaped_wtf8_to_bytes(std::string_view s);

} // namespace packer::unicode
