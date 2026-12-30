// Built-in self-test: known-answer and round-trip checks for
// every compiled codec, filter, and transformation, the integrity hashes,
// and a whole-archive round trip, run on the current machine.
#pragma once

#include "core/bytes.hpp"
#include "core/error.hpp"
#include "engine/progress.hpp"

#include <array>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace packer::engine {

struct SelftestCheck {
    std::string group; // hash | known-answer | round-trip | transform | archive
    std::string name;
    bool passed = false;
    bool skipped = false;
    std::string detail;
    double seconds = 0;
};

struct SelftestReport {
    std::vector<SelftestCheck> checks;
    std::size_t passed = 0, failed = 0, skipped = 0;
    bool cancelled = false;
    double seconds = 0;
    [[nodiscard]] bool ok() const noexcept { return failed == 0 && !cancelled; }
};

// Known-answer vector: a block payload produced once by an encoder and
// decoded by every later build (decoder longevity, docs/format/compatibility.md). The
// plaintext is selftest_plaintext().
struct KnownAnswer {
    std::string_view codec;
    std::uint32_t method_id = 0, method_version = 0;
    std::string_view params_hex;  // serialized stored parameters
    std::string_view payload_hex; // block payload
};

// Known-answer vector of a stream transform (pinned encoders): `original` was
// produced once by the pinned encoder; the inverse must rebuild it from the
// stored parameters and parts, and forward must derive them again. The
// transform-specific parts are listed in selftest_transform_vectors.inc.
struct TransformAnswer {
    std::string_view transform;
    std::uint32_t method_id = 0, method_version = 0;
    std::string_view params_hex;
    std::string_view residual_hex;
    std::string_view original_hex;
    // Parts stored after the residual, for transforms whose parts are all
    // encoder output (bcj2-x86: CALL, JUMP, RC).
    std::size_t more_parts = 0;
    std::array<std::string_view, 3> more_hex{};
    // What forward is told besides the original (TransformContext::hint;
    // png-unfilter: the image header).
    std::string_view hint_hex{};
};

// The input of the deflate-rebuild vector: selftest_plaintext() as two gzip
// members, level 9 and level 1, written with the pinned zlib.
Result<Bytes> deflate_rebuild_kat_input();

// The input of the container-split vector: a ustar archive holding
// selftest_plaintext() and its first 1000 bytes.
Bytes container_split_kat_input();

// The inputs of the two column-split vectors: a table whose cells can hold line
// ends, with a comment in it, and JSON lines of two kinds with a broken one.
Bytes column_split_kat_table();
Bytes column_split_kat_json();

// The input of the bcj2-x86 vector: the first 1 KiB of selftest_plaintext()
// with an x86 branch every 16 bytes (E8 calls, E9 jumps, 0F 84 conditional
// jumps), most with targets inside the buffer.
Bytes bcj2_kat_input();

// The png-unfilter vector: the image data of a 32x16 RGB image whose rows use
// the five filter types in turn, and its image header (IHDR data, the hint).
Bytes png_unfilter_kat_input();
Bytes png_unfilter_kat_header();

// A second PNG image for fuzz seeds, beside the known-answer image (which
// png-unfilter stores as JPEG-LS): the image data of a 32x24 RGB image of
// smooth rings with slight noise, which it codes with the median predictor,
// and its image header.
Bytes png_unfilter_median_input();
Bytes png_unfilter_median_header();

// The input of the wav-flac vector: a 16-bit mono WAVE file of 2560 sample
// frames, two sawtooth tones and noise.
Bytes wav_flac_kat_input();

// The input of the bzip2-rebuild vector: selftest_plaintext() at block size 9
// and its first 1000 bytes at block size 1, as libbzip2 1.0.8 writes them,
// between a few bytes of other data.
Result<Bytes> bzip2_rebuild_kat_input();

// Inputs of the zstd-rebuild, lz4-rebuild, xz-rebuild, brotli-rebuild,
// snappy-rebuild, lzma-rebuild, and image-filter vectors, plus v2 inputs for
// deflate-rebuild, wav-flac (AIFF), zstd-rebuild, and xz-rebuild.
Result<Bytes> deflate_rebuild_v2_kat_input();
Result<Bytes> zstd_rebuild_kat_input();
Result<Bytes> zstd_rebuild_v2_kat_input();
Result<Bytes> lz4_rebuild_kat_input();
Result<Bytes> xz_rebuild_kat_input();
Result<Bytes> xz_rebuild_v2_kat_input();
Result<Bytes> brotli_rebuild_kat_input();
Result<Bytes> snappy_rebuild_kat_input();
Result<Bytes> lzma_rebuild_kat_input();
Bytes image_filter_kat_input();
Bytes image_filter_v2_kat_input();
Bytes wav_flac_aiff_kat_input();
Bytes webp_rebuild_kat_pixels();
Result<Bytes> webp_rebuild_kat_input();
Bytes jxl_rebuild_kat_pixels();
Result<Bytes> jxl_rebuild_kat_input();

// The original of a transform's known-answer vector (fuzz seeds).
Result<Bytes> transform_known_answer_input(std::string_view transform);

// Deterministic, platform-independent 4 KiB of mixed text, structured
// binary, and pseudo-random bytes.
Bytes selftest_plaintext();

SelftestReport run_selftest(Progress& progress, const std::stop_token& stop = {});

// C++ source of the known-answer table for every available codec at its
// default parameters (written by `packer_testtool kat <file>`).
Result<std::string> generate_known_answers();

// C++ source of the transform known-answer table (written by
// `packer_testtool kat-transforms <file> <jpeg>`); `jpeg` is the input of the
// jpeg-brunsli vector (tests/data/jpeg/optimized.jpg).
Result<std::string> generate_transform_known_answers(ByteSpan jpeg);

} // namespace packer::engine
