// Settings that the content decides (D-0117): identification says what a block
// holds, LZMA, Brotli, and Kanzi get the values measured for it, from Maximum on a
// sample has to confirm them, a value set by hand stays, and `inspect` finds
// them in the finished archive.
#include "analysis/identify.hpp"
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "engine/content_settings.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/inspect.hpp"
#include "engine/optimizer.hpp"
#include "identify_samples.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <random>
#include <set>
#include <string>

using namespace packer;
using namespace packer::engine;
using Kind = Content::Kind;
namespace stdfs = std::filesystem;

namespace {

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const stdfs::path& p, const Bytes& b) {
    std::ofstream(p, std::ios::binary)
        .write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes words(std::size_t n) {
    static const char* const list[] = {"archive", "block",    "codec", "data",   "entropy", "format",
                                       "header",  "index",    "model", "packer", "ratio",   "stream",
                                       "verify",  "lossless", "Table", "window"};
    std::mt19937 g(3);
    std::string s;
    while (s.size() < n) {
        s += list[g() % 16];
        s += g() % 9 == 0 ? ".\n" : " ";
    }
    return Bytes(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(n));
}

// `bytes`-wide little-endian numbers whose low bytes are noise and whose high ones are not. Those of 4 bytes
// and more grow slowly.
Bytes numbers(std::size_t count, std::size_t bytes) {
    std::mt19937 g(4);
    Bytes b;
    std::uint64_t v = std::uint64_t{1} << (8 * bytes - 2);
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint64_t step = g() % 700;
        const std::uint64_t n = v + step;
        if (bytes >= 4)
            v = n;
        for (std::size_t k = 0; k < bytes; ++k)
            b.push_back(static_cast<std::uint8_t>(n >> (8 * k)));
    }
    return b;
}

void append(Bytes& b, const Bytes& more) {
    b.insert(b.end(), more.begin(), more.end());
}

// A shared object, or with an entry point an executable.
Bytes elf(std::uint16_t machine, bool big_endian, bool is_64, std::uint8_t entry = 0) {
    Bytes b(64, 0);
    const std::uint8_t start[] = {0x7f,
                                  'E',
                                  'L',
                                  'F',
                                  static_cast<std::uint8_t>(is_64 ? 2 : 1),
                                  static_cast<std::uint8_t>(big_endian ? 2 : 1),
                                  1};
    std::copy(std::begin(start), std::end(start), b.begin());
    if (big_endian) {
        fuzz::put_be16(b, 16, 3);
        fuzz::put_be16(b, 18, machine);
    } else {
        fuzz::put_le16(b, 16, entry ? 2 : 3);
        fuzz::put_le16(b, 18, machine);
        b[24] = entry;
    }
    append(b, numbers(40000, 4));
    return b;
}

Bytes npy(const std::string& type, std::size_t bytes) {
    std::string h = "{'descr': '" + type + "', 'fortran_order': False, 'shape': (30000,), }";
    h.resize(117, ' ');
    h += '\n';
    Bytes b = fuzz::bytes_of(std::string_view("\x93NUMPY\x01\x00", 8));
    b.resize(10);
    fuzz::put_le16(b, 8, static_cast<std::uint16_t>(h.size()));
    append(b, fuzz::bytes_of(h));
    append(b, numbers(30000, bytes));
    return b;
}

Bytes wav(std::uint16_t bits) {
    Bytes b = fuzz::bytes_of("RIFF");
    b.resize(44, 0);
    const Bytes sound = numbers(60000, bits / 8u);
    fuzz::put_le32(b, 4, static_cast<std::uint32_t>(36 + sound.size()));
    std::memcpy(b.data() + 8, "WAVEfmt ", 8);
    fuzz::put_le32(b, 16, 16);
    fuzz::put_le16(b, 20, 1);
    fuzz::put_le16(b, 22, 1);
    fuzz::put_le32(b, 24, 44100);
    fuzz::put_le32(b, 28, 44100u * (bits / 8u));
    fuzz::put_le16(b, 32, bits / 8);
    fuzz::put_le16(b, 34, bits);
    std::memcpy(b.data() + 36, "data", 4);
    fuzz::put_le32(b, 40, static_cast<std::uint32_t>(sound.size()));
    append(b, sound);
    return b;
}

