// Integrated benchmarking (D-0042): every candidate
// archives the same inputs through the complete creation pipeline, the
// archive is extracted and compared with the inputs, and each candidate is
// run several times so times are reported as statistics.
#pragma once

#include "config/profile.hpp"
#include "core/error.hpp"
#include "core/system_info.hpp"
#include "engine/progress.hpp"

#include <array>
#include <filesystem>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace packer::engine {

// codec: one codec alone on the base profile's blocks; profile: a complete
// archive strategy; ablation: the base profile with one feature turned off.
enum class BenchKind : std::uint8_t { codec, profile, ablation };
std::string_view bench_kind_name(BenchKind k) noexcept;

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct BenchCandidate {
    std::string label;
    BenchKind kind = BenchKind::profile;
    config::Profile profile;
};

// "key[:param=value]...", e.g. "zstd", "zstd:level=19", "store". The codec is
// used alone with the base profile's block layout: other codecs, block
// filters, stream transforms, deduplication, shared dictionaries, delta
// coding, and format rules choosing a method are off, so every codec
// compresses identical blocks. Errors name
// the unknown codec or parameter, or the first validation error.
Result<BenchCandidate> codec_candidate(const config::Profile& base, std::string_view spec);
// Every available codec (and store) the base profile accepts alone; the
// others are added to `skipped` with the reason.
std::vector<BenchCandidate> default_codec_candidates(const config::Profile& base,
                                                     std::vector<std::string>& skipped);
BenchCandidate profile_candidate(const config::Profile& p);

inline constexpr std::array<std::string_view, 6> kAblationFeatures = {
    "deduplication", "dictionaries", "deltas", "filters", "transforms", "solid"};
// The base profile as the reference, then one variant per feature with only
// that feature off. A feature the base already has off is added to `skipped`.
Result<std::vector<BenchCandidate>> ablation_candidates(const config::Profile& base,
                                                        std::span<const std::string> features,
                                                        std::vector<std::string>& skipped);

inline constexpr unsigned kMaxBenchRepetitions = 20;

struct BenchOptions {
    std::vector<std::filesystem::path> inputs;
    std::vector<BenchCandidate> candidates;
    unsigned repetitions = 3;
    std::filesystem::path work_dir; // archives and extractions; empty: the system temporary directory
    unsigned threads = 0;           // 0: each candidate's profile setting
    // Reproducible archives (derived identifier; time budgets and candidate
    // deadlines do not limit the work), so sizes repeat exactly. Off by
    // default: archives then carry a random identifier, so their sizes can
    // differ by a few bytes between runs.
    bool deterministic = false;
};

struct BenchStat {
    double mean = 0, min = 0, max = 0, stddev = 0; // sample standard deviation (0 for one run)
};

struct BenchRun {
    std::uint64_t archive_bytes = 0;
    double compress_seconds = 0, extract_seconds = 0;
    double compress_cpu_percent = 0; // process processor time / wall time / logical processors
    // Growth of the process resident set over its level when the step began,
    // sampled every 2 ms (memory kept from earlier steps is not counted).
    std::uint64_t compress_memory = 0, extract_memory = 0;
    std::uint64_t temp_bytes = 0; // largest temporary storage during creation
    bool round_trip_ok = false;
};

struct BenchResult {
    std::string label;
    BenchKind kind = BenchKind::profile;
    std::string profile;       // the profile the settings come from
    std::string settings_json; // the complete settings used
    std::string error;         // the candidate could not be run (no runs then)
    std::vector<BenchRun> runs;
    std::uint64_t input_bytes = 0, files = 0, blocks = 0;
    std::uint64_t payload_bytes = 0;  // block payloads in the first run's archive
    std::uint64_t overhead_bytes = 0; // the rest of that archive: headers, index, metadata, descriptors
    std::vector<std::string> methods; // chosen methods in the first run
    BenchStat archive_bytes, compress_seconds, extract_seconds, compress_memory, extract_memory, cpu_percent;
    std::uint64_t temp_bytes = 0;                 // largest over the runs
    double ratio = 0;                             // mean archive bytes / input bytes
    double compress_mib_s = 0, extract_mib_s = 0; // input bytes / mean time
    // Every run extracted with every file's digest verified, and the first
    // run's extraction compared with the inputs byte for byte.
    bool round_trip_ok = false;
    std::uint64_t compared_files = 0, compared_bytes = 0;
    std::uint64_t compared_reencoded = 0; // of compared_files, restored as re-encodings (D-0069)
    std::string round_trip_note;          // why the round trip failed
    [[nodiscard]] bool ok() const noexcept { return error.empty() && round_trip_ok; }
};

struct BenchEnvironment {
    sysinfo::SystemInfo system;
    std::string build;                  // product, version, compiler, standard, build type, distribution
    std::vector<std::string> libraries; // "zstd: zstd 1.5.7" for every compiled method
};
BenchEnvironment bench_environment();

struct BenchReport {
    BenchEnvironment environment;
    unsigned repetitions = 0;
    std::uint64_t input_bytes = 0, files = 0;
    std::vector<BenchResult> results;
    std::vector<std::string> notes;
    double seconds = 0;
};

// Fails on invalid options, when the work directory cannot be created, or
// when stopped; a candidate that fails is reported with its error.
Result<BenchReport> run_benchmark(const BenchOptions& options, Progress& progress, std::stop_token stop = {});

// Compares every regular file of an extraction in `dest` with the input it
// came from (an input's top-level name is its name in the archive). The
// problem is empty when all files match and their number is expected_files.
struct ExtractionComparison {
    std::uint64_t files = 0, bytes = 0;
    std::uint64_t reencoded = 0; // PNG files restored as their re-encoding (fidelity "content", D-0069)
    std::string problem;
};
ExtractionComparison compare_extraction(std::span<const std::filesystem::path> inputs,
                                        const std::filesystem::path& dest, std::uint64_t expected_files,
                                        const std::stop_token& stop = {});

// One row per candidate with the measured columns (benchmark CSV export).
std::string bench_report_csv(const BenchReport& r);

} // namespace packer::engine
