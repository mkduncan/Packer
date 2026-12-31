// Tables by columns (D-0103): delimited text with any delimiter, line end, and
// quotes, and JSON with a record in each line, are rebuilt exactly; lines without
// columns stay as they are; other texts are left alone; damaged layouts fail
// cleanly; archives use the method.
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
    return transforms::column_split();
}

Bytes bytes(std::string_view s) {
    return {s.begin(), s.end()};
}

Result<Bytes> inverse(const std::vector<Bytes>& parts, const Bytes& p, std::uint64_t size) {
    const std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, p, size, {});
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

std::string table(std::string_view delimiter, std::string_view line_end, int rows) {
    std::string s = std::format("id{0}name{0}price{0}note{1}", delimiter, line_end);
    for (int i = 0; i < rows; ++i)
        s += std::format("{1}{0}item {2}{0}{3}.50{0}{4}{5}", delimiter, i, i * 7 % 100, i % 13,
                         i % 5 == 0 ? "" : "in stock", line_end);
    return s;
}

std::string json_lines(int rows, std::string_view line_end = "\n") {
    std::string s;
    for (int i = 0; i < rows; ++i) {
        s += std::format("{{\"id\": {}, \"user\": {{\"name\": \"user \\\"{}\\\"\", \"admin\": {}}}", i,
                         i * 7 % 100, i % 9 == 0);
        if (i % 4 == 0)
            s += std::format(", \"tags\": [\"t{}\", \"u\"]", i % 6);
        s += "}";
        s += line_end;
    }
    return s;
}

} // namespace

TEST(ColumnSplit, StoresTheCellsOfAColumnTogether) {
    std::string text = "n,word\n", numbers = "n\n", words = "word\n";
    for (int i = 0; i < 20; ++i) {
        text += std::format("{},w{}\n", i, i % 3);
        numbers += std::format("{}\n", i);
        words += std::format("w{}\n", i % 3);
    }
    const TransformOutput o = rebuilt(text);
    ASSERT_EQ(o.parts.size(), 2u);
    EXPECT_EQ(o.parts[1], bytes(numbers + words));

    // A cell of JSON is a value; the keys are in the shape.
    std::string json, ids, names;
    for (int i = 0; i < 20; ++i) {
        json += std::format("{{\"id\":{},\"a\":{{\"b\":[\"x{}\",\"y\"]}}}}\n", i, i);
        ids += std::format("{}\n", i);
        names += std::format("\"x{}\"\n\"y\"\n", i);
    }
    const TransformOutput j = rebuilt(json);
    ASSERT_EQ(j.parts.size(), 2u);
    EXPECT_EQ(j.parts[1], bytes(ids + names));
}

TEST(ColumnSplit, AnyDelimiterLineEndAndEndOfTheText) {
    for (const std::string_view delimiter : {",", "\t", ";", "|"})
        for (const std::string_view line_end : {"\n", "\r\n"}) {
            SCOPED_TRACE(
                std::format("delimiter {} line end {}", static_cast<int>(delimiter[0]), line_end.size()));
            const std::string text = table(delimiter, line_end, 300);
            for (const std::string& t : {text, text.substr(0, text.size() - line_end.size()),
                                         text + std::string(line_end), text + "7", text + "7,\r"})
                EXPECT_GE(rebuilt(t).parts.size(), 2u) << t.size();
        }
    EXPECT_GE(rebuilt(json_lines(300)).parts.size(), 2u);
    EXPECT_GE(rebuilt(json_lines(300, "\r\n")).parts.size(), 2u);
    EXPECT_GE(rebuilt("[\n" + json_lines(300, ",\n") + "{}]").parts.size(), 2u);
    // Some lines end with CR LF and some do not.
    EXPECT_GE(rebuilt(table(",", "\r\n", 100) + table(",", "\n", 100)).parts.size(), 2u);
    EXPECT_GE(rebuilt(table(",", "\n", 100) + table(",", "\r\n", 100)).parts.size(), 2u);
}

