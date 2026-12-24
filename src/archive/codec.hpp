// Byte-level encoding and validation of archive structures.
#pragma once

#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "core/error.hpp"

namespace packer::archive {

std::uint64_t uuid_seed(const std::array<std::uint8_t, 16>& uuid) noexcept;

// Where the block region starts: after the header and, in an encrypted
// archive, the encryption record.
std::uint64_t data_begin(std::uint64_t mandatory_features) noexcept;

Bytes encode_header(const Header& h);
Result<Header> decode_header(ByteSpan bytes);

Bytes encode_trailer(const Trailer& t);
Result<Trailer> decode_trailer(ByteSpan bytes);

struct BlockHeader {
    std::uint64_t block_id = 0;
    std::uint64_t stored_size = 0;
    std::uint64_t raw_size = 0;
    std::uint64_t payload_checksum = 0;
};
Bytes encode_block_header(const BlockHeader& b, std::uint64_t seed);
Result<BlockHeader> decode_block_header(ByteSpan bytes, std::uint64_t seed);

struct IndexHeader {
    std::uint64_t raw_size = 0;
    std::uint64_t stored_size = 0;
    std::uint32_t compression = 0; // 0 = none, 1 = zstd
    std::uint64_t raw_checksum = 0;
};
Bytes encode_index_header(const IndexHeader& h, std::uint64_t seed);
Result<IndexHeader> decode_index_header(ByteSpan bytes, std::uint64_t seed);

// The digest a file entry referencing `stream` takes instead of storing its
// own under mandatory feature compact_index (D-0063): a derived stream's
// digest, or the digest of the single chunk a stored stream consists of;
// null for any other stream.
const Digest256* stream_digest(const Index& index, std::uint64_t stream);

// Raw (uncompressed) index body.
Bytes encode_index_body(const Index& index);
Result<Index> decode_index_body(ByteSpan body);

// Bytes an encrypted archive spends on encryption: its key record and the
// authentication tags of its blocks and index copies.
std::uint64_t encryption_overhead(const Index& index, const Trailer& trailer, std::uint32_t segment_log);

// Complete index record (header + possibly compressed body), sealed with
// `keys` when the archive is encrypted.
Result<Bytes> encode_index_record(const Index& index, std::uint64_t seed, const ArchiveKeys* keys = nullptr);
Result<Index> decode_index_record(ByteSpan record, std::uint64_t seed, std::uint64_t max_raw,
                                  const ArchiveKeys* keys = nullptr);

// Structural validation of a decoded index against the archive layout
// (validate all sizes, offsets, references, and dependency
// relationships before trusting them). `data_end` is the offset where the
// block region ends (start of the primary index).
Status validate_index(const Index& index, std::uint64_t data_begin, std::uint64_t data_end);

// Chunk references a validated index implies (D-0064): every stored
// stream's ranges once, plus, for every file, alternate stream, and block
// dependency, the chunks its stream reads through derived streams, counted
// per use; a use of an empty stream counts as one. Every walk over the index
// is bounded by it. Saturates.
std::uint64_t chunk_references(const Index& index);

// Depth of each derived stream (stored streams have depth 0).
std::vector<std::uint32_t> derived_depths(const Index& index);

} // namespace packer::archive
