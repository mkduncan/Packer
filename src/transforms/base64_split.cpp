// Base64 in a text (D-0101): attachments in e-mails, pictures and fonts in HTML,
// notebooks, and JSON. Each long run of it is taken out of the text and stored
// decoded, a part of its own, so that a picture is treated as a picture. The
// inverse encodes the parts and writes them back in lines of the recorded
// length. A run is what this encodes exactly: complete groups of four
// characters, lines of one length but for the last, one line end throughout.
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinRun = 2048; // characters; the index entries of a part cost more than less gives
constexpr std::size_t kMaxRuns = 8192;
constexpr std::size_t kMaxParams = 65536; // derived-stream parameter limit (format-v1)
constexpr std::size_t kMaxLineEnd = 64;
// To find a run, so many characters are looked at in every stretch of so many
// bytes, and if one of them is no Base64, those at a distance from there: where a
// line end is in one place, it is not in the other. Shorter lines are not found.
constexpr std::size_t kProbe = 24, kStride = 251, kSecond = 31;
// Hexadecimal digits, DNA, and numbers are made of the same characters, but of
// few of them; decoded they would only be harder to compress.
constexpr int kMinDistinct = 40;

constexpr std::uint8_t kAsBefore = 0, kOneLine = 1, kLines = 2;

constexpr std::string_view kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
constexpr std::uint8_t kNone = 0xFF;
constexpr std::array<std::uint8_t, 256> kValue = [] {
    std::array<std::uint8_t, 256> t{};
    t.fill(kNone);
    for (std::size_t i = 0; i < kAlphabet.size(); ++i)
        t[static_cast<std::uint8_t>(kAlphabet[i])] = static_cast<std::uint8_t>(i);
    return t;
}();

bool is_base64(std::uint8_t c) {
    return kValue[c] != kNone;
}

struct Run {
    std::size_t at = 0, end = 0; // in the text
    std::size_t line = 0;        // characters in a line; 0: one line
    ByteSpan line_end;
    std::size_t chars = 0; // without line ends, with the padding
};

// The line end at `at`: LF, CR LF, or either as JSON writes it, and the spaces
// or tabs the next line begins with.
ByteSpan line_end_at(ByteSpan in, std::size_t at) {
    const ByteSpan t = in.subspan(at, std::min(kMaxLineEnd, in.size() - at));
    std::size_t n = 0;
    for (const std::string_view s : {"\n", "\r\n", "\\n", "\\r\\n"})
        if (t.size() >= s.size() && std::memcmp(t.data(), s.data(), s.size()) == 0)
            n = s.size();
    if (n != 0)
        while (n < t.size() && (t[n] == ' ' || t[n] == '\t'))
            ++n;
    return t.first(n);
}

std::size_t chars_from(ByteSpan in, std::size_t at) {
    std::size_t p = at;
    while (p < in.size() && is_base64(in[p]))
        ++p;
    return p - at;
}

// Where the characters that end before `at` begin, not before `from`. The n or
// r of a line end as JSON writes it is not one of them.
std::size_t line_begin(ByteSpan in, std::size_t from, std::size_t at) {
    std::size_t p = at;
    while (p > from && is_base64(in[p - 1]))
        --p;
    if (p > from && in[p - 1] == '\\' && (in[p] == 'n' || in[p] == 'r'))
        ++p;
    return p;
}

// Where the line end before `at` begins.
std::optional<std::size_t> before_line_end(ByteSpan in, std::size_t from, std::size_t at,
                                           ByteSpan& line_end) {
    std::size_t p = at;
    while (p > from && (in[p - 1] == ' ' || in[p - 1] == '\t'))
        --p;
    if (p == from)
        return std::nullopt;
    if (in[p - 1] == '\n') {
        --p;
        if (p > from && in[p - 1] == '\r')
            --p;
    } else if (p - from >= 2 && in[p - 1] == 'n' && in[p - 2] == '\\') {
        p -= 2;
        if (p - from >= 2 && in[p - 1] == 'r' && in[p - 2] == '\\')
            p -= 2;
    } else {
        return std::nullopt;
    }
    if (at - p > kMaxLineEnd)
        return std::nullopt;
    line_end = in.subspan(p, at - p);
    return p;
}