Bytes bmp(std::uint16_t bits) {
    Bytes b(54, 0);
    const Bytes px = numbers(200 * 200, bits / 8u);
    b[0] = 'B', b[1] = 'M', b[10] = 54, b[26] = 1;
    fuzz::put_le32(b, 2, static_cast<std::uint32_t>(54 + px.size()));
    fuzz::put_le32(b, 14, 40);
    fuzz::put_le32(b, 18, 200);
    fuzz::put_le32(b, 22, 200);
    fuzz::put_le16(b, 28, bits);
    append(b, px);
    return b;
}

Bytes utf16(const Bytes& text) {
    Bytes b{0xff, 0xfe};
    for (const std::uint8_t c : text) {
        b.push_back(c);
        b.push_back(0);
    }
    return b;
}

Bytes ttf() {
    Bytes b{0, 1, 0, 0, 0, 10, 0, 0x80, 0, 3, 0, 0x20};
    for (int i = 0; i < 10; ++i) {
        append(b, fuzz::bytes_of("glyf"));
        b.resize(b.size() + 12, 0);
    }
    append(b, numbers(40000, 2));
    return b;
}

Bytes dna() {
    std::mt19937 g(5);
    std::string s = ">chrI\n";
    for (int i = 0; i < 120000; ++i) {
        s += "ACGT"[g() % 4];
        if (i % 60 == 59)
            s += '\n';
    }
    return fuzz::bytes_of(s);
}

Bytes markup(std::size_t bytes) {
    std::string s = "<?xml version=\"1.0\"?>\n<all>\n";
    for (std::size_t i = 0; s.size() < bytes; ++i)
        s += std::format("<item id=\"{}\"><name>n{}</name></item>\n", i, i * i % 977);
    return fuzz::bytes_of(s + "</all>\n");
}

Bytes html(std::size_t bytes) {
    std::string s = "<!DOCTYPE html>\n<html><head><title>a</title></head><body>\n";
    for (std::size_t i = 0; s.size() < bytes; ++i)
        s += std::format("<p id=\"{}\">n{}</p>\n", i, i * i % 977);
    return fuzz::bytes_of(s + "</body></html>\n");
}

Bytes csv(std::size_t rows) {
    std::string s = "id,name,value\n";
    for (std::size_t i = 0; i < rows; ++i)
        s += std::format("{},n{},{}\n", i, i * i % 977, i * 31 % 1009);
    return fuzz::bytes_of(s);
}

struct Sample {
    std::string name;
    Bytes bytes;
    Content content;
    std::string lzma;   // what LZMA and LZMA2 are set to; "" = nothing
    std::string brotli; // Brotli at quality 9
    std::string kanzi;  // Kanzi at level 5
};

