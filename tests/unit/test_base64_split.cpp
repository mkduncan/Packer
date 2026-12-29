// Base64 in a text, decoded (D-0101): runs in lines of any length and with any
// line end, and in one line, are rebuilt exactly; short runs, digits, and what no
// encoder writes stay in the text; damaged parameters fail cleanly; archives use
// the method.
#include "analysis/identify.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "test_support.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

using namespace packer;
using namespace packer::testsupport;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::base64_split();
}

Bytes bytes(std::string_view s) {
    return {s.begin(), s.end()};
}

Result<Bytes> inverse(const std::vector<Bytes>& parts, const Bytes& p, std::uint64_t size) {
    const std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, p, size, {});
}

Bytes noise(std::size_t size, std::uint32_t seed = 1) {
    Bytes b(size);
    for (auto& c : b)
        c = static_cast<std::uint8_t>((seed = seed * 1664525u + 1013904223u) >> 24);
    return b;
}

// An encoder of its own, bit by bit.
std::string base64(const Bytes& data) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    unsigned held = 0, value = 0;
    for (const std::uint8_t c : data)
        for (int bit = 7; bit >= 0; --bit) {
            value = value * 2 + (c >> bit & 1);
            if (++held == 6) {
                out += alphabet[value];
                held = value = 0;
            }
        }
    if (held > 0)
        out += alphabet[value << (6 - held)];
    while (out.size() % 4 != 0)
        out += '=';
    return out;
}

std::string in_lines(const std::string& s, std::size_t line, std::string_view line_end) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); i += line) {
        if (i > 0)
            out += line_end;
        out += s.substr(i, line);
    }
    return out;
}

// The parts for `text`, which it must rebuild; empty when it leaves it alone.
TransformOutput rebuilt(const std::string& text) {
    const Bytes in = bytes(text);
    auto r = tf().forward(in, {});
    EXPECT_TRUE(r);
    if (!r || !*r)
        return {};
    const auto back = inverse((*r)->parts, (*r)->params, in.size());
    EXPECT_TRUE(back) << (back ? "" : back.error().message);
    EXPECT_TRUE(back && *back == in);
    return std::move(**r);
}

} // namespace

TEST(Base64Split, LinesOfAnyLengthWithAnyLineEnd) {
    for (const std::string_view line_end : {"\n", "\r\n", "\\n", "\\r\\n", "\n    ", "\r\n\t"})
        for (const std::size_t line : {0u, 40u, 60u, 61u, 64u, 76u, 77u, 1000u, 5000u})
            for (const std::size_t size : {3000u, 3001u, 3002u}) {
                SCOPED_TRACE(std::format("line {} size {} end {}", line, size, line_end.size()));
                const Bytes data = noise(size);
                const std::string run = line ? in_lines(base64(data), line, line_end) : base64(data);
                const TransformOutput o = rebuilt("Content: \"" + run + "\", and more text");
                ASSERT_EQ(o.parts.size(), 2u);
                EXPECT_LE(o.params.size(), 12u);
                // Padding that may be cut by a line end stays in the text with its group.
                const bool whole = line % 4 == 0 || size % 3 == 0;
                EXPECT_TRUE(!whole || o.parts[0] == bytes("Content: \"\", and more text"));
                EXPECT_TRUE(o.parts[1] == (whole ? data : Bytes(data.begin(), data.begin() + 3000)));
            }
}