bool same(ByteSpan a, ByteSpan b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

// The run around `at`, a character of the alphabet, not before `from`. `end` is
// where to go on looking when it is none.
std::optional<Run> run_around(ByteSpan in, std::size_t from, std::size_t at, std::size_t& end) {
    Run r;
    r.at = line_begin(in, from, at);
    std::size_t line = at + chars_from(in, at) - r.at;
    end = r.at + line;
    // Back to the first line of this length.
    for (;;) {
        ByteSpan le;
        const auto prev_end = before_line_end(in, from, r.at, le);
        if (!prev_end || (r.line != 0 && !same(le, r.line_end)))
            break;
        const std::size_t begin = line_begin(in, from, *prev_end);
        const std::size_t n = *prev_end - begin;
        if (n == 0 || (r.line == 0 ? n < line : n != r.line))
            break;
        r.line = n;
        r.line_end = le;
        r.at = begin;
    }
    if (r.line == 0) {
        r.line_end = line_end_at(in, r.at + line);
        if (!r.line_end.empty())
            r.line = line;
    }
    // On to the last one.
    std::size_t p = r.at, chars = 0;
    if (r.line == 0) {
        chars = line;
        p += line;
    } else {
        for (std::size_t n = chars_from(in, p);;) {
            chars += n;
            p += n;
            if (n < r.line || !same(line_end_at(in, p), r.line_end))
                break;
            n = chars_from(in, p + r.line_end.size());
            if (n == 0 || n > r.line)
                break; // no line, or one of another run
            p += r.line_end.size();
        }
    }
    end = std::max(end, p);
    // Complete groups, the last one with its padding when that is what an
    // encoder writes.
    const std::size_t over = chars % 4;
    r.chars = chars - over;
    if (over >= 2 && (r.line == 0 || r.line % 4 == 0) && in.size() - p >= 4 - over &&
        std::all_of(in.begin() + static_cast<std::ptrdiff_t>(p),
                    in.begin() + static_cast<std::ptrdiff_t>(p + 4 - over),
                    [](std::uint8_t c) { return c == '='; }) &&
        (kValue[in[p - 1]] & (over == 2 ? 15 : 3)) == 0)
        r.chars += 4;
    if (r.chars < kMinRun)
        return std::nullopt;
    if (r.line >= r.chars)
        r.line = 0;
    r.end = r.at + r.chars + (r.line ? (r.chars - 1) / r.line * r.line_end.size() : 0);
    std::array<bool, 256> seen{};
    int distinct = 0;
    for (std::size_t i = r.at; i < r.end && distinct < kMinDistinct; ++i)
        if (is_base64(in[i]) && !seen[in[i]]) {
            seen[in[i]] = true;
            ++distinct;
        }
    if (distinct < kMinDistinct)
        return std::nullopt;
    end = std::max(end, r.end);
    return r;
}

// The next run at or after `from`.
std::optional<Run> next_run(ByteSpan in, std::size_t from) {
    auto probe = [&](std::size_t at) {
        std::size_t k = 0;
        while (k < kProbe && at + k < in.size() && is_base64(in[at + k]))
            ++k;
        return k == kProbe;
    };
    for (std::size_t p = from; p + kProbe <= in.size(); p += kStride) {
        const std::size_t at = probe(p) ? p : p + kSecond;
        if (at != p && !probe(at))
            continue;
        std::size_t end = at;
        if (auto r = run_around(in, from, at, end))
            return r;
        from = end;
        if (end > p + kStride)
            p = end - kStride;
    }
    return std::nullopt;
}

Bytes decode(ByteSpan in, const Run& r) {
    Bytes out(r.chars / 4 * 3);
    std::uint8_t* o = out.data();
    std::uint32_t acc = 0;
    std::size_t p = r.at, left = r.chars;
    int in_group = 0, padding = 0;
    while (left > 0) {
        const std::size_t n = r.line ? std::min(r.line, left) : left;
        for (const std::uint8_t c : in.subspan(p, n)) {
            if (c == '=')
                ++padding;
            acc = acc << 6 | (c == '=' ? 0 : kValue[c]);
            if (++in_group == 4) {
                *o++ = static_cast<std::uint8_t>(acc >> 16);
                *o++ = static_cast<std::uint8_t>(acc >> 8);
                *o++ = static_cast<std::uint8_t>(acc);
                in_group = 0;
            }
        }
        left -= n;
        p += n + r.line_end.size();
    }
    out.resize(out.size() - static_cast<std::size_t>(padding));
    return out;
}

// `data` encoded in lines of `line` characters (0: one line) at `o`, which has
// room for it.
std::uint8_t* encode(ByteSpan data, std::size_t line, ByteSpan line_end, std::uint8_t* o) {
    std::array<std::uint8_t, 4> group{};
    std::size_t column = 0;
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const std::size_t n = std::min<std::size_t>(3, data.size() - i);
        const std::uint32_t v = std::uint32_t{data[i]} << 16 | (n > 1 ? std::uint32_t{data[i + 1]} << 8 : 0) |
                                (n > 2 ? data[i + 2] : 0);
        for (std::size_t k = 0; k < 4; ++k)
            group[k] =
                k > n ? std::uint8_t{'='} : static_cast<std::uint8_t>(kAlphabet[v >> (18 - 6 * k) & 63]);
        if (line == 0 || line - column >= 4) {
            std::memcpy(o, group.data(), 4);
            o += 4;
            column += 4;
            if (column == line && i + 3 < data.size()) {
                o = std::copy(line_end.begin(), line_end.end(), o);
                column = 0;
            }
            continue;
        }
        for (const std::uint8_t c : group) {
            if (column == line) {
                o = std::copy(line_end.begin(), line_end.end(), o);
                column = 0;
            }
            *o++ = c;
            ++column;
        }
    }
    return o;
}

