// Archive inspection (`packer inspect`): structure, methods, required
// capabilities, and compatibility, without decoding content. Shared by the
// CLI and the GUI archive explorer.
#pragma once

#include "archive/reader.hpp"

#include <string>
#include <utility>
#include <vector>

namespace packer::engine {

struct MethodUse {
    std::uint16_t id = 0;
    std::uint16_t version = 0;
    std::string key; // registry key, or "unknown-0x...."
    bool available = false;
    std::string reason; // why it is unavailable
    std::uint64_t blocks = 0;
    std::uint64_t streams = 0;
    std::vector<std::pair<std::string, std::uint64_t>> settings; // for the content, "lc 4, pb 0", and blocks
};

// One stream of a file's decomposition tree (D-0033).
struct DecompositionNode {
    std::string part;        // path of part indices from the file's stream ("" for it, "2/1")
    std::uint32_t level = 0; // 0 for the file's stream
    std::string method;      // transform key, or "stored"
    std::uint64_t size = 0;
};

struct DecomposedFile {
    std::string path;
    std::vector<DecompositionNode> nodes; // depth first, each stream before its inputs
    bool truncated = false;               // more than kMaxTreeNodes nodes
};

inline constexpr std::size_t kMaxTreeNodes = 4096;

struct ArchiveSummary {
    std::string path;
    std::uint16_t format_major = 0;
    std::uint16_t format_minor = 0;
    std::string uuid_hex;
    std::string writer;
    std::uint64_t archive_size = 0;
    std::uint64_t encryption_overhead_bytes = 0; // encrypted archives: key record and authentication tags
    // Recovery record: its size, the sectors it protects, and how many it can repair; 0 without one.
    std::uint64_t recovery_bytes = 0, recovery_data_sectors = 0, recovery_parity_sectors = 0;
    std::uint64_t entries = 0, files = 0, directories = 0, symlinks = 0, hardlinks = 0, specials = 0;
    std::uint64_t blocks = 0, chunks = 0, streams = 0, derived_streams = 0;
    std::uint32_t max_nesting = 0;     // longest chain of derived streams
    std::uint64_t content_bytes = 0;   // sum of file sizes
    std::uint64_t raw_block_bytes = 0; // sum of block raw sizes
    std::uint64_t stored_block_bytes = 0;
    std::uint64_t max_block_decode_memory = 0;
    // Deduplication (D-0034): chunk references over block bytes another
    // reference already covers (the same chunk again, or an overlapping
    // chunk descriptor), and stream references beyond the first (by entries,
    // alternate streams, and derived streams), with the bytes not stored again.
    std::uint64_t duplicate_chunk_refs = 0, duplicate_chunk_bytes = 0;
    std::uint64_t shared_stream_refs = 0, shared_stream_bytes = 0;
    // Block dependencies (D-0035): blocks that read dictionary streams, and
    // the distinct streams they read with their bytes.
    std::uint64_t dependent_blocks = 0, dependency_streams = 0, dependency_bytes = 0;
    std::vector<std::string> mandatory_features;
    std::vector<std::string> optional_features;
    std::vector<MethodUse> methods;
    bool decodable = true; // every required method is available
    std::string index_warning;
    std::vector<DecomposedFile> decompositions; // with trees: files stored through derived streams
};

// `trees` also lists the decomposition tree of every file whose content is a
// derived stream.
ArchiveSummary summarize(const archive::ArchiveReader& reader, bool trees = false);
std::string summary_to_json(const ArchiveSummary& s);
std::string summary_to_text(const ArchiveSummary& s);

} // namespace packer::engine
