#include "engine/content_settings.hpp"

#include <algorithm>
#include <format>
#include <optional>
#include <span>
#include <string_view>

namespace packer::engine {
namespace {

using Kind = Content::Kind;

std::string name_of(const Content& c) {
    switch (c.kind) {
    case Kind::text:
        return "text";
    case Kind::source:
        return "source code";
    case Kind::markup:
        return "XML";
    case Kind::html:
        return "HTML";
    case Kind::table:
        return "tables in text";
    case Kind::utf16:
        return "UTF-16 text";
    case Kind::dna:
        return "DNA";
    case Kind::font:
        return "fonts";
    case Kind::integers:
        return std::format("{}-byte integers", c.unit);
    case Kind::reals:
        return std::format("{}-byte floating-point numbers", c.unit);
    case Kind::samples:
        return std::format("{}-byte samples", c.unit);
    case Kind::pixels:
        return std::format("{}-byte pixels", c.unit);
    case Kind::x86:
        return "x86 code";
    case Kind::arm64:
        return "ARM64 code";
    case Kind::arm:
        return "ARM code";
    case Kind::thumb:
        return "ARM Thumb code";
    case Kind::powerpc:
        return "PowerPC code";
    case Kind::sparc:
        return "SPARC code";
    case Kind::ia64:
        return "IA-64 code";
    case Kind::riscv:
        return "RISC-V code";
    case Kind::general:
        break;
    }
    return "general";
}

bool is_text(Kind k) {
    return k == Kind::text || k == Kind::source || k == Kind::markup || k == Kind::html || k == Kind::table;
}

struct CodeFilter {
    std::string_view key;
    Kind kind;
};
constexpr CodeFilter kCodeFilters[] = {
    {"bcj2-x86", Kind::x86},    {"bcj-x86", Kind::x86},        {"bcj-arm64", Kind::arm64},
    {"bcj-arm", Kind::arm},     {"bcj-armthumb", Kind::thumb}, {"bcj-ppc", Kind::powerpc},
    {"bcj-sparc", Kind::sparc}, {"bcj-ia64", Kind::ia64},      {"bcj-riscv", Kind::riscv},
};

std::optional<Kind> code_behind(std::string_view filter) {
    for (const CodeFilter& f : kCodeFilters)
        if (f.key == filter)
            return f.kind;
    return std::nullopt;
}

struct Value {
    std::string_view key;
    std::int64_t value;
};

// The settings of the LZMA codecs for a kind of content; empty for the general ones (lc 3, lp 0, pb 2).
std::span<const Value> lzma_settings(const Content& c) {
    static constexpr Value text[] = {{"lc", 4}, {"lp", 0}, {"pb", 0}};
    static constexpr Value tags[] = {{"lc", 3}, {"lp", 0}, {"pb", 0}};
    static constexpr Value cells[] = {{"lc", 4}, {"lp", 0}, {"pb", 1}};
    static constexpr Value font[] = {{"lc", 3}, {"lp", 0}, {"pb", 1}};
    static constexpr Value wide[] = {{"lc", 4}, {"lp", 0}, {"pb", 2}};
    static constexpr Value words[] = {{"lc", 2}, {"lp", 2}, {"pb", 2}};
    static constexpr Value halves[] = {{"lc", 3}, {"lp", 1}, {"pb", 1}};
    static constexpr Value bundles[] = {{"lc", 0}, {"lp", 4}, {"pb", 4}};
    static constexpr Value shorts[] = {{"lc", 1}, {"lp", 1}, {"pb", 1}};
    static constexpr Value sound[] = {{"lc", 0}, {"lp", 1}, {"pb", 1}};
    static constexpr Value integers[] = {{"lc", 1}, {"lp", 2}, {"pb", 1}};
    static constexpr Value differences[] = {{"lc", 2}, {"lp", 1}, {"pb", 2}};
    static constexpr Value reals[] = {{"lc", 0}, {"lp", 4}, {"pb", 3}};
    switch (c.kind) {
    case Kind::text:
    case Kind::source:
        return text;
    case Kind::markup:
    case Kind::html:
        return tags;
    case Kind::table:
        return cells;
    case Kind::font:
        return font;
    case Kind::x86:
        return wide;
    case Kind::arm64:
    case Kind::arm:
    case Kind::powerpc:
    case Kind::sparc:
        return words;
    case Kind::thumb:
    case Kind::riscv:
        return halves;
    case Kind::ia64:
        return bundles;
    case Kind::integers:
        if (c.unit == 2)
            return shorts;
        if (c.unit == 4 || c.unit == 8)
            return c.filtered ? differences : integers;
        break;
    case Kind::reals:
        return c.unit == 4 || c.unit == 8 ? reals : std::span<const Value>();
    case Kind::samples:
        // Behind a filter 4 is the distance to the sample before of the same side.
        return c.unit == 2 || (c.filtered && c.unit == 4) ? sound : std::span<const Value>();
    case Kind::pixels:
        return c.unit == 3 ? text : c.unit == 4 ? wide : std::span<const Value>();
    case Kind::utf16:
    case Kind::dna:
    case Kind::general:
        break;
    }
    return {};
}

// Brotli from quality 10 on finds the distance codes itself. Where it starts depends on the mode, and from
// that for fonts it finds better ones for values of four bytes and for code, but not for fonts (D-0117).
std::span<const Value> brotli_settings(const Content& c, std::int64_t quality) {
    static constexpr Value font[] = {{"mode", 2}};
    static constexpr Value halves[] = {{"npostfix", 1}};
    static constexpr Value words[] = {{"npostfix", 2}};
    static constexpr Value doubles[] = {{"npostfix", 3}};
    static constexpr Value rows[] = {{"npostfix", 3}, {"ndirect", 120}};
    if (quality < 4)
        return {};
    const bool finds = quality >= 10;
    const auto from_fonts = [&](bool at_10, bool at_11) {
        return (quality == 10 ? at_10 : at_11) ? std::span<const Value>(font) : std::span<const Value>();
    };
    switch (c.kind) {
    case Kind::font:
        return finds ? std::span<const Value>() : font;
    case Kind::arm:
    case Kind::powerpc:
    case Kind::sparc:
        return finds ? from_fonts(true, true) : words;
    case Kind::thumb:
        return finds ? from_fonts(false, true) : words;
    case Kind::arm64:
    case Kind::ia64:
        return finds ? from_fonts(true, true) : doubles;
    case Kind::riscv:
        return finds ? from_fonts(true, false) : doubles;
    case Kind::x86:
        return finds ? from_fonts(true, false) : std::span<const Value>();
    case Kind::utf16:
        return finds ? std::span<const Value>() : halves;
    case Kind::integers:
    case Kind::reals:
    case Kind::pixels:
        if (c.unit == 2)
            return finds ? std::span<const Value>() : halves;
        if (c.unit == 4)
            return finds ? from_fonts(true, true) : rows;
        if (c.unit == 8)
            return finds ? from_fonts(false, c.kind == Kind::reals) : rows;
        break;
    case Kind::text:
    case Kind::source:
    case Kind::markup:
    case Kind::html:
    case Kind::table:
    case Kind::dna:
    case Kind::samples:
    case Kind::general:
        break;
    }
    return {};
}

// The chain of transforms that made such content smaller than the level's own, for levels 1 to 7 (D-0117).
std::string_view kanzi_contents(const Content& c) {
    constexpr std::string_view general = "1111111";
    switch (c.kind) {
    case Kind::text:
        return "2211112";
    case Kind::source:
    case Kind::html:
        return "2211666";
    case Kind::markup:
        return "2211212";
    case Kind::table:
        return "2211111";
    case Kind::utf16:
        return "2211211";
    case Kind::dna:
        return "5116555";
    case Kind::font:
        return "1166666";
    case Kind::x86:
        return c.filtered ? "1116666" : "3331333";
    case Kind::arm64:
        return c.filtered ? "1111666" : "3331333";
    case Kind::powerpc:
        return c.filtered ? "1116666" : "1116616";
    case Kind::sparc:
        return c.filtered ? "1116666" : "1116116";
    case Kind::ia64:
        return "1116666";
    case Kind::riscv:
        return "1116116";
    case Kind::arm:
        return c.filtered ? "1111166" : "1116616";
    case Kind::thumb:
        return "1111116";
    default:
        break;
    }
    // Behind a filter Kanzi's transforms find nothing in numbers, sound, and pictures.
    if (c.filtered)
        return general;
    switch (c.kind) {
    case Kind::integers:
        return c.unit == 2 ? "4411116" : c.unit == 4 ? "4166666" : c.unit == 8 ? "4166661" : general;
    case Kind::reals:
        return c.unit == 4 ? "4411444" : c.unit == 8 ? "1166661" : general;
    case Kind::samples:
        return c.unit == 2 ? "4411444" : c.unit == 3 ? "1411411" : general;
    case Kind::pixels:
        return c.unit == 3 ? "4411444" : c.unit == 4 ? "4444666" : general;
    default:
        return general;
    }
}

std::span<const Value> kanzi_settings(const Content& c, std::int64_t level) {
    static constexpr Value contents[] = {{"content", 1}, {"content", 2}, {"content", 3},
                                         {"content", 4}, {"content", 5}, {"content", 6}};
    if (level < 1 || level > 7)
        return {};
    const auto content =
        static_cast<std::size_t>(kanzi_contents(c)[static_cast<std::size_t>(level - 1)] - '0');
    return content == 1 ? std::span<const Value>() : std::span(contents).subspan(content - 1, 1);
}

// "font (WOFF 2.0)" -> "font"
std::string value_text(const ParamSpec& spec, std::int64_t v) {
    if (v < 0 || static_cast<std::size_t>(v) >= spec.choices.size())
        return std::format("{} {}", spec.key, v);
    const std::string_view name = spec.choices[static_cast<std::size_t>(v)];
    return std::format("{} {}", spec.key, name.substr(0, name.find(" (")));
}

} // namespace

Content content_of(const analysis::Classification& c) {
    if (c.format == "fasta")
        return {Kind::dna, 0};
    if (analysis::holds_text(analysis::content_group(c))) {
        const std::string_view f = c.base_format;
        return {c.unit == analysis::Classification::Unit::utf16 ? Kind::utf16
                : c.category == analysis::Category::source_code ? Kind::source
                : f == "html"                                   ? Kind::html
                : f == "xml" || f == "svg"                      ? Kind::markup
                : f == "csv" || f == "tsv" || f == "json" || f == "columns" ||
                        c.unit == analysis::Classification::Unit::cell
                    ? Kind::table
                    : Kind::text,
                0};
    }
    if (c.format == "font" || c.format == "ttc")
        return {Kind::font, 0};
    for (const std::string& t : c.recommended_transforms)
        if (const auto machine = code_behind(t))
            return {*machine, 0};
    if (c.unit_bytes < 2)
        return {};
    switch (c.unit) {
    case analysis::Classification::Unit::integer:
        return {Kind::integers, c.unit_bytes};
    case analysis::Classification::Unit::real:
        return {Kind::reals, c.unit_bytes};
    case analysis::Classification::Unit::sample:
        return {Kind::samples, c.unit_bytes};
    case analysis::Classification::Unit::pixel:
        return {Kind::pixels, c.unit_bytes};
    case analysis::Classification::Unit::utf16:
    case analysis::Classification::Unit::cell:
    case analysis::Classification::Unit::none:
        break;
    }
    return {};
}

Content most_of(const std::map<Content, std::uint64_t>& bytes) {
    std::uint64_t all = 0, text = 0;
    for (const auto& [content, n] : bytes) {
        all += n;
        text += is_text(content.kind) ? n : 0;
    }
    for (const auto& [content, n] : bytes)
        if (n > all / 4 * 3)
            return content;
    return text > all / 4 * 3 ? Content{Kind::text} : Content{};
}

Content behind(const Content& content, const MethodInfo& filter, const ParamValues& params) {
    Content c = content;
    c.filtered = true;
    if (const auto machine = code_behind(filter.key)) {
        c.kind = *machine;
        c.unit = 0;
    } else if (filter.key == "byte-shuffle" || filter.key == "bit-shuffle") {
        c.kind = Kind::general; // the bytes of a value, or its bits, are far from each other
        c.unit = 0;
    } else if (!params.empty() &&
               (filter.key == "delta" || filter.key == "xor-delta" || filter.key == "int-delta" ||
                filter.key == "delta-of-delta" || filter.key == "endian-swap")) {
        if (c.kind != Kind::reals && c.kind != Kind::samples && c.kind != Kind::pixels)
            c.kind = Kind::integers;
        c.unit = static_cast<std::uint8_t>(params[0]);
    }
    return c;
}

std::string settle_by_content(const BlockMethod& codec, ParamValues& params, const Content& content) {
    const MethodInfo& info = codec.info();
    const auto settings = info.key == "lzma2" || info.key == "lzma" ? lzma_settings(content)
                          : info.key == "brotli"                    ? brotli_settings(content, params[0])
                          : info.key == "kanzi"                     ? kanzi_settings(content, params[0])
                                                                    : std::span<const Value>();
    ParamValues special = params;
    for (const Value& v : settings)
        if (const auto i = param_index(info, v.key); i && special[*i] == info.params[*i].def)
            special[*i] = v.value;
    // A value that the profile gives may not go with the others.
    if (!codec.check_params(special))
        return {};
    std::string set;
    for (std::size_t i = 0; i < special.size(); ++i)
        if (special[i] != params[i] && special[i] != settled(info.params[i], params[i]))
            set += (set.empty() ? "" : ", ") + value_text(info.params[i], special[i]);
    if (set.empty())
        return {};
    params = std::move(special);
    return name_of(content) + ": " + set;
}

std::string special_values(const MethodInfo& codec, const ParamValues& params) {
    std::string text;
    for (std::size_t i = 0; i < codec.params.size() && i < params.size(); ++i) {
        const ParamSpec& spec = codec.params[i];
        if (spec.general && settled(spec, params[i]) != *spec.general)
            text += (text.empty() ? "" : ", ") + value_text(spec, params[i]);
    }
    return text;
}

} // namespace packer::engine
