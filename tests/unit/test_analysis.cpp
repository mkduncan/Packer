#include "analysis/identify.hpp"
#include "identify_samples.hpp"

#include <gtest/gtest.h>
#include <random>
#include <set>

using namespace packer;
using namespace packer::analysis;

TEST(Identify, EverySampleGetsItsFormat) {
    for (const auto& s : fuzz::identify_samples()) {
        const auto c = classify(s.bytes, s.bytes.size(), s.name);
        EXPECT_EQ(c.format, s.expected) << s.name << ": " << c.description << " [" << c.evidence << "]";
        EXPECT_FALSE(c.extension_mismatch) << s.name;
        EXPECT_FALSE(c.evidence.empty()) << s.name;
        EXPECT_FALSE(c.candidate_codecs.empty()) << s.name;
        for (const auto& t : c.recommended_transforms)
            EXPECT_TRUE(transform_status(t).starts_with("available ("))
                << s.name << " -> " << t << ": " << transform_status(t);
    }
}

TEST(Identify, SamplesCoverEveryCategory) {
    std::set<Category> seen;
    for (const auto& s : fuzz::identify_samples())
        seen.insert(classify(s.bytes, s.bytes.size(), s.name).category);
    Bytes noise(4096);
    std::mt19937 rng(7);
    for (auto& b : noise)
        b = static_cast<std::uint8_t>(rng());
    seen.insert(classify(noise, noise.size(), "blob").category);
    for (int c = 0; c <= static_cast<int>(Category::binary); ++c)
        EXPECT_TRUE(seen.contains(static_cast<Category>(c))) << category_name(static_cast<Category>(c));
}

TEST(Identify, StructuralValidatorsLowerConfidenceOfDamagedHeaders) {
    auto png = fuzz::identify_samples()[0].bytes;
    ASSERT_EQ(classify(png, png.size(), "a.png").confidence, Confidence::high);
    png[30] ^= 0xff; // IHDR CRC
    const auto c = classify(png, png.size(), "a.png");
    EXPECT_EQ(c.format, "png");
    EXPECT_EQ(c.confidence, Confidence::medium);
    EXPECT_EQ(c.risk, Risk::medium);
    EXPECT_NE(c.evidence.find("structure check failed"), std::string::npos);
}

TEST(Identify, ContentWinsOverExtension) {
    const Bytes text = fuzz::bytes_of("plain words in a file that claims to be a photo\n");
    const auto c = classify(text, text.size(), "holiday.jpg");
    EXPECT_EQ(c.format, "text");
    EXPECT_TRUE(c.extension_mismatch);
    EXPECT_EQ(c.risk, Risk::medium);
}

TEST(Identify, ExtensionIsOnlyAHintWhenContentIsInconclusive) {
    Bytes b(512);
    for (std::size_t i = 0; i < b.size(); ++i)
        b[i] = static_cast<std::uint8_t>(0x80 + i % 16); // not text, no signature
    const auto hinted = classify(b, b.size(), "track.mp3");
    EXPECT_EQ(hinted.format, "mp3");
    EXPECT_EQ(hinted.confidence, Confidence::hint);
    const auto plain = classify(b, b.size(), "track");
    EXPECT_EQ(plain.format, "unknown");
    EXPECT_EQ(plain.category, Category::binary);
}

TEST(Identify, EntropyAndCompressibility) {
    EXPECT_EQ(entropy({}), 0.0);
    Bytes zeros(1000, 0);
    EXPECT_EQ(entropy(zeros), 0.0);
    Bytes ramp(256 * 16);
    for (std::size_t i = 0; i < ramp.size(); ++i)
        ramp[i] = static_cast<std::uint8_t>(i);
    EXPECT_NEAR(entropy(ramp), 8.0, 1e-9);

    Bytes noise(65536);
    std::mt19937 rng(11);
    for (auto& b : noise)
        b = static_cast<std::uint8_t>(rng());
    const auto n = classify(noise, noise.size(), "random.bin");
    EXPECT_GT(n.entropy, 7.9);
    EXPECT_EQ(n.compressibility, Compressibility::none);
    EXPECT_EQ(n.estimated_ratio, 1.0);
    EXPECT_EQ(content_group(n), "compressed");
    EXPECT_EQ(n.candidate_codecs.front(), "store");

    std::string words;
    while (words.size() < 20000)
        words += "lorem ipsum dolor sit amet consectetur ";
    const Bytes t = fuzz::bytes_of(words);
    const auto c = classify(t, t.size(), "a.txt");
    EXPECT_EQ(c.compressibility, Compressibility::high);
    EXPECT_LT(c.estimated_ratio, 0.5);
    EXPECT_EQ(content_group(c), "text");
}

