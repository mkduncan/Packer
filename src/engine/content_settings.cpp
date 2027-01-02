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
    case Kind::utf16:
        return "UTF-16 text";
    case Kind::dna:
        return "DNA";
    case Kind::font:
        return "fonts";
    case Kind::numbers:
        return std::format("units of {} bytes", c.unit);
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
    static constexpr Value utf16[] = {{"lc", 3}, {"lp", 1}, {"pb", 1}};
    static constexpr Value words[] = {{"lc", 2}, {"lp", 2}, {"pb", 2}};
    static constexpr Value halves[] = {{"lc", 3}, {"lp", 1}, {"pb", 1}};
    static constexpr Value bundles[] = {{"lc", 0}, {"lp", 4}, {"pb", 4}};
    static constexpr Value doubles[] = {{"lc", 1}, {"lp", 3}, {"pb", 3}};
    static constexpr Value triples[] = {{"lc", 3}, {"lp", 0}, {"pb", 0}};
    switch (c.kind) {
    case Kind::text:
    case Kind::dna:
        return text;
    case Kind::utf16:
        return utf16;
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
    case Kind::numbers:
        return c.unit == 2 ? halves : c.unit == 4 ? words : c.unit == 8 ? doubles : triples;
    case Kind::font:
    case Kind::x86:
    case Kind::general:
        break;
    }
    return {};
}

// Brotli from quality 10 on finds the distance codes itself. It starts from the mode's, which makes code of
// fixed width smaller and nothing else (D-0117).
std::span<const Value> brotli_settings(const Content& c, std::int64_t quality) {
    static constexpr Value font[] = {{"mode", 2}};
    static constexpr Value halves[] = {{"npostfix", 1}};
    static constexpr Value words[] = {{"npostfix", 2}};
    static constexpr Value doubles[] = {{"npostfix", 3}};
    static constexpr Value x86[] = {{"npostfix", 3}, {"ndirect", 16}};
    if (quality < 4)
        return {};
    const bool finds = quality >= 10;
    switch (c.kind) {
    case Kind::font:
        return finds ? std::span<const Value>() : font;
    case Kind::arm64:
    case Kind::arm:
    case Kind::thumb:
    case Kind::powerpc:
    case Kind::sparc:
        return finds ? std::span<const Value>(font) : words;
    case Kind::ia64:
        return finds ? std::span<const Value>(font) : doubles;
    case Kind::riscv:
        return finds ? std::span<const Value>() : doubles;
    case Kind::x86:
        return finds ? std::span<const Value>() : x86;
    case Kind::utf16:
        return finds ? std::span<const Value>() : halves;
    case Kind::numbers:
        if (finds)
            return {};
        if (c.unit == 2)
            return halves;
        if (c.unit == 4)
            return words;
        if (c.unit == 8)
            return doubles;
        break;
    case Kind::text:
    case Kind::dna:
    case Kind::general:
        break;
    }
    return {};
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
    if (analysis::holds_text(analysis::content_group(c)))
        return {c.unit_bytes == 2 ? Kind::utf16 : Kind::text, 0};
    if (c.format == "font" || c.format == "ttc")
        return {Kind::font, 0};
    for (const std::string& t : c.recommended_transforms)
        if (const auto machine = code_behind(t))
            return {*machine, 0};
    if (c.unit_bytes > 1)
        return {Kind::numbers, c.unit_bytes};
    return {};
}

Content most_of(const std::map<Content, std::uint64_t>& bytes) {
    std::uint64_t all = 0;
    for (const auto& [content, n] : bytes)
        all += n;
    for (const auto& [content, n] : bytes)
        if (n > all / 4 * 3)
            return content;
    return {};
}

Content behind(const Content& content, const MethodInfo& filter, const ParamValues& params) {
    if (const auto machine = code_behind(filter.key))
        return {*machine, 0};
    // These put the bytes of a value, or its bits, far from each other.
    if (filter.key == "byte-shuffle" || filter.key == "bit-shuffle")
        return {Kind::numbers, 1};
    if (!params.empty() && (filter.key == "delta" || filter.key == "xor-delta" || filter.key == "int-delta" ||
                            filter.key == "delta-of-delta" || filter.key == "endian-swap"))
        return {Kind::numbers, static_cast<std::uint8_t>(params[0])};
    return content;
}

std::string settle_by_content(const BlockMethod& codec, ParamValues& params, const Content& content) {
    const MethodInfo& info = codec.info();
    const auto settings = info.key == "lzma2" || info.key == "lzma" ? lzma_settings(content)
                          : info.key == "brotli"                    ? brotli_settings(content, params[0])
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