TEST(Base64Split, SeveralRunsShareTheirLayout) {
    std::string text, rest;
    std::vector<Bytes> data;
    for (std::uint32_t i = 0; i < 40; ++i) {
        const std::string head = std::format("--part {}\r\nContent-Transfer-Encoding: base64\r\n\r\n", i);
        data.push_back(noise(1536 + i * 57, i));
        text += head + in_lines(base64(data.back()), 76, "\r\n") + "\r\n";
        rest += head + "\r\n";
    }
    const TransformOutput o = rebuilt(text);
    ASSERT_EQ(o.parts.size(), 41u);
    EXPECT_EQ(o.parts[0], bytes(rest));
    for (std::size_t i = 0; i < data.size(); ++i)
        EXPECT_EQ(o.parts[i + 1], data[i]) << i;
    EXPECT_LE(o.params.size(), 5u + 40u * 2u);
    // In one line and in lines, in turns.
    const Bytes a = noise(3000), b = noise(3001);
    const TransformOutput p = rebuilt("<a>" + base64(a) + "</a>\n<b>" + in_lines(base64(b), 64, "\n") +
                                      "</b>\n<c>" + base64(b) + "</c>\n<d>" + base64(a) + "</d>");
    ASSERT_EQ(p.parts.size(), 5u);
    EXPECT_EQ(p.parts[0], bytes("<a></a>\n<b></b>\n<c></c>\n<d></d>"));
    EXPECT_EQ(p.parts[4], a);
}

TEST(Base64Split, LeavesTheRestInTheText) {
    const std::string run = base64(noise(3000));
    EXPECT_TRUE(rebuilt("x " + run.substr(0, 2044) + " y").parts.empty()); // too short
    EXPECT_EQ(rebuilt("x " + run.substr(0, 2048) + " y").parts.size(), 2u);
    std::string words, digits, hex;
    for (const std::uint8_t c : noise(20000)) {
        words += std::string(c % 9 + 1, static_cast<char>('a' + c % 26)) + (c % 11 ? " " : "\n");
        digits += static_cast<char>('0' + c % 10);
        hex += "0123456789abcdefABCDEF"[c % 22];
    }
    EXPECT_TRUE(rebuilt(words).parts.empty());
    EXPECT_TRUE(rebuilt(digits).parts.empty());
    EXPECT_TRUE(rebuilt(hex).parts.empty());
    EXPECT_FALSE(transforms::has_base64_run(bytes(hex)));

    // The last group of 3001 bytes with bits that an encoder leaves at zero.
    std::string odd = base64(noise(3001));
    ASSERT_EQ(odd.substr(odd.size() - 2), "==");
    odd[odd.size() - 3] = odd[odd.size() - 3] == 'B' ? 'C' : 'B';
    TransformOutput o = rebuilt("<" + odd + ">");
    ASSERT_EQ(o.parts.size(), 2u);
    EXPECT_EQ(o.parts[0], bytes("<" + odd.substr(odd.size() - 4) + ">"));
    // Two runs with nothing but padding between them.
    o = rebuilt(base64(noise(3001)) + base64(noise(3002)));
    ASSERT_EQ(o.parts.size(), 3u);
    EXPECT_TRUE(o.parts[0].empty());
    // One line that is longer than the others, and one that is shorter.
    for (const std::string_view extra : {"abcd", ""}) {
        std::string lines = in_lines(run, 76, "\n");
        lines = extra.empty() ? lines.erase(76 * 20, 5) : lines.insert(77 * 20 + 3, extra);
        o = rebuilt("<" + lines + ">");
        EXPECT_GE(o.parts.size(), 2u);
    }
}

