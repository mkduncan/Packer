// Deduplication (Section 12, D-0034): chunking strategies, scopes, and the
// streaming boundary finder. Chunk boundaries are a writer-side choice; the
// archive records chunks by block, offset, length, and BLAKE3-256 digest, and
// equal content is recognized only by equal digests.
#pragma once

#include "config/profile.hpp"
#include "core/bytes.hpp"
#include "core/hash.hpp"

#include <cstdint>
#include <cstring>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace packer::engine {

struct OptimizerConfig;
struct BlockHint;

enum class Chunking : std::uint8_t {
    whole_file, // identical streams only; no sub-file chunks
    fixed,      // equal-size chunks
    fastcdc,    // content-defined (gear hash, normalized chunking)
};

// Where a duplicate may be found: anywhere in the archive, only within the
// same content group (lane), or only within the same stream.
enum class DedupScope : std::uint8_t { archive, group, file };

struct ChunkSizes {
    std::uint32_t min = 0, avg = 0, max = 0;
};

struct DedupSettings {
    bool enabled = false;
    // Similarity detection and delta coding (D-0036): streams whose
    // estimated resemblance to an earlier one is at least `threshold`
    // percent are coded against it, along chains of at most `max_delta_depth`
    // deltas. Not within the file scope (it never crosses streams).
    bool similarity = false;
    std::uint32_t threshold = 50;
    std::uint32_t max_delta_depth = 2;
    Chunking chunking = Chunking::fastcdc;
    DedupScope scope = DedupScope::archive;
    ChunkSizes sizes;
    // How far back within a block every enabled codec matches (bytes; 0 when
    // one of them has only a small fixed window). Repeats in the same block
    // closer than this are left to the codec.
    std::uint64_t codec_reach = 0;
    // The longest of those histories: a similar stream whose base is in the
    // same open block within it is left to the codec (D-0036).
    std::uint64_t longest_reach = 0;
    bool chunked() const noexcept { return enabled && chunking != Chunking::whole_file; }
    // Identical streams are shared between entries (not within one stream).
    bool shares_streams() const noexcept { return enabled && scope != DedupScope::file; }
};

DedupSettings dedup_settings(const config::Profile& p);
std::string_view chunking_name(Chunking c) noexcept;
std::string_view scope_name(DedupScope s) noexcept;

// Streaming boundary finder. Feed a stream's bytes in order: each call says
// how many bytes of `data` complete the current chunk (cut) or that all of
// them belong to it. Boundaries depend only on the content and the distance
// from the previous boundary, never on how the stream is split into calls.
class Chunker {
public:
    Chunker() = default;
    Chunker(Chunking kind, ChunkSizes sizes);

    struct Scan {
        std::size_t consumed = 0;
        bool cut = false;
    };
    Scan scan(ByteSpan data) noexcept;
    void reset() noexcept {
        pos_ = 0;
        fp_ = 0;
    }

private:
    Chunking kind_ = Chunking::fixed;
    ChunkSizes s_;
    std::uint64_t mask_small_ = 0, mask_large_ = 0;
    std::uint64_t pos_ = 0, fp_ = 0;
};

// End offsets of the chunks of a whole buffer.
std::vector<std::size_t> chunk_boundaries(ByteSpan data, Chunking kind, ChunkSizes sizes);

struct DigestHash {
    std::size_t operator()(const Digest256& d) const noexcept {
        std::size_t h;
        std::memcpy(&h, d.data(), sizeof h);
        return h;
    }
};

// The shortest match distance among the codecs a block of `block_size`
// bytes may be compressed with (their history after the dictionary limit),
// for DedupSettings::codec_reach; with `longest`, the longest (the strong
// codecs of a profile have the long histories and win large solid blocks).
std::uint64_t codec_reach(const OptimizerConfig& cfg, std::uint64_t block_size, bool longest = false);

// Whether the optimizer gives a lane's blocks to a codec: not a `store`
// lane, and not the `compressed` lane it probes and usually stores.
bool codec_lane(const BlockHint& h) noexcept;

// Whether a repeat at `distance` bytes back in the same block is left to the
// codec (create's rule): within the reach, in a lane given to a codec, and
// not high-entropy bytes the optimizer may store without trying a codec.
bool codec_reaches(const DedupSettings& s, std::uint64_t distance, bool codec_lane, ByteSpan chunk);

using DigestSet = std::unordered_set<Digest256, DigestHash>;

// Similarity sketch (D-0036): the kSketchSize smallest distinct XXH3-64
// hashes of the 32 bytes ending at each content-defined anchor (a gear
// fingerprint condition met about once per 256 bytes), so an edit changes
// only the features near it and an insertion shifts none. Ascending.
inline constexpr std::size_t kSketchSize = 64;
inline constexpr std::uint64_t kMinSimilarSize = 64u << 10; // smaller streams are not sketched
using Sketch = std::vector<std::uint64_t>;
Sketch similarity_sketch(ByteSpan data);
// Estimated resemblance (Jaccard similarity of the two feature sets) in
// percent: of the kSketchSize smallest features of the union, the share
// both sketches hold (bottom-k MinHash).
std::uint32_t resemblance(const Sketch& a, const Sketch& b);

// One block's bytes after chunk deduplication, as create stores them (for
// estimates): `starts` are the offsets where streams begin (chunking
// restarts there), `earlier` holds the chunk digests of earlier blocks in
// the scope and receives this block's. Repeats are removed unless the codec
// reaches them (only possible within the block); `runs` counts the chunk
// descriptors that reference them.
struct BlockDedup {
    Bytes kept;
    std::uint64_t runs = 0;
};
BlockDedup dedup_block(ByteSpan data, std::span<const std::uint64_t> starts, const DedupSettings& s, bool codec_lane,
                       DigestSet& earlier);

} // namespace packer::engine
