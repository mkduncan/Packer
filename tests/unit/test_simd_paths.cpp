// Cross-configuration decoding across processor paths and a DEFLATE
// differential test (Section 31.7, D-0052). Packer has no SIMD code of its
// own; BLAKE3 and libdeflate choose theirs at run time. BLAKE3's
// implementations are selected in turn here and checked against the upstream
// test vectors; libdeflate's are chosen once per process, so
// tests/unit/simd_paths.cmake runs this program once per setting of its test
// switch LIBDEFLATE_DISABLE_CPU_FEATURES and compares the digests it prints.
// libdeflate is also checked against zlib, an independent implementation, in
// both directions.
#include <algorithm>
#include <blake3.h>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <libdeflate.h>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>
#include <zlib.h>

extern "C" {
int packer_test_blake3_detect(void);
void packer_test_blake3_select(int features);
extern volatile std::uint32_t libdeflate_x86_cpu_features;
}

namespace {

std::vector<std::string> inputs() {
    std::string text;
    for (int i = 0; text.size() < 300000; ++i)
        text += std::format("line {} of a log, value {}\n", i, (i * 7919) % 1000);
    std::string noise(200000, '\0');
    std::uint32_t x = 12345;
    for (auto& c : noise) {
        x = x * 1103515245u + 12345u;
        c = static_cast<char>(x >> 24);
    }
    std::string mixed;
    for (std::size_t i = 0; i < 40; ++i)
        mixed += i % 2 ? noise.substr(i * 1000, 3000) : text.substr(i * 500, 5000);
    return {"",
            "a",
            std::string(1, '\0'),
            text.substr(0, 100),
            text.substr(0, 1 << 16),
            noise.substr(0, 65537),
            std::string(150000, '\0'),
            mixed,
            text,
            noise};
}

std::string hex(const std::uint8_t* p, std::size_t n) {
    std::string s;
    for (std::size_t i = 0; i < n; ++i)
        s += std::format("{:02x}", p[i]);
    return s;
}

// The digest of `in`, fed in pieces of 1, 63, 1000, 4097, and 65536 bytes in turn.
std::string blake3_hex(const std::string& in, std::size_t out_len) {
    blake3_hasher h;
    blake3_hasher_init(&h);
    static constexpr std::size_t pieces[] = {1, 63, 1000, 4097, 65536};
    for (std::size_t at = 0, k = 0; at < in.size(); ++k) {
        const std::size_t n = std::min(pieces[k % 5], in.size() - at);
        blake3_hasher_update(&h, in.data() + at, n);
        at += n;
    }
    std::vector<std::uint8_t> out(out_len);
    blake3_hasher_finalize(&h, out.data(), out.size());
    return hex(out.data(), out.size());
}

std::string zlib_inflate(const std::string& in, int window_bits, std::size_t size) {
    z_stream s{};
    if (inflateInit2(&s, window_bits) != Z_OK)
        return "inflateInit2 failed";
    std::string out(size + 1, '\0'); // a spare byte shows any output beyond the expected size
    s.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    s.avail_in = static_cast<uInt>(in.size());
    s.next_out = reinterpret_cast<Bytef*>(out.data());
    s.avail_out = static_cast<uInt>(out.size());
    const int rc = inflate(&s, Z_FINISH);
    out.resize(s.total_out);
    inflateEnd(&s);
    return rc == Z_STREAM_END ? out : std::format("inflate returned {}", rc);
}

std::string zlib_deflate(const std::string& in, int level) {
    z_stream s{};
    if (deflateInit2(&s, level, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return {};
    std::string out(deflateBound(&s, static_cast<uLong>(in.size())), '\0');
    s.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    s.avail_in = static_cast<uInt>(in.size());
    s.next_out = reinterpret_cast<Bytef*>(out.data());
    s.avail_out = static_cast<uInt>(out.size());
    const int rc = deflate(&s, Z_FINISH);
    out.resize(s.total_out);
    deflateEnd(&s);
    return rc == Z_STREAM_END ? out : std::string{};
}

} // namespace

TEST(SimdPaths, EveryBlake3ImplementationMatchesTheUpstreamVectors) {
    const int detected = packer_test_blake3_detect();
    // blake3_dispatch.c: SSE2 1, SSSE3 2, SSE4.1 4, AVX 8, AVX2 16, AVX-512F 32, AVX-512VL 64.
    const std::vector<std::pair<std::string, int>> levels = {
        {"portable", 0}, {"sse2", 1}, {"sse4.1", 7}, {"avx2", 31}, {"avx512", 127}};
    std::ifstream f(std::filesystem::path(PACKER_BLAKE3_VECTORS), std::ios::binary);
    ASSERT_TRUE(f) << PACKER_BLAKE3_VECTORS;
    const auto doc = nlohmann::json::parse(f);
    ASSERT_GE(doc.at("cases").size(), 20u);
    std::string tested, untested;
    std::vector<std::string> reference;
    for (const auto& [name, mask] : levels) {
        if ((detected & mask) != mask) {
            untested += (untested.empty() ? "" : ",") + name;
            continue;
        }
        tested += (tested.empty() ? "" : ",") + name;
        packer_test_blake3_select(mask);
        for (const auto& c : doc.at("cases")) {
            const auto n = c.at("input_len").get<std::size_t>();
            std::string in(n, '\0');
            for (std::size_t i = 0; i < n; ++i)
                in[i] = static_cast<char>(i % 251);
            const auto want = c.at("hash").get<std::string>();
            EXPECT_EQ(blake3_hex(in, want.size() / 2), want) << name << ", input_len " << n;
        }
        std::vector<std::string> digests;
        for (const auto& in : inputs())
            digests.push_back(blake3_hex(in, 32));
        if (reference.empty())
            reference = digests;
        else
            EXPECT_EQ(digests, reference) << name;
    }
    packer_test_blake3_select(detected);
    std::printf("BLAKE3 implementations tested: %s; not supported by this processor: %s\n", tested.c_str(),
                untested.empty() ? "none" : untested.c_str());
    RecordProperty("tested", tested);
    RecordProperty("untested", untested);
}

TEST(SimdPaths, LibdeflateAndZlibAgreeInBothDirections) {
    std::uint32_t digest = 0; // over every libdeflate output, compared across processor paths
    auto fold = [&](const void* p, std::size_t n) {
        digest =
            static_cast<std::uint32_t>(crc32(digest, static_cast<const Bytef*>(p), static_cast<uInt>(n)));
    };
    libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    ASSERT_NE(d, nullptr);
    for (const auto& in : inputs()) {
        const auto* p = reinterpret_cast<const Bytef*>(in.data());
        for (const std::size_t off : {0, 1, 3, 7}) {
            if (off > in.size())
                continue;
            const auto n = in.size() - off;
            const auto c = libdeflate_crc32(0, p + off, n);
            const auto a = libdeflate_adler32(1, p + off, n);
            EXPECT_EQ(c, crc32(0, p + off, static_cast<uInt>(n))) << in.size() << " bytes at " << off;
            EXPECT_EQ(a, adler32(1, p + off, static_cast<uInt>(n))) << in.size() << " bytes at " << off;
            fold(&c, sizeof c);
            fold(&a, sizeof a);
        }
        for (const int level : {1, 6, 9, 12}) {
            libdeflate_compressor* comp = libdeflate_alloc_compressor(level);
            ASSERT_NE(comp, nullptr);
            const std::string what = std::format("{} bytes, libdeflate level {}", in.size(), level);
            std::string raw(libdeflate_deflate_compress_bound(comp, in.size()), '\0');
            raw.resize(libdeflate_deflate_compress(comp, in.data(), in.size(), raw.data(), raw.size()));
            EXPECT_EQ(zlib_inflate(raw, -15, in.size()), in) << what;
            std::string z(libdeflate_zlib_compress_bound(comp, in.size()), '\0');
            z.resize(libdeflate_zlib_compress(comp, in.data(), in.size(), z.data(), z.size()));
            EXPECT_EQ(zlib_inflate(z, 15, in.size()), in) << what << ", zlib format";
            std::string gz(libdeflate_gzip_compress_bound(comp, in.size()), '\0');
            gz.resize(libdeflate_gzip_compress(comp, in.data(), in.size(), gz.data(), gz.size()));
            EXPECT_EQ(zlib_inflate(gz, 31, in.size()), in) << what << ", gzip format";
            fold(raw.data(), raw.size());
            fold(z.data(), z.size());
            fold(gz.data(), gz.size());
            libdeflate_free_compressor(comp);
        }
        for (const int level : {1, 6, 9}) {
            const std::string z = zlib_deflate(in, level);
            ASSERT_FALSE(z.empty());
            std::string back(in.size(), '\0');
            std::size_t actual = 0;
            EXPECT_EQ(libdeflate_deflate_decompress(d, z.data(), z.size(), back.data(), back.size(), &actual),
                      LIBDEFLATE_SUCCESS)
                << in.size() << " bytes, zlib level " << level;
            back.resize(actual);
            EXPECT_EQ(back, in) << in.size() << " bytes, zlib level " << level;
        }
    }
    libdeflate_free_decompressor(d);
    const std::uint32_t features = libdeflate_x86_cpu_features;
    std::printf("libdeflate processor features 0x%08x, output digest %08x\n", static_cast<unsigned>(features),
                static_cast<unsigned>(digest));
    RecordProperty("features", std::format("0x{:08x}", features));
    RecordProperty("digest", std::format("{:08x}", digest));
}