std::vector<Sample> samples() {
    const std::string text = "content text", programs = "content programs", numbers = "content samples",
                      binary = "content binary", rows = "npostfix 3, ndirect 120";
    return {
        {"a.txt", words(200000), {Kind::text}, "lc 4, pb 0", "", ""},
        {"a.c", words(200000), {Kind::source}, "lc 4, pb 0", "", binary},
        {"a.xml", markup(200000), {Kind::markup}, "pb 0", "", text},
        {"a.html", html(200000), {Kind::html}, "pb 0", "", binary},
        {"a.csv", csv(20000), {Kind::table}, "lc 4, pb 1", "", ""},
        {"b.txt", utf16(words(100000)), {Kind::utf16}, "", "npostfix 1", text},
        {"a.fa", dna(), {Kind::dna}, "", "", "content DNA"},
        {"a.ttf", ttf(), {Kind::font}, "pb 1", "mode font", binary},
        {"a.exe", testsupport::synthetic_x86_pe(200000), {Kind::x86}, "lc 4", "", programs},
        {"arm64.so", elf(0xb7, false, true), {Kind::arm64}, "lc 2, lp 2", "npostfix 3", programs},
        {"arm.so", elf(0x28, false, false), {Kind::thumb}, "lp 1, pb 1", "npostfix 2", ""},
        {"arm", elf(0x28, false, false, 0x84), {Kind::arm}, "lc 2, lp 2", "npostfix 2", binary},
        {"thumb", elf(0x28, false, false, 0x85), {Kind::thumb}, "lp 1, pb 1", "npostfix 2", ""},
        {"ppc.so", elf(0x14, true, false), {Kind::powerpc}, "lc 2, lp 2", "npostfix 2", binary},
        {"sparc.so", elf(0x02, true, false), {Kind::sparc}, "lc 2, lp 2", "npostfix 2", ""},
        {"ia64.so", elf(0x32, false, true), {Kind::ia64}, "lc 0, lp 4, pb 4", "npostfix 3", binary},
        {"riscv.so", elf(0xf3, false, true), {Kind::riscv}, "lp 1, pb 1", "npostfix 3", ""},
        {"i2.npy", npy("<i2", 2), {Kind::integers, 2}, "lc 1, lp 1, pb 1", "npostfix 1", ""},
        {"i4.npy", npy("<i4", 4), {Kind::integers, 4}, "lc 1, lp 2, pb 1", rows, binary},
        {"u8.npy", npy("<u8", 8), {Kind::integers, 8}, "lc 1, lp 2, pb 1", rows, binary},
        {"f4.npy", npy("<f4", 4), {Kind::reals, 4}, "lc 0, lp 4, pb 3", rows, numbers},
        {"f8.npy", npy("<f8", 8), {Kind::reals, 8}, "lc 0, lp 4, pb 3", rows, binary},
        {"16.wav", wav(16), {Kind::samples, 2}, "lc 0, lp 1, pb 1", "", numbers},
        {"24.wav", wav(24), {Kind::samples, 3}, "", "", numbers},
        {"24.bmp", bmp(24), {Kind::pixels, 3}, "lc 4, pb 0", "", numbers},
        {"32.bmp", bmp(32), {Kind::pixels, 4}, "lc 4", rows, binary},
    };
}

// A profile in which `codec` packs every block alone: no filters, no transforms.
config::Profile only(std::string_view codec, std::uint32_t depth) {
    config::Profile p = *config::find_builtin("Balanced");
    for (auto& [key, setting] : p.codecs)
        setting.enabled = key == codec || key == "store";
    for (auto& [key, on] : p.transforms)
        on = false;
    p.optimization.analysis_depth = depth;
    if (codec == "brotli")
        p.codecs["brotli"].params["quality"] = 9;
    if (codec == "kanzi")
        p.codecs["kanzi"].params["level"] = 5;
    return p;
}

OptimizerConfig config_for(const config::Profile& p) {
    return make_optimizer_config(p, true, std::chrono::steady_clock::now());
}

BlockHint hint_for(const Content& c, std::uint64_t bytes) {
    BlockHint h;
    h.lane = "binary";
    h.contents[c] = bytes;
    return h;
}

// The settings that `inspect` finds for `codec`, each with its blocks.
std::map<std::string, std::uint64_t> settings_in(const stdfs::path& archive, std::string_view codec) {
    auto r = archive::ArchiveReader::open(archive);
    EXPECT_TRUE(r) << r.error().message;
    const ArchiveSummary s = summarize(*r);
    for (const auto& m : s.methods)
        if (m.key == codec)
            return {m.settings.begin(), m.settings.end()};
    ADD_FAILURE() << codec << " packed no block";
    return {};
}

} // namespace