TEST(ColumnSplit, CellsInQuotesMayHoldLineEndsAndDelimiters) {
    std::string text;
    for (int i = 0; i < 200; ++i)
        text += std::format("{},\"a, \"\"b\"\"{}\",{}\r\n", i, i % 3 == 0 ? "\r\nsecond line" : "", i % 7);
    const TransformOutput o = rebuilt(text);
    ASSERT_EQ(o.parts.size(), 2u); // no line is left over
    // Quotes that never end belong to a line of the rest.
    EXPECT_EQ(rebuilt(text + "1,\"open,2\r\n3,4,5\r\n").parts.size(), 3u);
}

TEST(ColumnSplit, LinesWithoutColumnsStayAsTheyAre) {
    std::string text = table(",", "\n", 100);
    text += "# a comment\n\n1,2\n" + table(",", "\n", 100);
    const TransformOutput o = rebuilt(text);
    ASSERT_EQ(o.parts.size(), 3u);
    EXPECT_EQ(o.parts[2], bytes("# a comment\n\n1,2\n"));
    const TransformOutput j =
        rebuilt(json_lines(100) + "{\"id\": \"no end\n" + std::string(1, '\0') + "\n" + json_lines(100));
    ASSERT_EQ(j.parts.size(), 3u);
    EXPECT_EQ(j.parts[2], bytes("{\"id\": \"no end\n" + std::string(1, '\0') + "\n"));
}

TEST(ColumnSplit, LeavesOtherTextsAlone) {
    EXPECT_TRUE(rebuilt("").parts.empty());
    EXPECT_TRUE(rebuilt("\n").parts.empty());
    EXPECT_TRUE(rebuilt("a,b\n1,2\n").parts.empty()); // too few records
    std::string prose, keys;
    for (int i = 0; i < 3000; ++i) {
        prose += std::format("word{}{}", i % 71, i % 11 == 0 ? ".\n" : i * i % 37 < 7 ? ", " : " ");
        keys += std::format("{{\"key{}\": 1}}\n", i);
    }
    EXPECT_TRUE(rebuilt(prose).parts.empty());
    EXPECT_TRUE(rebuilt(keys).parts.empty()); // each line has a shape of its own
    // More shapes than are kept: what comes later stays as it is, and it is too much.
    EXPECT_TRUE(rebuilt(json_lines(4000) + keys + keys + keys + keys + keys).parts.empty());
    TransformContext small;
    small.max_expansion = 1000;
    const auto r = tf().forward(bytes(table(",", "\n", 300)), small);
    ASSERT_TRUE(r);
    EXPECT_FALSE(*r);
}

// What is above a value is stored once, however deep the value lies. A record
// with too many arrays around it stays as it is, and those after it do not.
TEST(ColumnSplit, ValuesInManyArrays) {
    for (const std::size_t depth : {std::size_t{10'000}, std::size_t{40'000}}) {
        SCOPED_TRACE(depth);
        const std::string deep = std::string(depth, '[') + "1" + std::string(depth, ']') + "\n";
        const TransformOutput o = rebuilt(json_lines(8000) + deep + json_lines(100));
        ASSERT_EQ(o.parts.size(), depth == 10'000 ? 2u : 3u);
        if (depth != 10'000) {
            EXPECT_EQ(o.parts[2], bytes(deep));
        }
    }
}

TEST(ColumnSplit, DamagedPartsFailCleanly) {
    for (const std::string& text :
         {table(",", "\r\n", 30) + "one\r\n1,\"a\r\nb\",2,3", json_lines(30) + "{\"\n"}) {
        const TransformOutput o = rebuilt(text);
        ASSERT_EQ(o.parts.size(), 3u);
        for (int flags = 0; flags < 256; ++flags) {
            const auto back = inverse(o.parts, {static_cast<std::uint8_t>(flags)}, text.size());
            EXPECT_TRUE(!back || *back == bytes(text)) << flags; // cells of JSON hold no line ends
            EXPECT_FALSE(back && flags > 7) << flags;
        }
        EXPECT_FALSE(inverse(o.parts, {}, text.size()));
        EXPECT_FALSE(inverse(o.parts, o.params, text.size() - 1));
        EXPECT_FALSE(inverse(o.parts, o.params, text.size() + 1));
        EXPECT_FALSE(inverse({o.parts[0]}, o.params, text.size()));
        EXPECT_FALSE(inverse({o.parts[0], o.parts[1]}, o.params, text.size()));
        for (std::size_t part = 0; part < 3; ++part) {
            for (std::size_t i = 0; i < o.parts[part].size(); ++i) {
                std::vector<Bytes> parts = o.parts;
                parts[part].resize(i);
                EXPECT_FALSE(inverse(parts, o.params, text.size())) << part << " cut at " << i;
                for (const int x : {1, 3, 0x7F, 0x80, 0xFF}) {
                    parts = o.parts;
                    parts[part][i] ^= static_cast<std::uint8_t>(x);
                    const auto back = inverse(parts, o.params, text.size());
                    if (back)
                        EXPECT_EQ(back->size(), text.size());
                    else
                        EXPECT_EQ(back.error().code, ErrorCode::corrupt) << back.error().message;
                }
            }
            std::vector<Bytes> parts = o.parts;
            parts[part].push_back('\n');
            EXPECT_FALSE(inverse(parts, o.params, text.size()));
        }
    }
    std::stop_source stop;
    stop.request_stop();
    TransformContext stopped;
    stopped.stop = stop.get_token();
    const auto r = tf().forward(bytes(table(",", "\n", 100)), stopped);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::cancelled);
}