// TIFF stands for the formats that hold compressed or plain data.
TEST(Identify, PlainPixelsInATiffAreNotCompressedData) {
    auto tiff = [](std::uint32_t range, std::size_t size = 70000) {
        Bytes b{'I', 'I', 42, 0, 8, 0, 0, 0};
        std::mt19937 rng(5);
        while (b.size() < size)
            b.push_back(static_cast<std::uint8_t>(rng() % range + rng() % range));
        return classify(b, b.size(), "scan.tif");
    };
    const auto plain = tiff(128);
    EXPECT_EQ(plain.format, "tiff");
    EXPECT_GT(plain.entropy, 7.5);
    EXPECT_LT(plain.entropy, 7.9);
    EXPECT_NE(plain.compressibility, Compressibility::none);
    EXPECT_LT(plain.estimated_ratio, 0.9);
    EXPECT_EQ(content_group(plain), "mixed");
    EXPECT_EQ(content_group(tiff(128, 60000)), "binary");
    const auto packed = tiff(256);
    EXPECT_EQ(packed.compressibility, Compressibility::none);
    EXPECT_EQ(content_group(packed), "compressed");
}

TEST(Identify, ReadsAtMostTheHeadBound) {
    Bytes big(1u << 20, 'a');
    const auto c = classify(big, big.size(), "big.txt");
    EXPECT_EQ(c.inspected_bytes, kHeadBytes);
    EXPECT_EQ(c.format, "text");
}

