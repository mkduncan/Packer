// Best-effort archive salvage for damaged .pkra files (format 1.0/1.1).
// Walks the file for PKBL block headers, verifies header and payload XXH3-64
// checksums, recovers the index (primary, secondary, merged from two damaged
// copies, or found by a full-file PKIX scan), extracts every file whose blocks
// and dependencies survive the way extract_archive does, and lists every lost
// file. When no index can be recovered, writes verified intact block payloads
// (and decodes self-framing store/zstd/bzip2 payloads matching raw_size) into
// `_salvaged_blocks/`.
#pragma once

#include "archive/reader.hpp"
#include "core/error.hpp"
#include "engine/progress.hpp"

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace packer::engine {

struct SalvageOptions {
    std::filesystem::path archive;
    std::filesystem::path destination = ".";
    bool overwrite = false;
    bool dry_run = false;
    std::uint64_t max_output_bytes = 0; // 0 = unlimited
    bool check_free_space = true;
    bool restore_links = false; // as ExtractOptions::links
    archive::ReadLimits limits;
    archive::PasswordSource password;
};

struct SalvagedBlock {
    std::uint64_t offset = 0;
    std::uint64_t block_id = 0;
    std::uint64_t stored_size = 0;
    std::uint64_t raw_size = 0;
    std::uint64_t payload_checksum = 0;
    std::string output_name; // populated when written as raw block (index lost)
    std::string form;        // "indexed", "store", "zstd", "bzip2", "raw-payload", "encrypted-payload"
};

struct DamagedBlock {
    std::uint64_t offset = 0;
    std::uint64_t block_id = 0;
    std::string reason;
};

struct SalvagedFile {
    std::string path;
    std::uint64_t size = 0;
};

struct LostFile {
    std::string path;
    std::uint64_t size = 0;
    std::vector<std::uint64_t> missing_blocks;
    std::string reason;
};

struct SalvageReport {
    std::filesystem::path archive;
    std::filesystem::path destination;
    std::uint64_t archive_bytes = 0;
    bool dry_run = false;
    bool header_ok = false;
    bool trailer_ok = false;
    bool seed_known = false;
    bool encrypted = false;
    bool index_recovered = false;
    std::string index_source = "none"; // "primary", "secondary", "merged", "scanned", "none"
    std::vector<SalvagedBlock> intact_blocks;
    std::vector<DamagedBlock> damaged_blocks;
    std::vector<SalvagedFile> restored_files;
    std::vector<LostFile> lost_files;
    std::uint64_t directories = 0;
    std::uint64_t links = 0;         // symbolic links and junctions created
    std::uint64_t bytes_written = 0; // dry run: what would be written
    std::uint64_t raw_blocks_written = 0;
    std::vector<std::string> notes;
    std::vector<std::string> warnings;
    double seconds = 0.0;

    [[nodiscard]] bool fully_intact() const noexcept {
        return index_recovered && index_source == "primary" && damaged_blocks.empty() && lost_files.empty() &&
               warnings.empty();
    }
};

Result<SalvageReport> salvage_archive(const SalvageOptions& opts, Progress& pr,
                                      const std::stop_token& stop = {});

} // namespace packer::engine
