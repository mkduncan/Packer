#include "analysis/identify.hpp"
#include "analysis/signatures.hpp"
#include "identify_samples.hpp"

#include <algorithm>
#include <gtest/gtest.h>
#include <map>
#include <set>
#include <string>

using namespace packer;
using namespace packer::analysis;

namespace {

struct Clause {
    std::size_t offset = 0, end = 0; // end == 0: exactly at offset
    Bytes bytes;
    std::vector<bool> wild;
};

std::vector<Clause> clauses(std::string_view pattern) {
    std::vector<Clause> out;
    while (!pattern.empty()) {
        const auto semi = pattern.find(';');
        const std::string c(pattern.substr(0, semi));
        pattern = semi == std::string_view::npos ? std::string_view{} : pattern.substr(semi + 1);
        const auto eq = c.find('=');
        const auto tilde = c.find('~');
        Clause k;
        k.offset = std::stoul(c.substr(0, tilde < eq ? tilde : eq));
        if (tilde < eq)
            k.end = std::stoul(c.substr(tilde + 1, eq - tilde - 1));
        for (std::size_t i = eq + 1; i + 1 < c.size(); i += 2) {
            k.wild.push_back(c[i] == '?');
            k.bytes.push_back(
                c[i] == '?' ? 0 : static_cast<std::uint8_t>(std::stoul(c.substr(i, 2), nullptr, 16)));
        }
        out.push_back(std::move(k));
    }
    return out;
}

// Writes every clause into `base`: exact clauses at their offset, search
// clauses after the base's own content and the clauses before them when the
// window allows (so a parent's header stays intact), otherwise at the
// window's start. Gaps and "??" bytes get `fill`.
Bytes sample_for(Bytes base, std::string_view pattern, std::uint8_t fill) {
    std::size_t cursor = base.size() + 1;
    for (const auto& k : clauses(pattern)) {
        if (k.end != 0) { // already in the window (a parent base built around it)
            const auto last = base.begin() + static_cast<std::ptrdiff_t>(std::min(k.end, base.size()));
            if (k.offset < base.size() && std::search(base.begin() + static_cast<std::ptrdiff_t>(k.offset),
                                                      last, k.bytes.begin(), k.bytes.end()) != last)
                continue;
        }
        std::size_t at = k.offset;
        if (k.end != 0 && std::max(cursor, k.offset) + k.bytes.size() <= k.end)
            at = std::max(cursor, k.offset);
        cursor = std::max(cursor, at + k.bytes.size() + 1);
        if (base.size() < at + k.bytes.size())
            base.resize(at + k.bytes.size(), fill);
        for (std::size_t i = 0; i < k.bytes.size(); ++i)
            base[at + i] = k.wild[i] ? fill : k.bytes[i];
    }
    return base;
}

bool is_text_parent(std::string_view parent) {
    return parent == "xml" || parent == "json" || parent == "text" || parent == "script";
}

// A parent sample carrying nothing a more specific refinement could match.
Bytes parent_base(std::string_view parent, std::string_view pattern) {
    if (parent == "text")
        return {};
    if (parent == "script")
        return fuzz::bytes_of("#!");
    if (parent == "json")
        return fuzz::bytes_of("{\"k\": 0}");
    if (parent == "xml")
        return fuzz::bytes_of("<?xml version=\"1.0\"?>");
    if (parent == "ooxml")
        return fuzz::zip_with_first_member("[Content_Types].xml", "<Types/>");
    if (parent == "apk")
        return fuzz::zip_with_first_member("AndroidManifest.xml", "manifest");
    if (parent == "odf") { // the container type is the first member's content
        const Bytes type = clauses(pattern).front().bytes;
        return fuzz::zip_with_first_member("mimetype", std::string(type.begin(), type.end()));
    }
    if (parent == "tiff" && pattern.starts_with("0=4d4d"))
        return fuzz::with_size(Bytes{'M', 'M', 0, 42, 0, 0, 0, 8}, 64);
    for (auto& s : fuzz::identify_samples())
        if (s.expected == parent)
            return s.bytes;
    return {};
}

std::string parent_name(std::string_view parent) {
    for (auto& s : fuzz::identify_samples())
        if (s.expected == parent)
            return s.name;
    return parent == "apk" ? "a.apk" : "sample";
}

} // namespace

