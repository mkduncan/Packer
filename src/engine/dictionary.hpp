// Shared dictionaries (D-0035): a dictionary trained from a
// lane's first block with zstd's ZDICT trainers, stored as a stream in a
// block of its own, and read as raw content by the codecs that support it
// (zstd, lz4) in the lane's later blocks. It is stored only when its
// measured savings pay for its own stored bytes.
#pragma once

#include "core/bytes.hpp"
#include "core/error.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace packer::engine {

struct OptimizerConfig;
struct BlockHint;
struct SkippedCandidate;

// Bytes of a lane's first block given to the trainer: at most 32x the
// dictionary size and 8 MiB (training time grows with the input).
std::uint64_t training_budget(std::uint64_t dictionary_size) noexcept;

// Trains a dictionary of at most `size` bytes from `data`, cut into the
// sample lengths `samples` (which add up to data.size()), with zstd's
// trainers (k=200, d=8): effort 1 FastCover at acceleration 10, effort 2
// FastCover at acceleration 1, effort 3 COVER when `text` (COVER took 86 s
// on 3 MiB of binary data against FastCover's 0.04 s; D-0035), else as
// effort 2. Single-threaded and deterministic. Returns the dictionary's
// content without ZDICT's header and entropy tables (codecs read it as a
// raw prefix), or an error when the input is too small to train on.
Result<Bytes> train_dictionary(ByteSpan data, std::span<const std::size_t> samples, std::uint64_t size,
                               std::uint32_t effort, bool text);

// Whether a lane's blocks can use a dictionary: dictionaries enabled,
// candidates measured (analysis depth >= 1), a codec that reads raw
// dictionaries among the lane's candidates, and a lane the optimizer does
// not store or probe as already compressed.
bool dictionary_lane(const OptimizerConfig& cfg, const BlockHint& hint);

// What the dictionary is expected to save on `block`: the smallest output
// of the lane's dictionary-capable codecs without it minus the smallest
// with it, measured on the block's first MiB and first 2 MiB; the savings
// of the second MiB are extrapolated over the rest of the block (text gains
// mostly at the start, machine code throughout). 0 when it does not help.
std::uint64_t dictionary_gain(ByteSpan block, ByteSpan dictionary, const OptimizerConfig& cfg,
                              const BlockHint& hint, std::vector<SkippedCandidate>* skipped = nullptr);

// Archive bytes the dictionary adds: its smallest output of the lane's
// dictionary-capable codecs plus its block header and the block, chunk, and
// stream descriptors in both index copies.
std::uint64_t dictionary_cost(ByteSpan dictionary, const OptimizerConfig& cfg, const BlockHint& hint,
                              std::vector<SkippedCandidate>* skipped = nullptr);

// Delta coding (D-0036) uses the same mechanism with an earlier similar
// stream as the dependency. A lane's streams may be delta-coded when
// candidates are measured (analysis depth >= 1), the lane is given to a
// codec, and zstd (the codec whose window can span a whole base) is among
// its candidates.
bool delta_lane(const OptimizerConfig& cfg, const BlockHint& hint);

// The quick test before a stream is delta-coded: zstd at its default level
// on `fresh` (the stream's bytes that chunk deduplication would store)
// alone, and on the whole `target` after `base` with a window spanning both.
// (Giving the first the end of the open block as context, to model the
// solid block, chose fewer deltas and larger archives; D-0036.)
struct DeltaEstimate {
    std::uint64_t without = 0, with = 0;
};
DeltaEstimate delta_estimate(ByteSpan target, ByteSpan fresh, ByteSpan base, const OptimizerConfig& cfg,
                             std::vector<SkippedCandidate>* skipped = nullptr);

} // namespace packer::engine
