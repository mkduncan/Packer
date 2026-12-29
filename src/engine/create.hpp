// Archive creation job: scan inputs, read file
// contents with change detection, pack them into solid blocks, encode each
// block, verify it through the complete inverse pipeline before it is
// written, write the index, commit atomically, and optionally
// re-read and verify the finished archive.
#pragma once

#include "archive/writer.hpp"
#include "config/profile.hpp"
#include "engine/optimizer.hpp"
#include "engine/progress.hpp"
#include "filesystem/file.hpp"
#include "filesystem/scan.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace packer::engine {

enum class UnreadablePolicy : std::uint8_t { skip, abort };

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct CreateOptions {
    std::vector<std::filesystem::path> inputs;
    std::filesystem::path output;
    config::Profile profile;
    fs::ScanOptions scan;
    bool overwrite = false;
    bool deterministic = false;
    // Encrypts the archive (D-0067); excludes `deterministic`. The password
    // is read when the archive is created and verified, never stored.
    std::optional<archive::EncryptOptions> encryption;
    UnreadablePolicy unreadable = UnreadablePolicy::skip;
    unsigned threads = 0; // 0 = profile setting, then all logical processors
    // Recovery record (format 1.2) with parity for this many percent of the
    // archive's sectors, 1 to 50; 0 = none.
    unsigned recovery_percent = 0;
};

struct ItemIssue {
    std::string path;
    std::string message;
    bool skipped = true;
    std::uint64_t entry = 0; // extraction: the archive entry's index + 1; 0 otherwise
};

struct CreateReport {
    std::filesystem::path archive;
    std::uint64_t files = 0, directories = 0, links = 0, hardlinks = 0, specials = 0;
    std::uint64_t input_bytes = 0;
    std::uint64_t reencoded_files = 0; // stored as re-encodings (fidelity "content", D-0069)
    std::uint64_t archive_bytes = 0;
    std::uint64_t encryption_overhead_bytes = 0; // key record and authentication tags, part of archive_bytes
    std::uint64_t recovery_bytes = 0;            // recovery record, part of archive_bytes
    std::uint64_t blocks = 0;
    std::uint64_t stored_blocks = 0; // incompressible blocks kept raw
    double seconds = 0;
    bool post_write_verified = false;
    std::vector<ItemIssue> issues;
    // Items exclusion rules and --exclude patterns left out; a
    // directory is listed once, with nothing below it read.
    std::vector<fs::ScanExclusion> excluded;
    std::vector<std::string> methods;        // "zstd(level=9) x12"
    std::vector<BlockDecision> decisions;    // why each block got its representation (archive order)
    std::vector<TransformRecord> transforms; // streams a stream transform was tried on
    std::string objective;                   // objective name and its cost model
    std::optional<double> target_ratio;      // optimization.target_archive_ratio
    bool target_met = true;
    std::vector<std::string> notes;                   // optimizer and budget notes
    std::vector<SkippedCandidate> skipped_candidates; // OOM-skipped candidates, estimates, transforms, codecs
    std::vector<fs::Leftover> leftovers; // temporary files a killed earlier run left for this archive
    // Deduplication (D-0034): chunk references resolved to chunks already in
    // the archive, and streams stored once for several entries or parts.
    struct Dedup {
        std::string strategy; // e.g. "fastcdc, 64 KiB average, archive scope"; empty when off
        std::uint64_t duplicate_chunks = 0, duplicate_chunk_bytes = 0;
        std::uint64_t shared_streams = 0, shared_stream_bytes = 0;
        bool index_full = false; // the digest index reached its memory share
    } dedup;
    // Shared dictionaries (D-0035): lanes a dictionary was trained for, the
    // dictionaries stored (count and raw bytes), blocks that read one, and
    // per lane why it was or was not stored.
    struct Dictionaries {
        std::uint64_t trained = 0, stored = 0, stored_bytes = 0, blocks_using = 0;
        std::vector<std::string> notes;
    } dictionaries;
    // Similarity detection and delta coding (D-0036): streams that found a
    // similar earlier stream, those delta-coded (each in a block of its own)
    // and their bytes, delta blocks whose chosen codec reads the base, and
    // why the other similar streams were not delta-coded.
    struct Deltas {
        std::uint64_t similar = 0, stored = 0, stored_bytes = 0, blocks_using = 0;
        std::vector<std::string> notes;
    } deltas;
};

Result<CreateReport> create_archive(const CreateOptions& options, Progress& progress,
                                    const std::stop_token& stop = {});

// The text that an archive's index has as its writer: the program, its version
// and the name of a built-in profile, if one is given.
std::string writer_text(std::string_view builtin);
// The built-in profile that such a text names; empty when it names none. The
// text comes from the archive, so nothing else in it counts.
std::string profile_in_writer(std::string_view writer);

// Effective worker count for a profile (resources.max_threads, 0 = hardware).
unsigned effective_threads(const config::Profile& p, unsigned requested) noexcept;

// Deterministic total ordering of regular files before filling solid blocks:
// preserves scan.cpp's DFS directory order when trees are not parallel release
// roots or when combined size fits within two solid blocks; otherwise pairs
// matching relative sub-paths across release roots in component-wise DFS order,
// with full path and index tie-breaks.
std::vector<std::size_t> order_lane_entries(std::span<const std::string> paths,
                                            std::span<const std::uint64_t> sizes,
                                            std::uint64_t solid_block_bytes = 0);

namespace testing {
// Test-only hook invoked right after reading each chunk in read_stream_into(),
// before the mid-read stamp check and before buffering bytes into Builder.
using AfterChunkReadHook = std::function<void(const std::filesystem::path& path, std::uint64_t offset,
                                              std::size_t got, int attempt)>;
void set_after_chunk_read_hook(AfterChunkReadHook hook); // an empty hook removes it
} // namespace testing

} // namespace packer::engine
