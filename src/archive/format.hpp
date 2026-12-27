// Packer archive format, version 1 (docs/format/format-v1.md is normative).
//
// File layout:  Header | Encryption record (when encrypted) | Block* | Index (primary) |
//               Index (secondary, optional) | Recovery record (optional) | Trailer
// All integers are little-endian. Sizes and offsets are 64-bit.
#pragma once

#include "core/bytes.hpp"
#include "core/hash.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace packer::archive {

inline constexpr std::array<std::uint8_t, 8> kHeaderMagic = {0x9F, 'P', 'K', 'R', 'A', 0x0D, 0x0A, 0x1A};
inline constexpr std::array<std::uint8_t, 8> kTrailerMagic = {'P', 'K', 'R', 'A', 'E', 'N', 'D', 0x1A};
inline constexpr std::uint32_t kBlockMagic = 0x4C424B50; // "PKBL"
inline constexpr std::uint32_t kIndexMagic = 0x58494B50; // "PKIX"
inline constexpr std::string_view kFileExtension = ".pkra";

inline constexpr std::uint16_t kFormatMajor = 1;
inline constexpr std::uint16_t kFormatMinor = 2; // the newest that this build reads

inline constexpr std::size_t kHeaderSize = 64;
inline constexpr std::size_t kBlockHeaderSize = 48;
inline constexpr std::size_t kIndexHeaderSize = 48;
inline constexpr std::size_t kTrailerSize = 64;

// Mandatory features: a reader must understand every set bit or refuse.
namespace mandatory {
inline constexpr std::uint64_t shared_chunks = 1ull << 0;      // chunks referenced by more than one stream
inline constexpr std::uint64_t derived_streams = 1ull << 1;    // stream transforms (precompression)
inline constexpr std::uint64_t block_dependencies = 1ull << 2; // dictionaries / delta bases
inline constexpr std::uint64_t compact_index = 1ull << 3; // format 1.1: implied sizes, offsets, and digests
inline constexpr std::uint64_t encryption = 1ull << 32;   // format 1.1: sealed blocks and index (D-0067)
inline constexpr std::uint64_t known =
    shared_chunks | derived_streams | block_dependencies | compact_index | encryption;
} // namespace mandatory

// Optional features: informational; unknown bits are ignored.
namespace optional_feature {
inline constexpr std::uint64_t redundant_index = 1ull << 0;
inline constexpr std::uint64_t deterministic = 1ull << 1;
inline constexpr std::uint64_t statistics = 1ull << 2;
inline constexpr std::uint64_t recovery_record = 1ull << 3; // format 1.2
} // namespace optional_feature

// Hard format limits (validated before any allocation).
namespace limits {
inline constexpr std::uint64_t max_index_raw = 4ull << 30; // 4 GiB
inline constexpr std::uint64_t max_block_raw = 4ull << 30; // 4 GiB per block
inline constexpr std::uint64_t max_entries = 1ull << 31;
inline constexpr std::uint64_t max_blocks = 1ull << 31;
inline constexpr std::uint64_t max_chunks = 1ull << 32;
inline constexpr std::uint64_t max_streams = 1ull << 32;
inline constexpr std::uint64_t max_stages = 8;
inline constexpr std::uint64_t max_params = std::uint64_t{64} * 1024;
inline constexpr std::uint64_t max_dependencies = 16;
inline constexpr std::uint64_t max_dependency_depth =
    16; // blocks decoded to supply one block's dependencies, nested
inline constexpr std::uint64_t max_transform_inputs = 1u << 20;
inline constexpr std::uint64_t max_derived_depth = 32;
inline constexpr std::uint64_t max_name = std::uint64_t{64} * 1024;
inline constexpr std::uint64_t max_writer_name = 256;
inline constexpr std::uint64_t max_path_depth = 4096;
inline constexpr std::uint64_t max_meta_value = 64ull << 20;
inline constexpr std::uint64_t max_meta_records = 1u << 16;
inline constexpr std::uint64_t max_sparse_ranges = 1u << 24;
} // namespace limits

struct MethodRef {
    std::uint16_t id = 0;
    std::uint16_t version = 0;
    friend bool operator==(const MethodRef&, const MethodRef&) = default;
    friend auto operator<=>(const MethodRef&, const MethodRef&) = default;
};

struct Stage {
    MethodRef method;
    Bytes params;                 // serialized stored parameters
    std::uint64_t input_size = 0; // size of the data entering this stage when encoding
};

struct BlockDesc {
    std::uint64_t offset = 0;      // archive offset of the block header
    std::uint64_t stored_size = 0; // payload bytes after the block header
    std::uint64_t raw_size = 0;    // bytes after full decoding (== stages[0].input_size)
    std::uint64_t decode_memory = 0;
    std::uint64_t payload_checksum = 0;      // XXH3-64 of the payload
    std::vector<Stage> stages;               // encode order: filters..., codec
    std::vector<std::uint64_t> dependencies; // stream ids (dictionary / delta base)
};