TEST(ContentSettings, IdentificationSaysWhatABlockHolds) {
    for (const Sample& s : samples()) {
        const auto c = analysis::classify(s.bytes, s.bytes.size(), s.name);
        const Content content = content_of(c);
        EXPECT_EQ(content.kind, s.content.kind) << s.name << " is " << c.format;
        EXPECT_EQ(content.unit, s.content.unit) << s.name << " is " << c.format;
    }
    const Bytes uneven = fuzz::bytes_of("name,says\na,\"b, c\"\nd,e\n");
    EXPECT_EQ(content_of(analysis::classify(uneven, uneven.size(), "a.csv")).kind, Kind::table);
    EXPECT_EQ(content_of(analysis::classify(uneven, uneven.size(), "a.txt")).kind, Kind::text);
    // Headers that end early or name no width.
    for (const auto& s : fuzz::identify_samples()) {
        const auto c = analysis::classify(s.bytes, s.bytes.size(), s.name);
        EXPECT_TRUE(c.unit_bytes == 0 || s.name == "a.tga" || s.name == "utf16.txt")
            << s.name << " " << int{c.unit_bytes};
    }
    for (const char* type : {"<U8", "|b1", "|V12", "<f", ">f99", "<i4x"}) {
        const Bytes b = npy(type, 4);
        EXPECT_EQ(analysis::classify(b, b.size(), "a.npy").unit_bytes,
                  type == std::string_view("<i4x") ? 4 : 0)
            << type;
    }
}

TEST(ContentSettings, ABlockHasTheKindOfThreeQuartersOfIt) {
    const Content text{Kind::text}, code{Kind::arm64};
    EXPECT_EQ(most_of({}), Content{});
    EXPECT_EQ(most_of({{text, 100}}), text);
    EXPECT_EQ(most_of({{text, 77}, {code, 23}}), text);
    EXPECT_EQ(most_of({{text, 70}, {code, 30}}), Content{});
    // Kinds of text make text together, and one of them alone is itself.
    const Content source{Kind::source}, table{Kind::table};
    EXPECT_EQ(most_of({{source, 60}, {table, 40}}), text);
    EXPECT_EQ(most_of({{source, 80}, {table, 20}}), source);
    EXPECT_EQ(most_of({{source, 50}, {table, 20}, {code, 30}}), Content{});
}

// The content that Kanzi is given for each kind at each level: 1 is the general chain, and the others are
// those of its parameter. docs/benchmarks.md has the sizes that decided them.
TEST(ContentSettings, KanziGetsTheChainMeasuredForEachLevel) {
    const BlockMethod& kanzi = *Registry::instance().find("kanzi")->block;
    const auto at = [&](const Content& c) {
        std::string contents;
        for (std::int64_t level = 0; level <= 9; ++level) {
            ParamValues params = default_params(kanzi.info());
            params[0] = level;
            settle_by_content(kanzi, params, c);
            contents += std::to_string(settled(kanzi.info().params[2], params[2]));
        }
        return contents;
    };
    const auto behind_a_filter = [](Content c) {
        c.filtered = true;
        return c;
    };
    EXPECT_EQ(at({Kind::general}), "1111111111");
    EXPECT_EQ(at({Kind::text}), "1221111211");
    for (const Kind k : {Kind::source, Kind::html})
        EXPECT_EQ(at({k}), "1221166611");
    EXPECT_EQ(at({Kind::markup}), "1221121211");
    EXPECT_EQ(at({Kind::table}), "1221111111");
    EXPECT_EQ(at({Kind::utf16}), "1221121111");
    EXPECT_EQ(at({Kind::dna}), "1511655511");
    EXPECT_EQ(at({Kind::font}), "1116666611");
    for (const Kind k : {Kind::x86, Kind::arm64})
        EXPECT_EQ(at({k}), "1333133311");
    EXPECT_EQ(at(behind_a_filter({Kind::x86})), "1111666611");
    EXPECT_EQ(at(behind_a_filter({Kind::arm64})), "1111166611");
    for (const Kind k : {Kind::arm, Kind::powerpc})
        EXPECT_EQ(at({k}), "1111661611");
    for (const Kind k : {Kind::sparc, Kind::riscv})
        EXPECT_EQ(at({k}), "1111611611");
    EXPECT_EQ(at({Kind::ia64}), "1111666611");
    EXPECT_EQ(at({Kind::thumb}), "1111111611");
    EXPECT_EQ(at(behind_a_filter({Kind::arm})), "1111116611");
    for (const Kind k : {Kind::powerpc, Kind::sparc})
        EXPECT_EQ(at(behind_a_filter({k})), "1111666611");
    EXPECT_EQ(at({Kind::integers, 2}), "1441111611");
    EXPECT_EQ(at({Kind::integers, 4}), "1416666611");
    EXPECT_EQ(at({Kind::integers, 8}), "1416666111");
    EXPECT_EQ(at({Kind::reals, 4}), "1441144411");
    EXPECT_EQ(at({Kind::reals, 8}), "1116666111");
    EXPECT_EQ(at({Kind::samples, 2}), "1441144411");
    EXPECT_EQ(at({Kind::samples, 3}), "1141141111");
    EXPECT_EQ(at({Kind::pixels, 3}), "1441144411");
    EXPECT_EQ(at({Kind::pixels, 4}), "1444466611");
    for (const Kind k : {Kind::integers, Kind::reals, Kind::samples, Kind::pixels})
        EXPECT_EQ(at(behind_a_filter({k, 4})), "1111111111");
}

