// Pre-execution analysis and estimation (Sections 8, 15.7, 22).
//
// Classifies every input file (bounded reads), finds potential duplicate
// groups, and estimates the archive for one or more profiles by running the
// real optimizer on representative sample blocks of each content lane. Every
// figure states how it was obtained: measured on samples and extrapolated,
// or modeled. Estimates are never guarantees.
#pragma once

#include "analysis/identify.hpp"
#include "config/profile.hpp"
#include "engine/optimizer.hpp"
#include "engine/progress.hpp"
#include "filesystem/scan.hpp"

#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace packer::engine {

struct AnalyzeOptions {
    std::vector<std::filesystem::path> inputs;
    std::vector<config::Profile> profiles; // configurations to estimate and compare (at least one)
    fs::ScanOptions scan;
    std::uint64_t sample_budget = 32ull << 20; // bytes compressed per profile
    unsigned threads = 0;                      // 0 = profile setting, then all logical processors
};

struct FileRecord {
    std::string path;
    std::uint64_t size = 0;
    analysis::Classification classification;
};

struct FormatSummary {
    std::string format, description, category;
    std::uint64_t files = 0, bytes = 0;
    double entropy = 0; // byte-weighted mean of the inspected heads
    std::string compressibility;
    std::vector<std::string> transforms; // recommended, with availability
};

struct DuplicateGroup {
    std::uint64_t size = 0;
    std::vector<std::string> paths;
    bool exact = false; // whole content compared (files up to 128 KiB); otherwise head and tail match
};

struct SizeBucket {
    std::string range; // e.g. "64 KiB - 1 MiB"
    std::uint64_t files = 0, bytes = 0;
};

struct LaneEstimate {
    std::string lane;
    std::uint64_t bytes = 0, sampled_bytes = 0;
    std::size_t samples = 0;
    std::uint64_t sample_block = 0; // bytes per sample block (real blocks when equal to the solid block size)
    double ratio = 1.0;             // stored/raw over the samples (or heuristic)
    double ratio_low = 1.0, ratio_high = 1.0;
    bool measured = false; // from samples compressed by the optimizer (else format heuristics)
    bool exact = false;    // every block of the lane was compressed
};

struct Estimate {
    std::string profile;
    std::string objective;           // objective and its cost model
    std::vector<std::string> codecs; // enabled codecs
    std::uint64_t input_bytes = 0;
    std::uint64_t sampled_bytes = 0;
    std::uint64_t size_low = 0, size_expected = 0, size_high = 0; // archive bytes
    std::string confidence;                                       // low | medium | high
    std::string basis;                                            // how the range was obtained
    double compress_seconds = 0;         // measured on samples, extrapolated, divided by threads
    double extract_seconds = 0;          // modeled from the chosen methods' decode speed
    std::string time_basis;              // how both times were obtained
    std::uint64_t peak_memory = 0;       // modeled from block size, threads, and lanes
    std::uint64_t temp_storage = 0;      // the archive's temporary file (upper estimate)
    std::uint64_t max_decode_memory = 0; // largest per-block decoder memory seen in samples
    std::vector<LaneEstimate> lanes;
    std::vector<std::pair<std::string, std::uint64_t>> methods; // chosen method -> sampled bytes
    std::vector<BlockDecision> sample_decisions;
    std::optional<std::string> target; // feasibility of optimization.target_archive_ratio
};

struct AnalysisReport {
    std::uint64_t files = 0, directories = 0, bytes = 0;
    std::uint64_t hardlinks = 0; // further names of files counted once
    std::vector<FileRecord> records;
    std::vector<FormatSummary> formats;
    std::vector<SizeBucket> size_distribution;
    std::vector<DuplicateGroup> duplicates;
    std::uint64_t duplicate_bytes = 0; // bytes that a deduplicating archive would not store again
    std::vector<Estimate> estimates;
    std::vector<std::string> issues;
    std::vector<fs::ScanExclusion> excluded; // by the first profile's exclusion rules and --exclude
    double seconds = 0;
};

Result<AnalysisReport> analyze_inputs(const AnalyzeOptions& options, Progress& progress,
                                      std::stop_token stop = {});

} // namespace packer::engine
