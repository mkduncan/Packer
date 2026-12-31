// The last version of a file that an update packs again, cut into pieces as deduplication cuts them. The new
// version refers to the pieces that it still holds instead of storing them again, and the others are the
// dictionary for what took their place. So a small change costs few bytes, and the ones it leaves behind in a
// kept block are of use.
#pragma once

#include "archive/reader.hpp"
#include "core/bytes.hpp"
#include "core/error.hpp"
#include "core/hash.hpp"
#include "engine/dedup.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <vector>

namespace packer::engine {

// A smaller file is packed whole, with its last version as the dictionary: a reference would cost as much.
inline constexpr std::uint64_t kMinReferred = 64u << 10;
// How much of a version may go into a dictionary, and how much a dictionary holds at most.
inline constexpr std::uint64_t kMaxVersionInDictionary = 1u << 20;
inline constexpr std::uint64_t kMaxVersionDictionary = 4u << 20;

struct OldPiece {
    Digest256 digest{};
    std::uint64_t chunk = 0;  // of the old archive's index
    std::uint64_t offset = 0; // in that chunk
    std::uint64_t length = 0;
    bool kept = false; // the new version holds it too
    Bytes content;     // of a piece that may go into a dictionary
};

struct OldVersion {
    std::vector<OldPiece> pieces;
    std::uint64_t size = 0; // of the stored streams it is made of
    bool referred = false;  // the new version may refer to the pieces
};

// The stored streams that a stream is made of, each once.
std::vector<std::uint64_t> stored_streams(const archive::Index& x, std::uint64_t stream);

// The pieces of a file on the disk.
Result<DigestSet> pieces_of_file(const std::filesystem::path& path, const DedupSettings& dedup,
                                 std::size_t max_pieces, const std::function<Status()>& step);

// Reads the version that `stream` holds. With `now`, a piece is kept when it is in there, otherwise all are;
// the content is taken along of what is not kept, or of a version that is small, up to `max_content`.
// limit_exceeded when it is larger than `max_bytes` or has more than `max_pieces`.
Result<OldVersion> read_old_version(archive::ArchiveReader& reader, std::uint64_t stream,
                                    const DedupSettings& dedup, const DigestSet* now, std::uint64_t max_bytes,
                                    std::size_t max_pieces, std::uint64_t max_content,
                                    const std::stop_token& stop);

// The whole chunks of a stored stream, with their content: what a block read that is not kept.
Result<OldVersion> read_old_dictionary(archive::ArchiveReader& reader, std::uint64_t stream,
                                       const std::stop_token& stop);

} // namespace packer::engine
