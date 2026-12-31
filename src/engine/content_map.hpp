// Where each entry's content is stored: its streams, the
// blocks and chunks they reference, the archive bytes attributable to it,
// and the content it shares with other entries; and which entries damaged
// blocks affect (corruption diagnostics). Built once per opened archive.
#pragma once

#include "archive/format.hpp"
#include "engine/inspect.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace packer::engine {

struct EntryBlockUse {
    std::uint64_t block = 0;
    std::string method; // its stages, e.g. "bcj-x86 > zstd(level=9)"
    std::uint64_t raw_size = 0, stored_size = 0;
    std::uint64_t bytes = 0;          // the entry's chunk bytes in the block
    std::uint64_t attributed = 0;     // the block's archive bytes attributed to the entry
    std::vector<std::uint64_t> reads; // streams the block reads (a dictionary or a delta base)
};

inline constexpr std::size_t kMaxListed = 20;

struct EntryDetails {
    std::uint64_t entry = 0;
    std::string path;
    archive::EntryType type = archive::EntryType::file;
    std::uint64_t size = 0;
    std::string digest; // BLAKE3-256 of the content (hex); empty for entries without content
    // The content stream and, when it is derived, its inputs, depth first.
    std::vector<DecompositionNode> streams;
    bool streams_truncated = false;
    std::vector<std::string> transforms; // stream transforms and block filters applied, distinct
    std::vector<EntryBlockUse> blocks;   // in block order; alternate streams included
    std::uint64_t chunk_refs = 0;        // chunk references of the content
    // References to chunks referenced more than once (by other entries or
    // again within this one), and their bytes.
    std::uint64_t shared_refs = 0, shared_bytes = 0;
    std::uint64_t attributed = 0;          // archive bytes attributed: ContentMap::attributed()
    std::vector<std::string> same_content; // other entries stored as the same stream (at most kMaxListed)
    std::uint64_t same_content_count = 0;
    std::vector<std::string>
        shares_chunks_with; // other entries reading some of its chunks (at most kMaxListed)
    std::uint64_t shares_chunks_count = 0;
    std::vector<std::pair<std::string, std::string>> metadata; // label, value
};

// Archive bytes are attributed per chunk reference: a block's stored size is
// divided among its chunk descriptors in proportion to their lengths, and a
// chunk's share is divided equally among the references to it. Blocks no
// entry reads (shared dictionaries) stay unattributed. The shares of all
// entries and what is unattributed add up to the stored bytes of all blocks.
class ContentMap {
public:
    // `index` must outlive the map.
    explicit ContentMap(const archive::Index& index);
    [[nodiscard]] std::uint64_t attributed(std::uint64_t entry) const {
        return attributed_[static_cast<std::size_t>(entry)];
    }
    [[nodiscard]] std::uint64_t unattributed() const noexcept { return unattributed_; }
    // Distinct codecs of the blocks holding the entry's content ("-" when none).
    [[nodiscard]] const std::string& codecs(std::uint64_t entry) const;
    [[nodiscard]] EntryDetails details(std::uint64_t entry) const;
    // Entries whose content reads one of `blocks`, directly or through a
    // block that reads a stream stored in one of them; in index order.
    [[nodiscard]] std::vector<std::uint64_t> affected_entries(const std::vector<std::uint64_t>& blocks) const;

private:
    template <class F>
    void for_each_chunk(std::uint64_t entry, F&& f) const;
    template <class F>
    void for_each_stream_chunk(std::uint64_t stream, F&& f) const;

    const archive::Index& x_;
    std::vector<std::uint32_t> refs_;       // per chunk: references from entries
    std::vector<double> share_;             // per chunk: archive bytes of its block
    std::vector<std::uint64_t> attributed_; // per entry
    std::vector<std::uint32_t> codecs_of_;  // per entry: index into codec_names_
    std::vector<std::string> codec_names_;
    std::uint64_t unattributed_ = 0;
};

std::string entry_details_to_json(const EntryDetails& d);
std::string entry_details_to_text(const EntryDetails& d);

} // namespace packer::engine