TEST(Signatures, EveryPatternIsWellFormed) {
    for (const auto& s : signatures())
        EXPECT_TRUE(pattern_valid(s.pattern)) << s.key << ": " << s.pattern;
    EXPECT_FALSE(pattern_valid(""));
    EXPECT_FALSE(pattern_valid("0=4"));
    EXPECT_FALSE(pattern_valid("0=????"));
    EXPECT_FALSE(pattern_valid("8~4=00"));
    EXPECT_FALSE(pattern_valid("0~5000=00"));
    EXPECT_FALSE(pattern_valid("65535=0000"));
    EXPECT_TRUE(pattern_valid("4=52454431;0~64=??ff"));
}

TEST(Signatures, EveryStandaloneSignatureIdentifiesItsSample) {
    for (const auto& s : signatures()) {
        if (!s.refines.empty())
            continue;
        const Bytes b = sample_for(Bytes(64, 0), s.pattern, 0);
        const auto c = classify(b, b.size(), "sample");
        EXPECT_EQ(c.format, s.key) << s.pattern << " -> " << c.description << " [" << c.evidence << "]";
        EXPECT_EQ(c.category, s.category) << s.key;
    }
}

TEST(Signatures, EveryRefinementIdentifiesItsSample) {
    for (const auto& s : signatures()) {
        if (s.refines.empty())
            continue;
        const bool text = is_text_parent(s.refines);
        const Bytes base = parent_base(s.refines, s.pattern);
        ASSERT_TRUE(text || !base.empty()) << s.key << " refines " << s.refines << ", which has no sample";
        const Bytes b = sample_for(base, s.pattern, text ? '0' : 0);
        const auto c = classify(b, b.size(), parent_name(s.refines));
        EXPECT_EQ(c.format, s.key) << s.refines << " + " << s.pattern << " -> " << c.description << " ["
                                   << c.evidence << "]";
    }
}

TEST(Signatures, EveryTextFormatIsChosenByItsExtensions) {
    const std::map<std::string_view, std::string_view> content = {
        {"text", "Some words on a line.\nAnother line of words.\n"},
        {"json", "{\n  \"name\": \"value\"\n}\n"},
        {"xml", "<?xml version=\"1.0\"?>\n<root/>\n"},
    };
    for (const auto& t : text_formats()) {
        const Bytes b = fuzz::bytes_of(content.at(t.content));
        std::string_view exts = t.extensions;
        while (!exts.empty()) {
            const auto sp = exts.find(' ');
            const std::string ext(exts.substr(0, sp));
            exts = sp == std::string_view::npos ? std::string_view{} : exts.substr(sp + 1);
            const auto c = classify(b, b.size(), "sample." + ext);
            EXPECT_EQ(c.format, t.key) << "." << ext << " -> " << c.description << " [" << c.evidence << "]";
            EXPECT_EQ(c.category, t.category) << t.key;
        }
    }
}

TEST(Signatures, ExtensionsOfStandaloneSignaturesAreHints) {
    Bytes b(512);
    for (std::size_t i = 0; i < b.size(); ++i)
        b[i] = static_cast<std::uint8_t>(0x80 + i % 16);
    std::size_t hinted = 0;
    for (const auto& s : signatures()) {
        std::string_view exts = s.extensions;
        while (!exts.empty()) {
            const auto sp = exts.find(' ');
            const std::string ext(exts.substr(0, sp));
            exts = sp == std::string_view::npos ? std::string_view{} : exts.substr(sp + 1);
            if (signature_for_extension(ext) != &s)
                continue;
            const auto c = classify(b, b.size(), "sample." + ext);
            EXPECT_EQ(c.format, s.key) << "." << ext;
            EXPECT_EQ(c.confidence, Confidence::hint) << "." << ext;
            ++hinted;
        }
    }
    EXPECT_GT(hinted, 0u);
}

TEST(Signatures, TextBeginningWithAShortPrintableMagicStaysText) {
    for (const std::string_view s :
         {"DOS commands are listed below.\n", "MAC addresses of the lab machines\n",
          "ORC battle notes, chapter one\n"}) {
        const Bytes b = fuzz::bytes_of(s);
        EXPECT_EQ(classify(b, b.size(), "notes").format, "text") << s;
    }
    Bytes amiga = fuzz::bytes_of("DOS");
    amiga.resize(512, 0);
    EXPECT_EQ(classify(amiga, amiga.size(), "disk").format, "amiga-dos");
}

TEST(Signatures, OverAThousandDistinctFormats) {
    const auto all = known_formats();
    std::set<std::string> keys;
    for (const auto& f : all) {
        EXPECT_TRUE(keys.insert(f.key).second) << f.key;
        EXPECT_FALSE(f.description.empty()) << f.key;
    }
    EXPECT_GE(keys.size(), 1000u);
    for (const auto& s : fuzz::identify_samples())
        EXPECT_TRUE(keys.contains(s.expected)) << s.expected;
}