TEST(ColumnSplit, ArchiveUsesItForTablesAndJsonLines) {
    const std::string csv = table(",", "\n", 6000), json = json_lines(4000);
    auto wanted = [](const std::string& text, std::string_view name) {
        const Bytes b = bytes(text);
        const auto c = analysis::classify(ByteSpan(b).first(std::min(b.size(), analysis::kBase64HeadBytes)),
                                          b.size(), std::string(name));
        return std::count(c.recommended_transforms.begin(), c.recommended_transforms.end(), "columns");
    };
    EXPECT_EQ(wanted(csv, "a.csv"), 1);
    EXPECT_EQ(wanted(json, "a.jsonl"), 1);
    EXPECT_EQ(wanted(csv.substr(0, 20000), "a.csv"), 0); // too small to have a block of its own
    EXPECT_EQ(wanted(std::string(40000, 'a') + "\n", "a.csv"), 0);
    // A table of a C program looks like records, but its numbers are not those of JSON.
    std::string header;
    for (int i = 0; i < 4000; ++i)
        header += std::format("{{ 0x{:04X}, 0x{:04X}, 0x{:04X} }},\n", i, i + 1, i * 7 % 65536);
    EXPECT_EQ(wanted(header, ""), 0);
    EXPECT_TRUE(rebuilt(header).parts.empty());

    TempDir t;
    stdfs::create_directories(t / "in");
    std::ofstream(t / "in" / "a.csv", std::ios::binary) << csv;
    std::ofstream(t / "in" / "b.jsonl", std::ios::binary) << json;
    std::uint64_t size[2] = {};
    for (const bool on : {false, true}) {
        SCOPED_TRACE(on);
        engine::CreateOptions o;
        o.inputs = {t / "in"};
        o.output = t / "x.pkra";
        o.profile = *config::find_builtin("Balanced");
        o.profile.transforms["column-split"] = on;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        const auto r = engine::create_archive(o, pr);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(std::count_if(r->transforms.begin(), r->transforms.end(),
                                [](const auto& x) { return x.method == "column-split" && x.applied; }),
                  on ? 2 : 0);
        size[on] = stdfs::file_size(t / "x.pkra");
        // The cells have blocks of their own, so that they do not shift other texts.
        EXPECT_EQ(std::count_if(r->decisions.begin(), r->decisions.end(),
                                [](const auto& d) { return d.lane == "columns"; }),
                  on ? 1 : 0);
        engine::ExtractOptions e;
        e.archive = t / "x.pkra";
        e.destination = t / (on ? "with" : "without");
        engine::Progress ep;
        const auto x = engine::extract_archive(e, ep);
        ASSERT_TRUE(x) << x.error().message;
        for (const auto& [name, text] : {std::pair{"a.csv", &csv}, std::pair{"b.jsonl", &json}}) {
            std::ifstream f(e.destination / "in" / name, std::ios::binary);
            const std::string back{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
            EXPECT_TRUE(back == *text) << name;
        }
    }
    EXPECT_LT(size[1] * 10, size[0] * 9);
}