TEST(Identify, GroupsAndTransformRecommendations) {
    auto find = [](std::string_view key) {
        for (auto& s : fuzz::identify_samples())
            if (s.expected == key)
                return classify(s.bytes, s.bytes.size(), s.name);
        ADD_FAILURE() << key;
        return Classification{};
    };
    EXPECT_EQ(content_group(find("pe")), "executable");
    EXPECT_EQ(find("pe").recommended_transforms, (std::vector<std::string>{"bcj2-x86", "bcj-x86"}));
    EXPECT_EQ(content_group(find("jpeg")), "compressed");
    EXPECT_EQ(find("jpeg").recommended_transforms, (std::vector<std::string>{"jpeg-recompress", "jpeg-jxl"}));
    EXPECT_TRUE(find("webp").recommended_transforms.empty()); // lossy VP8 sample
    {
        const Bytes vp8l{'R', 'I', 'F', 'F', 16, 0, 0, 0, 'W',  'E', 'B', 'P',
                         'V', 'P', '8', 'L', 4,  0, 0, 0, 0x2F, 0,   0,   0};
        EXPECT_EQ(classify(vp8l, vp8l.size(), "sprite.webp").recommended_transforms,
                  std::vector<std::string>{"webp-recompress"});
        const Bytes jxl_cs{0xFF, 0x0A, 0x00, 0x10, 0x00, 0x00};
        EXPECT_EQ(classify(jxl_cs, jxl_cs.size(), "sprite.jxl").recommended_transforms,
                  std::vector<std::string>{"jxl-recompress"});
    }
    EXPECT_EQ(content_group(find("json")), "text");
    EXPECT_EQ(content_group(find("sqlite")), "binary");
    EXPECT_EQ(content_group(find("coff")), "object");
    EXPECT_TRUE(find("coff").recommended_transforms.empty());
    EXPECT_EQ(content_group(find("ar")), "object");
    EXPECT_EQ(find("ar").recommended_transforms, std::vector<std::string>{"container-decompose"});
    EXPECT_EQ(find("gzip").recommended_transforms, std::vector<std::string>{"deflate-recompress"});
    EXPECT_EQ(find("bzip2").recommended_transforms, std::vector<std::string>{"bzip2-recompress"});
    EXPECT_EQ(find("xz").recommended_transforms, std::vector<std::string>{"xz-recompress"});
    EXPECT_EQ(find("zstd").recommended_transforms, std::vector<std::string>{"zstd-recompress"});
    EXPECT_EQ(find("lz4").recommended_transforms, std::vector<std::string>{"lz4-recompress"});
    EXPECT_EQ(find("wav").recommended_transforms,
              (std::vector<std::string>{"wav-takx", "wav-flac", "delta"}));
    EXPECT_EQ(transform_status("wav-flac"), "available (WAVE PCM audio as FLAC (libFLAC 1.5.0))");
    EXPECT_EQ(transform_status("deflate-recompress"),
              "available (DEFLATE reconstruction (zlib 1.3.1, libdeflate 1.24, Zopfli 1.0.3))");
    EXPECT_EQ(transform_status("bzip2-recompress"), "available (bzip2 reconstruction (libbzip2 1.0.8))");
    EXPECT_EQ(transform_status("zstd-recompress"), "available (Zstandard reconstruction (zstd 1.6.0))");
    EXPECT_EQ(transform_status("lz4-recompress"), "available (LZ4 frame reconstruction (lz4 1.10.0))");
    EXPECT_EQ(transform_status("xz-recompress"), "available (XZ reconstruction (liblzma 5.8.4))");
    EXPECT_TRUE(transform_status("brotli-recompress").starts_with("available ("))
        << transform_status("brotli-recompress");
    EXPECT_TRUE(transform_status("snappy-recompress").starts_with("available ("))
        << transform_status("snappy-recompress");
    EXPECT_TRUE(transform_status("lzma-recompress").starts_with("available ("))
        << transform_status("lzma-recompress");
    EXPECT_TRUE(transform_status("webp-recompress").starts_with("available ("))
        << transform_status("webp-recompress");
    EXPECT_TRUE(transform_status("jxl-recompress").starts_with("available ("))
        << transform_status("jxl-recompress");
    EXPECT_TRUE(transform_status("image-recompress").starts_with("available ("))
        << transform_status("image-recompress");
    EXPECT_TRUE(transform_status("jpeg-jxl").starts_with("available (")) << transform_status("jpeg-jxl");
    EXPECT_EQ(transform_status("bcj-x86"), "available (BCJ x86)");
    EXPECT_EQ(transform_status("bcj2-x86"), "available (BCJ2 x86 branch conversion)");
    EXPECT_EQ(transform_status("jpeg-recompress"), "available (Brunsli JPEG repacking)");
    EXPECT_EQ(transform_status("container-decompose"), "available (Container decomposition)");
    EXPECT_TRUE(transform_status("stream-recompress").starts_with("format-specific rebuilders available"))
        << transform_status("stream-recompress");
    EXPECT_EQ(transform_status("stream-recompress").find("not implemented"), std::string::npos);
    EXPECT_EQ(transform_status("unknown-transform"), "not available in this build");
    EXPECT_EQ(find("zip").recommended_transforms,
              (std::vector<std::string>{"container-decompose", "deflate-recompress"}));
}

TEST(Identify, Utf16ByteOrderMarkIsNotMpegAudio) {
    const Bytes b{0xff, 0xfe, 'h', 0, 'i', 0};
    EXPECT_EQ(classify(b, b.size(), "x").format, "text-utf16");
}

namespace {
Bytes utf16le(std::string_view s) {
    Bytes b{0xff, 0xfe};
    for (const char c : s)
        b.insert(b.end(), {static_cast<std::uint8_t>(c), 0});
    return b;
}
} // namespace