TEST(Base64Split, DamagedTextsAndParameters) {
    const std::string text = "<a>" + in_lines(base64(noise(4000)), 76, "\r\n") + "</a> <b>" +
                             base64(noise(2500)) + "</b> <c>" + in_lines(base64(noise(3001)), 64, "\\n") +
                             "</c>";
    std::uint32_t seed = 7;
    auto next = [&] { return (seed = seed * 1664525u + 1013904223u) >> 8; };
    constexpr std::string_view some = "\n\r\\n=A/ \t\"";
    for (int i = 0; i < 3000; ++i) {
        std::string bad = text;
        for (int k = 0; k < 1 + i % 4; ++k) {
            const std::size_t at = next() % bad.size();
            switch (next() % 3) {
            case 0:
                bad[at] = some[next() % some.size()];
                break;
            case 1:
                bad.insert(at, 1, some[next() % some.size()]);
                break;
            default:
                bad.erase(at, 1 + next() % 90);
            }
        }
        SCOPED_TRACE(i);
        rebuilt(bad);
    }
    const TransformOutput o = rebuilt(text);
    ASSERT_EQ(o.parts.size(), 4u);
    for (std::size_t i = 0; i < o.params.size(); ++i) {
        for (int x = 1; x < 256; ++x) {
            Bytes p = o.params;
            p[i] ^= static_cast<std::uint8_t>(x);
            const auto back = inverse(o.parts, p, text.size());
            if (back)
                EXPECT_EQ(back->size(), text.size());
            else
                EXPECT_EQ(back.error().code, ErrorCode::corrupt) << back.error().message;
        }
        EXPECT_FALSE(inverse(o.parts,
                             Bytes(o.params.begin(), o.params.begin() + static_cast<std::ptrdiff_t>(i)),
                             text.size()));
    }
    EXPECT_FALSE(inverse({o.parts[0], o.parts[1]}, o.params, text.size()));
    EXPECT_FALSE(inverse(o.parts, o.params, text.size() - 1));
    EXPECT_FALSE(inverse(o.parts, o.params, text.size() + 1));
    for (const std::size_t part : {0u, 2u}) {
        std::vector<Bytes> parts = o.parts;
        parts[part].insert(parts[part].end(), 3, 0);
        EXPECT_FALSE(inverse(parts, o.params, text.size()));
        parts[part].clear();
        EXPECT_FALSE(inverse(parts, o.params, text.size()));
    }
    std::stop_source stop;
    stop.request_stop();
    TransformContext stopped;
    stopped.stop = stop.get_token();
    const auto r = tf().forward(bytes(text), stopped);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::cancelled);
}

TEST(Base64Split, ArchiveUsesItWhereTheTextBeginsWithIt) {
    std::string log;
    for (int i = 0; i < 6000; ++i)
        log += std::format("2026-12-29 10:{:02}:{:02} request {} took {} ms\n", i / 60 % 60, i % 60, i * 7,
                           i % 97);
    const std::string page = "<html><body><p>The log of today:</p><a href=\"data:text/plain;base64," +
                             base64(bytes(log)) + "\">log</a></body></html>\n";
    auto wanted = [](const std::string& text) {
        const Bytes b = bytes(text);
        const auto c = analysis::classify(ByteSpan(b).first(std::min(b.size(), analysis::kBase64HeadBytes)),
                                          b.size(), "page.html");
        return std::count(c.recommended_transforms.begin(), c.recommended_transforms.end(), "base64-decode");
    };
    const std::string before(700 * 1024, ' ');
    EXPECT_EQ(wanted(page), 1);
    EXPECT_EQ(wanted("<html>" + before + page), 1);
    EXPECT_EQ(wanted("<html>" + before + before + page), 0); // only the first MiB is looked at
    EXPECT_EQ(wanted("<html><body>" + log), 0);

    TempDir t;
    stdfs::create_directories(t / "in");
    std::ofstream(t / "in" / "page.html", std::ios::binary) << page;
    std::uint64_t size[2] = {};
    for (const bool on : {false, true}) {
        SCOPED_TRACE(on);
        engine::CreateOptions o;
        o.inputs = {t / "in"};
        o.output = t / "x.pkra";
        o.profile = *config::find_builtin("Balanced");
        o.profile.transforms["base64-split"] = on;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        const auto r = engine::create_archive(o, pr);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(std::count_if(r->transforms.begin(), r->transforms.end(),
                                [](const auto& x) { return x.method == "base64-split" && x.applied; }),
                  on ? 1 : 0);
        size[on] = stdfs::file_size(t / "x.pkra");
        engine::ExtractOptions e;
        e.archive = t / "x.pkra";
        e.destination = t / (on ? "with" : "without");
        engine::Progress ep;
        const auto x = engine::extract_archive(e, ep);
        ASSERT_TRUE(x) << x.error().message;
        std::ifstream f(e.destination / "in" / "page.html", std::ios::binary);
        const std::string back{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        EXPECT_TRUE(back == page);
    }
    EXPECT_LT(size[1] * 4, size[0] * 3);
}
