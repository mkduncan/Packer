#include "core/unicode.hpp"

#include <cstdint>
#include <type_traits>

namespace packer::unicode {
namespace {

// Decodes one generalized UTF-8 sequence at s[i]. Returns the code point and
// advances i, or returns -1 (and advances by one byte) for malformed input.
// Surrogate code points are returned as-is; callers decide whether to accept.
long decode_one(std::string_view s, std::size_t& i) noexcept {
    const auto b0 = static_cast<std::uint8_t>(s[i]);
    if (b0 < 0x80) {
        ++i;
        return b0;
    }
    int n = 0;
    long cp = 0;
    long min = 0;
    if ((b0 & 0xE0) == 0xC0) {
        n = 1;
        cp = b0 & 0x1F;
        min = 0x80;
    } else if ((b0 & 0xF0) == 0xE0) {
        n = 2;
        cp = b0 & 0x0F;
        min = 0x800;
    } else if ((b0 & 0xF8) == 0xF0) {
        n = 3;
        cp = b0 & 0x07;
        min = 0x10000;
    } else {
        ++i;
        return -1;
    }
    if (s.size() - i < static_cast<std::size_t>(n) + 1) {
        ++i;
        return -1;
    }
    for (int k = 1; k <= n; ++k) {
        const auto b = static_cast<std::uint8_t>(s[i + static_cast<std::size_t>(k)]);
        if ((b & 0xC0) != 0x80) {
            ++i;
            return -1;
        }
        cp = (cp << 6) | (b & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF) {
        ++i;
        return -1;
    }
    i += static_cast<std::size_t>(n) + 1;
    return cp;
}

bool is_surrogate(long cp) noexcept {
    return cp >= 0xD800 && cp <= 0xDFFF;
}

void append_utf8(std::string& out, long cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

} // namespace

bool is_valid_utf8(std::string_view s) noexcept {
    std::size_t i = 0;
    while (i < s.size()) {
        const long cp = decode_one(s, i);
        if (cp < 0 || is_surrogate(cp))
            return false;
    }
    return true;
}

bool is_valid_wtf8(std::string_view s) noexcept {
    std::size_t i = 0;
    long prev = -1;
    while (i < s.size()) {
        const long cp = decode_one(s, i);
        if (cp < 0)
            return false;
        // WTF-8 forbids an encoded surrogate pair (it must be a 4-byte sequence).
        if (prev >= 0xD800 && prev <= 0xDBFF && cp >= 0xDC00 && cp <= 0xDFFF)
            return false;
        prev = cp;
    }
    return true;
}

std::string to_display_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const long cp = decode_one(s, i);
        append_utf8(out, (cp < 0 || is_surrogate(cp)) ? 0xFFFD : cp);
    }
    return out;
}

std::wstring wtf8_to_wide(std::string_view s) {
    std::wstring w;
    w.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        long cp = decode_one(s, i);
        if (cp < 0)
            cp = 0xFFFD;
        if constexpr (sizeof(wchar_t) == 2) {
            if (cp >= 0x10000) {
                cp -= 0x10000;
                w.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
                w.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
            } else {
                w.push_back(static_cast<wchar_t>(cp));
            }
        } else {
            w.push_back(static_cast<wchar_t>(cp));
        }
    }
    return w;
}

std::string wide_to_wtf8(std::wstring_view w) {
    std::string out;
    out.reserve(w.size());
    for (std::size_t i = 0; i < w.size(); ++i) {
        if constexpr (sizeof(wchar_t) == 2) {
            long cp = static_cast<std::uint16_t>(w[i]);
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < w.size()) {
                const long lo = static_cast<std::uint16_t>(w[i + 1]);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    ++i;
                }
            }
            append_utf8(out, cp);
        } else {
            const auto u = static_cast<std::uint32_t>(static_cast<std::make_unsigned_t<wchar_t>>(w[i]));
            append_utf8(out, u <= 0x10FFFFu ? static_cast<long>(u) : 0xFFFDL);
        }
    }
    return out;
}

bool has_unpaired_surrogate(std::wstring_view w) noexcept {
    if constexpr (sizeof(wchar_t) == 2) {
        for (std::size_t i = 0; i < w.size(); ++i) {
            const auto c = static_cast<std::uint16_t>(static_cast<std::make_unsigned_t<wchar_t>>(w[i]));
            if (c >= 0xD800 && c <= 0xDBFF) {
                if (i + 1 < w.size()) {
                    const auto lo =
                        static_cast<std::uint16_t>(static_cast<std::make_unsigned_t<wchar_t>>(w[i + 1]));
                    if (lo >= 0xDC00 && lo <= 0xDFFF) {
                        ++i;
                        continue;
                    }
                }
                return true;
            }
            if (c >= 0xDC00 && c <= 0xDFFF)
                return true;
        }
        return false;
    } else {
        for (const wchar_t wc : w) {
            const auto u = static_cast<std::uint32_t>(static_cast<std::make_unsigned_t<wchar_t>>(wc));
            if (u >= 0xD800u && u <= 0xDFFFu)
                return true;
        }
        return false;
    }
}

std::string bytes_to_escaped_wtf8(std::string_view bytes) {
    std::string out;
    out.reserve(bytes.size());
    std::size_t i = 0;
    while (i < bytes.size()) {
        const std::size_t start = i;
        const long cp = decode_one(bytes, i);
        if (cp < 0 || is_surrogate(cp)) {
            for (std::size_t k = start; k < i; ++k)
                append_utf8(out, 0xDC00 + static_cast<std::uint8_t>(bytes[k]));
        } else {
            append_utf8(out, cp);
        }
    }
    return out;
}

std::string escaped_wtf8_to_bytes(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t start = i;
        const long cp = decode_one(s, i);
        if (cp >= 0xDC80 && cp <= 0xDCFF) {
            out.push_back(static_cast<char>(cp - 0xDC00));
        } else {
            out.append(s.substr(start, i - start));
        }
    }
    return out;
}

} // namespace packer::unicode
