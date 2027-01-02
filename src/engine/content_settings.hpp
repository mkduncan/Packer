// Settings that compressors have for kinds of content (D-0117): the bits that
// LZMA gives to a byte's place and to the byte before it, Brotli's mode for
// fonts and its distance codes, and the transforms that Kanzi puts before its
// own. What a block holds decides them, unless the profile gives a value.
#pragma once

#include "analysis/identify.hpp"
#include "registry/method.hpp"

#include <compare>
#include <cstdint>
#include <map>
#include <string>

namespace packer::engine {

// What a block holds, as far as such a setting depends on it.
struct Content {
    enum class Kind : std::uint8_t {
        general,
        text, // one byte or more for a character, as in UTF-8
        source,
        markup, // XML
        html,
        table, // as text
        utf16,
        dna,
        font,
        integers, // of `unit` bytes, as the next three
        reals,
        samples, // of sound
        pixels,
        x86,
        arm64,
        arm,
        thumb,
        powerpc,
        sparc,
        ia64,
        riscv,
    };
    Kind kind = Kind::general;
    std::uint8_t unit = 0;
    bool filtered = false; // a block filter has changed it

    auto operator<=>(const Content&) const = default;
};

Content content_of(const analysis::Classification& c);

// The content that makes up more than three quarters of the bytes: text when several kinds of it do so
// together, and otherwise the general one.
Content most_of(const std::map<Content, std::uint64_t>& bytes);

// What `content` is behind a block filter with these parameters.
Content behind(const Content& content, const MethodInfo& filter, const ParamValues& params);

// Gives the parameters of `codec` that leave their value to the content the values for `content`. Returns
// what it set and for what, as "text: lc 4, pb 0", or nothing when all keep their general values.
std::string settle_by_content(const BlockMethod& codec, ParamValues& params, const Content& content);

// The values that differ from the general ones, as "lc 4, pb 0".
std::string special_values(const MethodInfo& codec, const ParamValues& params);

} // namespace packer::engine