// The one thing that all of this is for: each kind gets its setting without being asked for it, in the
// archive that `create` writes, and comes back as it was.
TEST(ContentSettings, EveryKindGetsItsSettingWithoutBeingAsked) {
    const testsupport::TempDir t;
    for (const char* codec : {"lzma2", "lzma", "brotli", "kanzi"})
        for (const Sample& s : samples()) {
            SCOPED_TRACE(std::format("{} {}", codec, s.name));
            const auto dir = t / codec / s.name;
            stdfs::create_directories(dir);
            write_file(dir / s.name, s.bytes);
            CreateOptions o;
            o.inputs = {dir / s.name};
            o.output = dir / "a.pkra";
            o.profile = only(codec, 1);
            o.deterministic = true;
            Progress pr;
            const auto made = create_archive(o, pr);
            ASSERT_TRUE(made) << made.error().message;
            const std::string& expected = codec == std::string_view("brotli")  ? s.brotli
                                          : codec == std::string_view("kanzi") ? s.kanzi
                                                                               : s.lzma;
            ASSERT_EQ(made->decisions.size(), 1u);
            const BlockDecision& d = made->decisions[0];
            EXPECT_TRUE(expected.empty() ? d.setting.empty() : d.setting.ends_with(": " + expected))
                << d.setting;
            // Brotli's distance codes stand behind a header of varying length: `inspect` does not look for
            // them.
            const auto found = settings_in(o.output, codec);
            if (expected.empty() || expected.starts_with("npostfix")) {
                EXPECT_TRUE(found.empty()) << found.begin()->first;
            } else {
                EXPECT_EQ(found, (std::map<std::string, std::uint64_t>{{expected, 1}}));
            }
            ExtractOptions x;
            x.archive = o.output;
            x.destination = dir / "x";
            Progress px;
            const auto got = extract_archive(x, px);
            ASSERT_TRUE(got) << got.error().message;
            EXPECT_EQ(read_file(dir / "x" / s.name), s.bytes);
        }
}

// What is called text here is a table of 32-bit numbers, for which the setting for text is the wrong one.
TEST(ContentSettings, FromMaximumOnASampleHasToConfirmIt) {
    const Bytes table = numbers(200000, 4);
    const Content text{Kind::text};
    for (const char* codec : {"lzma2", "lzma"}) {
        SCOPED_TRACE(codec);
        const auto balanced =
            optimize_block(table, hint_for(text, table.size()), config_for(only(codec, 1)), {});
        ASSERT_TRUE(balanced) << balanced.error().message;
        EXPECT_EQ(balanced->decision.setting, "text: lc 4, pb 0");
        const auto maximum =
            optimize_block(table, hint_for(text, table.size()), config_for(only(codec, 2)), {});
        ASSERT_TRUE(maximum) << maximum.error().message;
        EXPECT_EQ(maximum->decision.setting, "");
        EXPECT_LT(maximum->block.payload.size(), balanced->block.payload.size());
        EXPECT_TRUE(std::ranges::any_of(maximum->decision.candidates, [](const CandidateResult& c) {
            return c.note.find("without that setting") != std::string::npos;
        }));

        const auto right = optimize_block(table, hint_for({Kind::integers, 4}, table.size()),
                                          config_for(only(codec, 2)), {});
        ASSERT_TRUE(right) << right.error().message;
        EXPECT_EQ(right->decision.setting, "4-byte integers: lc 1, lp 2, pb 1");
        EXPECT_LT(right->block.payload.size(), maximum->block.payload.size());
    }
}