// Formats found by a real-file check (D-0077): UTF-16 text goes through the
// same text rules as 8-bit text, delimited text is refined like plain text,
// and one terminating NUL does not make a file binary.
TEST(Identify, Utf16TextIsClassifiedLike8BitText) {
    const Bytes inf = utf16le("; setup\r\n[Version]\r\nSignature=\"$Windows NT$\"\r\nClass=Monitor\r\n");
    auto c = classify(inf, inf.size(), "monitor");
    EXPECT_EQ(c.format, "windows-inf") << c.evidence;
    EXPECT_NE(c.evidence.find("UTF-16LE"), std::string::npos) << c.evidence;
    EXPECT_EQ(content_group(c), "text");
    const Bytes xml = utf16le("<?xml version=\"1.0\" encoding=\"UTF-16\"?><root/>");
    EXPECT_EQ(classify(xml, xml.size(), "a.dat").format, "xml");
    const Bytes vbs = utf16le("Option Explicit\r\nWScript.Echo \"hi\"\r\n");
    EXPECT_EQ(classify(vbs, vbs.size(), "a.vbs").format, "vbscript");
    const Bytes plain = utf16le("plain words in UTF-16\r\n");
    EXPECT_EQ(classify(plain, plain.size(), "notes").format, "text-utf16");
}

TEST(Identify, DelimitedTextIsRefinedAndTakesItsTextFormat) {
    // One comma on every line, so the delimiter heuristic calls it csv.
    const Bytes inf =
        fuzz::bytes_of("; driver, setup\r\n[Version],\r\nSignature=\"$Windows NT$\",\r\nA=1,2\r\n");
    EXPECT_EQ(classify(inf, inf.size(), "driver").format, "windows-inf");
    EXPECT_EQ(classify(inf, inf.size(), "driver.inf").format, "windows-inf");
    const Bytes rows = fuzz::bytes_of("a,b,c\n1,2,3\n4,5,6\n");
    EXPECT_EQ(classify(rows, rows.size(), "data").format, "csv");
}

TEST(Identify, OneTerminatingNulKeepsTextText) {
    Bytes rtf = fuzz::bytes_of(R"({\rtf1\ansi\deff0 {\fonttbl{\f0 Arial;}} License terms.\par })");
    rtf.push_back(0);
    EXPECT_EQ(classify(rtf, rtf.size(), "license.rtf").format, "rtf");
    // Not when the head is cut off, and not for longer zero padding.
    EXPECT_NE(classify(rtf, rtf.size() + 100, "license").format, "rtf");
    Bytes padded = fuzz::bytes_of("plain words\n");
    padded.resize(64, 0);
    EXPECT_FALSE(classify(padded, padded.size(), "notes").text_content);
    EXPECT_NE(classify(padded, padded.size(), "notes").format, "text");
}

TEST(Identify, MarkupWithoutDeclarationIsXmlAndHtmlWithSvgIsHtml) {
    const Bytes plain = fuzz::bytes_of("<settings mode=\"fast\">\r\n  <item/>\r\n</settings>\r\n");
    EXPECT_EQ(classify(plain, plain.size(), "a.unknownext").format, "xml");
    // The text refinements that match such markup still apply (D-0080): an
    // SDK-style project is not just a .csproj text format.
    const Bytes proj =
        fuzz::bytes_of("<Project Sdk=\"Microsoft.NET.Sdk\">\r\n  <PropertyGroup/>\r\n</Project>\r\n");
    EXPECT_EQ(classify(proj, proj.size(), "a.unknownext").format, "msbuild-sdk-project");
    EXPECT_EQ(classify(proj, proj.size(), "a.csproj").format, "msbuild-sdk-project");
    const Bytes tmpl = fuzz::bytes_of("<VSTemplate Version=\"3.0.0\" Type=\"Item\" "
                                      "xmlns=\"http://schemas.microsoft.com/developer/vstemplate/2005\">\r\n"
                                      "</VSTemplate>\r\n");
    EXPECT_EQ(classify(tmpl, tmpl.size(), "a.vstemplate").format, "vstemplate");
    const Bytes fragment = fuzz::bytes_of("<div><p>hello</p></div>\n");
    EXPECT_EQ(classify(fragment, fragment.size(), "part.html").format, "html");
    const Bytes md = fuzz::bytes_of("<p align=\"center\">Title</p>\n\n# Heading\n");
    EXPECT_EQ(classify(md, md.size(), "README.md").format, "md");
    const Bytes lt = fuzz::bytes_of("<3 notes without markup\n");
    EXPECT_EQ(classify(lt, lt.size(), "notes").format, "text");
    const Bytes page = fuzz::bytes_of("<!DOCTYPE html><html><body><svg width=\"10\"></svg></body></html>\n");
    EXPECT_EQ(classify(page, page.size(), "a.html").format, "html");
}
