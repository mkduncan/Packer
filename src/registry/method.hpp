// Codec, filter, and stream-transform interfaces.
//
// Every method has a permanent 16-bit identifier that is never reused for a
// different bitstream, plus a version. Parameters are described by a schema
// (ParamSpec) from which the GUI and the profile validator derive their
// controls and ranges; parameters marked `stored` are serialized into the
// archive and are the only encoder settings a decoder may depend on.
#pragma once

#include "core/bytes.hpp"
#include "core/error.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace packer {

enum class MethodKind : std::uint8_t {
    codec,     // block entropy/LZ coder, last stage of a block pipeline
    filter,    // reversible pre-codec block transform (delta, shuffle, BCJ)
    transform, // stream transform producing a derived stream (precompression)
};

enum class Tier : std::uint8_t { core, extended, experimental };

std::string_view method_kind_name(MethodKind k) noexcept;
std::string_view tier_name(Tier t) noexcept;

struct ParamSpec {
    std::string_view key;   // stable profile key, e.g. "level"
    std::string_view label; // GUI label
    std::string_view help;  // tooltip text
    std::int64_t min = 0;
    std::int64_t max = 0;
    std::int64_t def = 0;
    bool stored = false; // serialized into the archive (decoder-relevant or diagnostic)
    // The version of the method that brought this parameter. A block for which it has its general value is
    // written as the version before, without it.
    std::uint16_t since = 1;
    std::span<const std::string_view> choices{}; // enum labels; value = index
    // With it, `def` leaves the value to the content of a block (D-0117), and this is the value for content
    // that has none of its own. Archives hold this one, never `def`.
    std::optional<std::int64_t> general{};
};

struct MethodInfo {
    std::uint16_t id = 0;
    std::uint16_t version = 1;
    MethodKind kind = MethodKind::codec;
    std::string_view key;          // stable machine name, e.g. "zstd"
    std::string_view display_name; // e.g. "Zstandard"
    std::string_view family;       // e.g. "LZ77 + FSE/Huffman"
    std::string_view library;      // implementing library
    std::string_view library_version;
    std::string_view license; // SPDX expression of the linked code
    Tier tier = Tier::core;
    std::span<const ParamSpec> params{};
    std::string_view speed_note;
    std::string_view memory_note;
    std::string_view suitable_for;
    std::string_view decoder_note;
    bool has_encoder = true;
    bool has_decoder = true;
    bool whole_buffer = true;             // requires whole-buffer access (blocks are size-bounded)
    bool safe_for_untrusted = true;       // decoder hardened against malformed input
    bool pinned_encoder = false;          // inverse re-runs a pinned encoder
    bool stable_public_format = false;    // eligible for the Archive Preservation profile
    bool raw_dictionary = false;          // codec reads one dependency as raw dictionary content
    std::uint64_t max_input = 1ull << 32; // largest supported raw block / stream size
};

using ParamValues = std::vector<std::int64_t>; // index-aligned with MethodInfo::params

ParamValues default_params(const MethodInfo& info);
// `v`, or the general value where `v` leaves it to the content.
std::int64_t settled(const ParamSpec& spec, std::int64_t v) noexcept;
// The oldest version of the method that has all the parameters which `values` needs.
std::uint16_t version_for(const MethodInfo& info, const ParamValues& values) noexcept;
// Serializes the `stored` parameters (varint count, then index/zigzag value pairs).
Bytes serialize_params(const MethodInfo& info, const ParamValues& values);
// Parses and range-checks the stored parameters that an archive holds for a
// version of the method; parameters that are not stored take their defaults.
Result<ParamValues> parse_params(const MethodInfo& info, ByteSpan stored, std::uint16_t version = UINT16_MAX);
std::optional<std::size_t> param_index(const MethodInfo& info, std::string_view key);

struct BlockContext {
    // Contents of the block's dependency streams (dictionaries or delta bases),
    // in the order recorded in the block descriptor.
    std::span<const ByteSpan> dependencies{};
    std::stop_token stop{};
    int threads = 1;
    // The encoder may search for matches on a second thread, when its output stays the same.
    bool second_thread = false;
};

class BlockMethod {
public:
    virtual ~BlockMethod() = default;
    [[nodiscard]] virtual const MethodInfo& info() const = 0;
    // Encodes the whole input. May fail (e.g. limit_exceeded); never aborts.
    virtual Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const = 0;
    // Decodes into `out`, whose size is the exact expected output size taken
    // from the archive; any mismatch is reported as corrupt.
    virtual Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                          const BlockContext& ctx) const = 0;
    // Memory the decoder needs for this configuration (recorded per block).
    [[nodiscard]] virtual std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const;
    // Estimated peak memory the encoder needs (input, working state, and output buffer).
    [[nodiscard]] virtual std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const;
    // Rejects in-range values the codec still cannot use (e.g. gaps in a
    // range); profile validation reports the message before any job starts.
    [[nodiscard]] virtual Status check_params(const ParamValues&) const { return {}; }
    // History (window, dictionary, or model memory) the decoder keeps for
    // this configuration and input size; 0 for codecs with a small fixed
    // window. resources.max_dictionary_mib bounds it.
    [[nodiscard]] virtual std::uint64_t dictionary_size(const ParamValues&, std::uint64_t) const { return 0; }
    // Parameters adjusted so dictionary_size() <= max_bytes, or std::nullopt
    // when the codec cannot meet the limit for this input size.
    [[nodiscard]] virtual std::optional<ParamValues>
    limit_dictionary(const ParamValues& p, std::uint64_t raw_size, std::uint64_t max_bytes) const {
        if (dictionary_size(p, raw_size) <= max_bytes)
            return p;
        return std::nullopt;
    }
    // Parameters adjusted so encode_memory(q, raw_size) <= max_bytes (lowering
    // window, dictionary, model memory, or block size), or std::nullopt when
    // even the codec's minimum settings exceed max_bytes.
    [[nodiscard]] virtual std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw_size,
                                                                std::uint64_t max_bytes) const {
        if (encode_memory(p, raw_size) <= max_bytes)
            return p;
        return std::nullopt;
    }
    // Parameters whose match window spans a `dependency_size`-byte raw
    // dictionary followed by the input (delta coding, D-0036); unchanged
    // when it already does or the codec has no such parameter.
    [[nodiscard]] virtual ParamValues reach_dependency(const ParamValues& p, std::uint64_t,
                                                       std::uint64_t) const {
        return p;
    }
    // Adds to `p`, as read from an archive, the parameters that only the start
    // of the packed data tells (kPeek bytes of it), for what the program shows.
    static constexpr std::uint64_t kPeek = 16;
    virtual void read_from_data(ByteSpan, ParamValues&) const {}
    // Parameters that write the same stream format another way (another
    // encoder) and may come out smaller; the optimizer tries them on the
    // sample when it explores parameters (depth >= 2, D-0066).
    [[nodiscard]] virtual std::vector<ParamValues> alternatives(const ParamValues&) const { return {}; }
};