TEST(ContentSettings, AValueSetByHandStays) {
    const Bytes text = words(200000);
    const auto pack = [&](const char* codec, const std::map<std::string, std::int64_t>& values) {
        config::Profile p = only(codec, 1);
        for (const auto& [key, v] : values)
            p.codecs[codec].params[key] = v;
        auto r = optimize_block(text, hint_for({Kind::text}, text.size()), config_for(p), {});
        EXPECT_TRUE(r) << r.error().message;
        return r ? r->decision.setting : std::string("failed");
    };
    EXPECT_EQ(pack("lzma2", {}), "text: lc 4, pb 0");
    EXPECT_EQ(pack("lzma2", {{"pb", 2}}), "text: lc 4");
    EXPECT_EQ(pack("lzma2", {{"lc", 3}}), "text: pb 0");
    EXPECT_EQ(pack("lzma2", {{"lc", 3}, {"lp", 0}, {"pb", 2}}), "");
    EXPECT_EQ(pack("lzma2", {{"lp", 2}}), "") << "lc 4 does not go with lp 2";
    EXPECT_EQ(pack("lzma", {{"lc", 0}}), "text: pb 0");
}

// The filter decides what the codec sees.
TEST(ContentSettings, BehindAFilterTheSettingIsTheFilters) {
    const auto filter = [](std::string_view key) { return Registry::instance().find(key); };
    const Content general;
    const auto behind_it = [&](std::string_view key, ParamValues params) {
        return behind(general, filter(key)->info, params);
    };
    EXPECT_EQ(behind_it("bcj-x86", {}).kind, Kind::x86);
    EXPECT_EQ(behind_it("bcj-arm64", {}).kind, Kind::arm64);
    EXPECT_EQ(behind_it("bcj-armthumb", {}).kind, Kind::thumb);
    EXPECT_EQ(behind_it("bcj-arm", {}).kind, Kind::arm);
    EXPECT_EQ(behind_it("bcj-ppc", {}).kind, Kind::powerpc);
    EXPECT_EQ(behind_it("bcj-sparc", {}).kind, Kind::sparc);
    EXPECT_EQ(behind_it("bcj-ia64", {}).kind, Kind::ia64);
    EXPECT_EQ(behind_it("bcj-riscv", {}).kind, Kind::riscv);
    EXPECT_EQ(behind_it("delta", {4}), (Content{Kind::integers, 4, true}));
    EXPECT_EQ(behind({Kind::reals, 8}, filter("delta")->info, {4}), (Content{Kind::reals, 4, true}));
    const MethodInfo& shuffle = filter("byte-shuffle")->info;
    EXPECT_EQ(behind({Kind::reals, 8}, shuffle, default_params(shuffle)), (Content{Kind::general, 0, true}));
    // Kanzi's own transform for programs finds nothing behind a filter for them.
    const BlockMethod& kanzi = *filter("kanzi")->block;
    ParamValues params = default_params(kanzi.info());
    EXPECT_EQ(settle_by_content(kanzi, params, behind_it("bcj-x86", {})), "");
    EXPECT_EQ(settle_by_content(kanzi, params, {Kind::x86}), "x86 code: content programs");
    params = default_params(kanzi.info());
    params[0] = 5;
    EXPECT_EQ(settle_by_content(kanzi, params, behind_it("bcj-x86", {})), "x86 code: content binary");
}
