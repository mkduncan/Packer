// Phase 1 static-link feasibility probe: calls one entry point of every
// integrated engine library so the linker must resolve each one statically.
#include <FLAC/stream_encoder.h>
#include <Ppmd7.h>
#include <blake3.h>
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <brunsli/decode.h>
#include <bzlib.h>
#include <charls/charls.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <kanzi/transform/TransformFactory.hpp>
#include <libbsc/libbsc.h>
#include <libdeflate.h>
#include <libzpaq.h>
#include <lz4.h>
#include <lzfse/lzfse.h>
#include <lzma.h>
#include <snappy.h>
#include <sodium.h>
#include <takx/takx.h>
#include <webp/decode.h>
#include <webp/encode.h>
#include <zlib.h>
#include <zopfli/zopfli.h>
#include <zstd.h>
#define XXH_INLINE_ALL
#include <cstdio>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <xxhash.h>

void libzpaq::error(const char* msg) {
    throw std::runtime_error(msg);
}
extern "C" void bz_internal_error(int) {
    std::abort();
}

int main() {
    int ok = 0;
    ok += ZSTD_versionNumber() > 0;
    ok += LZ4_versionNumber() > 0;
    ok += BrotliEncoderVersion() > 0 && BrotliDecoderVersion() > 0;
    ok += lzma_version_number() > 0;
    if (libdeflate_compressor* c = libdeflate_alloc_compressor(6)) {
        ok += 1;
        libdeflate_free_compressor(c);
    }
    ok += zlibVersion() != nullptr;
    ok += snappy::MaxCompressedLength(100) > 100;
    ok += bsc_init(LIBBSC_FEATURE_NONE) == LIBBSC_NO_ERROR;
    ok += BZ2_bzlibVersion() != nullptr;
    CPpmd7 p{};
    Ppmd7_Construct(&p);
    ok += 1;
    libzpaq::SHA1 sha;
    sha.put('a');
    ok += sha.result() != nullptr;
    blake3_hasher h;
    blake3_hasher_init(&h);
    ok += blake3_version() != nullptr;
    ok += XXH3_64bits("x", 1) != 0;
    ok += nlohmann::json::parse("{\"a\":1}").at("a").get<int>() == 1;
    const std::uint8_t not_brunsli[1] = {0};
    ok += DecodeBrunsli(1, not_brunsli, nullptr, nullptr) == 0; // rejects the input, but links
    ZopfliOptions zo;
    ZopfliInitOptions(&zo);
    ok += zo.numiterations > 0;
    ok += lzfse_encode_scratch_size() > 0;
    ok += kanzi::TransformFactory<kanzi::byte>::getType("BWT") != 0;
    FLAC__StreamEncoder* flac = FLAC__stream_encoder_new();
    ok += flac != nullptr;
    FLAC__stream_encoder_delete(flac);
    takx_encoder_config takx;
    takx_encoder_config_init(&takx);
    ok += takx.struct_size > 0;
    ok += sodium_init() >= 0 && sodium_library_version_major() > 0;
    int32_t jls_major = 0, jls_minor = 0, jls_patch = 0;
    charls_get_version_number(&jls_major, &jls_minor, &jls_patch);
    ok += jls_major == 2;
    ok += WebPGetEncoderVersion() > 0 && WebPGetDecoderVersion() > 0;
    ok += JxlEncoderVersion() > 0 && JxlDecoderVersion() > 0;
    std::printf("dependency link probe: %d/23 libraries resolved\n", ok);
    return ok == 23 ? 0 : 1;
}