class Base64Split final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::base64_split;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "base64-split";
            m.display_name = "Base64 in texts, decoded";
            m.family = "structural decomposition: text plus decoded runs";
            m.license = "LicenseRef-Packer-First-Party";
            m.tier = Tier::core;
            m.speed_note = "one pass over the text in each direction";
            m.memory_note = "whole stream in memory: input, text, and decoded runs";
            m.suitable_for = "e-mails, HTML with embedded pictures and fonts, notebooks, and JSON or XML "
                             "with Base64 of at least 2048 characters";
            m.decoder_note = "encodes the runs again; layout in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = true;
            m.max_input = 256ull << 20;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() > info().max_input || (ctx.max_expansion && input.size() > ctx.max_expansion))
            return std::optional<TransformOutput>{};
        TransformOutput out;
        out.parts.emplace_back();
        Bytes text;
        Writer table;
        std::size_t at = 0, line = 0, decoded = 0;
        ByteSpan line_end;
        while (out.parts.size() <= kMaxRuns && !ctx.expired()) {
            const auto r = next_run(input, at);
            if (!r)
                break;
            Writer entry;
            entry.varint(r->at - at);
            const bool as_before =
                out.parts.size() > 1 && r->line == line && (line == 0 || same(r->line_end, line_end));
            if (as_before) {
                entry.u8(kAsBefore);
            } else if (r->line == 0) {
                entry.u8(kOneLine);
            } else {
                entry.u8(kLines);
                entry.varint(r->line);
                entry.bytes(r->line_end);
            }
            if (table.size() + entry.size() > kMaxParams - 8)
                break;
            table.raw(entry.data());
            line = r->line;
            line_end = r->line_end;
            text.insert(text.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                        input.begin() + static_cast<std::ptrdiff_t>(r->at));
            at = r->end;
            out.parts.push_back(decode(input, *r));
            decoded += out.parts.back().size();
        }
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const std::size_t runs = out.parts.size() - 1;
        if (runs == 0)
            return std::optional<TransformOutput>{};
        text.insert(text.end(), input.begin() + static_cast<std::ptrdiff_t>(at), input.end());
        out.note = std::format("{} Base64 run{} decoded: {} of {} bytes, {} decoded", runs,
                               runs == 1 ? "" : "s", input.size() - text.size(), input.size(), decoded);
        out.parts.front() = std::move(text);
        Writer w;
        w.varint(runs);
        w.raw(table.data());
        out.params = w.take();
        out.measure_parts = true;
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "base64-split: " + what);
        };
        Reader r(params, "base64-split parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t n, r.varint_max(kMaxRuns, "run count"));
        if (n == 0)
            return corrupt("no runs");
        if (parts.size() != n + 1)
            return corrupt("part count differs from the run count");
        const ByteSpan text = parts[0];
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::size_t tp = 0;
        std::uint64_t line = 0;
        ByteSpan line_end;
        for (std::size_t i = 1; i < parts.size(); ++i) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint8_t kind, r.u8());
            if (kind == kOneLine) {
                line = 0;
            } else if (kind == kLines) {
                PACKER_TRY_ASSIGN(line, r.varint());
                PACKER_TRY_ASSIGN(line_end, r.bytes(kMaxLineEnd));
                if (line == 0 || line_end.empty())
                    return corrupt("empty line or line end");
            } else if (kind != kAsBefore || i == 1) {
                return corrupt("unknown layout");
            }
            if (gap > text.size() - tp)
                return corrupt("gap beyond the text");
            const ByteSpan data = parts[i];
            if (data.empty())
                return corrupt("empty run");
            const std::uint64_t chars = (std::uint64_t{data.size()} + 2) / 3 * 4;
            const std::uint64_t line_ends = line ? (chars - 1) / line : 0;
            const std::uint64_t room = expected_size - out.size();
            if (gap > room || chars > room - gap || line_ends * line_end.size() > room - gap - chars)
                return corrupt("rebuilt size exceeds the recorded size");
            out.insert(out.end(), text.begin() + static_cast<std::ptrdiff_t>(tp),
                       text.begin() + static_cast<std::ptrdiff_t>(tp + gap));
            tp += static_cast<std::size_t>(gap);
            const std::size_t old = out.size();
            out.resize(old + static_cast<std::size_t>(chars + line_ends * line_end.size()));
            encode(data, static_cast<std::size_t>(line), line_end, out.data() + old);
        }
        PACKER_TRY_STATUS(r.expect_end());
        if (text.size() - tp != expected_size - out.size())
            return corrupt("output size differs from the recorded size");
        out.insert(out.end(), text.begin() + static_cast<std::ptrdiff_t>(tp), text.end());
        return out;
    }
};

} // namespace

bool has_base64_run(ByteSpan text) {
    return next_run(text, 0).has_value();
}

const StreamTransform& base64_split() {
    static const Base64Split t;
    return t;
}

} // namespace packer::transforms