struct ChunkDesc {
    std::uint64_t block = 0;
    std::uint64_t offset = 0; // within the block's raw data
    std::uint64_t length = 0;
    Digest256 digest{}; // BLAKE3-256 of the chunk
};

struct ChunkRange {
    std::uint64_t first = 0;
    std::uint64_t count = 0;
};

enum class StreamKind : std::uint8_t { stored = 0, derived = 1 };

struct StreamDesc {
    StreamKind kind = StreamKind::stored;
    std::uint64_t size = 0;
    std::vector<ChunkRange> chunks;    // stored
    MethodRef method;                  // derived
    Bytes params;                      // derived
    std::vector<std::uint64_t> inputs; // derived: stream ids, each < this stream id
    Digest256 digest{};                // derived: BLAKE3-256 of the output
};

enum class EntryType : std::uint8_t { file = 0, directory = 1, symlink = 2, hardlink = 3, special = 4 };

// Name encodings.
enum class NameEncoding : std::uint8_t {
    utf8 = 0,     // valid UTF-8
    wtf8 = 1,     // Windows UTF-16 with unpaired surrogates, stored as WTF-8
    raw_bytes = 2 // POSIX byte string that is not valid UTF-8
};

struct AltStream { // Windows alternate data stream / macOS resource fork
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t stream = 0;
    Digest256 digest{};
};

// Fidelity "content" (D-0069, D-0085): the stored content is a re-encoding of
// the original file with the same decoded content.
struct ContentOrigin {
    // 1: PNG image data deflated again (zlib 1.3.1, level 6, one IDAT chunk)
    // 2: gzip payload deflated again (zlib 1.3.1, level 6)
    // 3: Zstandard frame compressed again (zstd 1.6.0, level 3)
    std::uint64_t kind = 0;
    std::uint64_t size = 0; // the original's size
    Digest256 digest{};     // the original's BLAKE3-256
};

struct Metadata {
    std::optional<std::int64_t> mtime_ns; // ns since 1970-01-01T00:00:00Z
    std::optional<std::int64_t> btime_ns; // creation (birth) time
    std::optional<std::int64_t> atime_ns;
    std::optional<std::uint32_t> win_attributes;
    std::optional<std::uint32_t> posix_mode;
    std::optional<std::uint32_t> uid;
    std::optional<std::uint32_t> gid;
    std::optional<std::string> owner;
    std::optional<std::string> group;
    std::optional<Bytes> security_descriptor; // Windows self-relative SD
    std::vector<std::pair<std::string, Bytes>> xattrs;
    std::vector<AltStream> alt_streams;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> sparse_data_ranges; // offset,length of non-hole data
    std::optional<ContentOrigin> content_origin;
    std::vector<std::pair<std::uint64_t, Bytes>> unknown_optional; // preserved, ignored
};

enum class SpecialKind : std::uint8_t { fifo = 0, char_device = 1, block_device = 2, socket = 3 };
enum class LinkKind : std::uint8_t { symlink_file = 0, symlink_dir = 1, junction = 2 };

struct Entry {
    std::uint64_t parent = 0; // 0 = archive root, otherwise (entry index + 1) of a directory
    NameEncoding name_encoding = NameEncoding::utf8;
    std::string name; // lossless name component
    EntryType type = EntryType::file;
    std::uint64_t size = 0;   // file: content size
    std::uint64_t stream = 0; // file: content stream id
    Digest256 digest{};       // file: BLAKE3-256 of content
    std::string link_target;  // symlink: target as recorded (lossless WTF-8/bytes)
    LinkKind link_kind = LinkKind::symlink_file;
    std::uint64_t hardlink_target = 0; // hardlink: index of the file entry it links to
    SpecialKind special = SpecialKind::fifo;
    std::uint64_t device = 0;
    Metadata meta;
};

struct Index {
    std::uint64_t mandatory_features = 0;
    std::uint64_t optional_features = 0;
    std::string writer;                      // application name/version (diagnostics only)
    std::vector<MethodRef> required_methods; // every (id, version) used
    std::vector<BlockDesc> blocks;
    std::vector<ChunkDesc> chunks;
    std::vector<StreamDesc> streams;
    std::vector<Entry> entries;
};

struct Header {
    std::uint16_t format_major = kFormatMajor;
    std::uint16_t format_minor = 1; // 2 with a recovery record
    std::uint64_t mandatory_features = 0;
    std::uint64_t optional_features = 0;
    std::uint16_t min_reader_major = kFormatMajor;
    std::uint16_t min_reader_minor = 0;
    std::array<std::uint8_t, 16> uuid{};
};

struct Trailer {
    std::uint64_t primary_index_offset = 0;
    std::uint64_t secondary_index_offset = 0; // 0 = none
    std::uint64_t index_record_size = 0;      // index header + payload
    std::uint64_t archive_size = 0;
    std::array<std::uint8_t, 16> uuid{};
};

} // namespace packer::archive