// A transform to offer first to a part, or to the sub-stream of a part that
// begins at `offset` (an entry of the part's boundaries; 0 for a part without
// any), with what that transform's forward needs to know beyond the bytes
// themselves (TransformContext::hint), e.g. the PNG image header that
// deflate-rebuild passes to png-unfilter (D-0058). Hints are not stored.
struct PartHint {
    std::size_t part = 0;
    std::uint64_t offset = 0;
    std::string transform;
    Bytes context;
};

// Output of a forward stream transform: the parts that are stored (or further
// transformed) and the transform's reconstruction parameters.
struct TransformOutput {
    Bytes params;
    std::vector<Bytes> parts;
    std::string note; // human-readable explanation for decision records
    // Optional, empty or one entry per part: offsets (ascending, the first 0)
    // where independent sub-streams of the part begin, for further
    // decomposition.
    std::vector<std::vector<std::uint64_t>> part_boundaries;
    std::vector<PartHint> hints;
    bool terminal_parts = false; // parts are leaf representations; skip unhinted child transforms
    bool measure_parts = false;  // the transform guard measures the parts although they are not larger
    std::optional<std::size_t> pixels{};  // the part that holds a picture's palette indices, a byte each
    std::optional<std::size_t> columns{}; // the part that holds the cells of a table, column by column
};

struct TransformContext {
    std::stop_token stop{};
    std::uint64_t max_expansion = 0; // total bytes the parts may occupy
    unsigned threads = 1;            // for independent work; the output does not depend on it
    ByteSpan hint{};                 // the parent's PartHint::context when this transform is the hinted one
    // forward() leaves a compressed stream inside the input as it is when it
    // inflates to this many times its size or more (0: no limit).
    std::uint32_t max_stream_inflation = 0;
    std::uint16_t method_version = 0; // stored method version during inverse() (0 = latest)
    std::optional<std::chrono::steady_clock::time_point> deadline{}; // soft per-item deadline for forward()

    [[nodiscard]] bool expired() const noexcept {
        return stop.stop_requested() || (deadline && std::chrono::steady_clock::now() >= *deadline);
    }
};

// Bytes of a part: in the buffer `owner` keeps, or in `copy`.
struct PartView {
    ByteSpan bytes;
    std::shared_ptr<const Bytes> owner{};
    Bytes copy{};

    // For a view that is kept: a slice would keep its whole block in memory.
    void keep_only_bytes();
};

// Bytes of a part that one view can cover without a copy.
struct PartRun {
    std::uint64_t length = 0;
    bool loads = false; // reading them brings another block into memory
};

// The parts of a derived stream, read range by range, by one thread at a time.
class PartSource {
public:
    virtual ~PartSource() = default;
    [[nodiscard]] virtual std::size_t count() const = 0;
    [[nodiscard]] virtual std::uint64_t size(std::size_t part) const = 0;
    // The range must lie within the part.
    virtual Result<PartView> read(std::size_t part, std::uint64_t offset, std::uint64_t length) = 0;
    // Of the `limit` bytes from `offset` on, those that read() returns as a
    // view of what it holds anyway. By default all of them.
    virtual PartRun run(std::size_t part, std::uint64_t offset, std::uint64_t limit);
};

class StreamTransform {
public:
    virtual ~StreamTransform() = default;
    [[nodiscard]] virtual const MethodInfo& info() const = 0;
    // Returns std::nullopt when the transform does not apply to this input.
    virtual Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                           const TransformContext& ctx) const = 0;
    // Reconstructs the original bytes from the parts; `expected_size` is the
    // recorded output size.
    virtual Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params,
                                  std::uint64_t expected_size, const TransformContext& ctx) const = 0;
    // The same from parts that need not be in memory at once. By default they
    // are read whole, and no more than their sizes is held.
    virtual Result<Bytes> inverse_from(PartSource& parts, ByteSpan params, std::uint64_t expected_size,
                                       const TransformContext& ctx) const;
    // What inverse() needs besides the parts and its output, where that can be
    // many times both, as for the coefficients of a picture. Nothing when the
    // parts do not say. No parts: they are not known yet.
    [[nodiscard]] virtual std::optional<std::uint64_t> working_memory(std::span<const ByteSpan> parts) const;
};

} // namespace packer
