// Adaptive block optimizer (D-0022).
//
// Each solid block's representation is chosen in the ten optimizer stages (docs/optimizer.md):
// candidate filtering against hard limits (dictionary, decoder memory),
// compressibility estimation (entropy and a fast probe), representative
// sampling, parameter exploration, full compression of the most promising
// candidates, exact stored-cost calculation, round-trip verification, and
// selection. Every block gets a decision record explaining the choice.
//
// Selection depends only on the block's bytes and the profile (sizes are
// measured, times come from a static throughput model), so archives are
// reproducible. Wall-clock deadlines only reduce how many candidates are
// tried, and are ignored in deterministic mode.
#pragma once

#include "analysis/identify.hpp"
#include "archive/pipeline.hpp"
#include "config/profile.hpp"
#include "core/work_meter.hpp"
#include "engine/content_settings.hpp"
#include "registry/registry.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace packer::engine {

struct Progress;

// Modeled single-thread throughput of a codec configuration in MB/s. A
// static table (D-0022) keeps selection independent of machine load.
struct SpeedModel {
    double encode_mbps = 0;
    double decode_mbps = 0;
};
SpeedModel modeled_speed(std::string_view codec, const ParamValues& p);

// Typical compressed size relative to zstd at its default level, used where
// no measurement exists (analysis depth 0). Heuristic.
double typical_size_factor(std::string_view codec, const ParamValues& p);

struct CandidateResult {
    std::string method; // e.g. "zstd(level=9,window_log=0,long=0)"
    std::string stage;  // filtered, modeled, sampled, compressed, selected, failed
    std::string note;
    std::uint64_t sample_in = 0, sample_out = 0; // measured on the sample
    std::uint64_t payload = 0;                   // measured full payload (0 when not compressed)
    std::uint64_t stored_cost = 0;               // payload + block header + index descriptors
    bool measured = false;                       // stored_cost from a full compression (else estimated)
    std::uint64_t decode_memory = 0;
    double encode_seconds = 0, decode_seconds = 0; // modeled
    double score = 0;                              // objective cost, lower is better
};

struct BlockDecision {
    std::uint64_t block = 0;
    std::uint64_t raw_size = 0;
    std::string lane;    // content group or format rule that filled the block
    std::string content; // most common formats in the block
    double entropy = 0;  // order-0 bits per byte of the sample
    std::string chosen;
    std::string setting; // what the content decided of the codec's parameters: "text: lc 4, pb 0" (D-0117)
    std::uint64_t stored_cost = 0;
    std::string reason;
    std::vector<CandidateResult> candidates;
};

// A block of the archive that an update replaces: what packed it, and how small it got. Anybody can have made
// that archive, so this only picks one of the configurations that the profile's own search would try.
struct OldBlock {
    std::vector<archive::Stage> stages;
    std::uint64_t raw_size = 0;
    std::uint64_t stored_size = 0; // payload bytes
    bool reads_dependency = false; // a dictionary or a delta base
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct BlockHint {
    std::string lane = "all";
    std::map<std::string, std::uint64_t> formats; // format key -> bytes in this block
    std::map<std::string, std::uint64_t> filters; // block filter identification recommends -> bytes
    std::map<Content, std::uint64_t> contents;    // kind of content, for the codecs' settings -> bytes
    bool force_store = false;                     // format rule action "store"
    std::string force_codec;                      // format rule action "codec:<key>"
    std::string rule;                             // the rule's pattern
    // Raw bytes per block, if below the profile's block size. Methods then get
    // at most that much dictionary and four times that much decoder memory.
    std::uint64_t max_block = 0;
    bool allow_split = false; // optimizer may split a large solid block for slow-decode codecs
    // Raw bytes of a block that is larger than the profile's because its content
    // repeats over a long distance (D-0116), or 0. A sample does not show that.
    std::uint64_t grown = 0;
    // The lane's shared dictionary (D-0035): a stream held in an earlier
    // block that dictionary-capable codecs may read as raw content.
    // A delta base (D-0036) is read the same way: an earlier stream the
    // block's content resembles, with the codec's window widened to span it.
    struct Dictionary {
        std::uint64_t stream = 0;
        std::shared_ptr<const Bytes> content;
        bool delta = false;
    };
    std::optional<Dictionary> dictionary;
    // The parts of this block that an old block held, in order (updates only). The method of the block that
    // held most of them is tried first, and the search is left out when it packs them as well as before.
    struct Origin {
        std::uint64_t offset = 0;
        std::uint64_t length = 0;
        std::shared_ptr<const OldBlock> block;
    };
    std::vector<Origin> origins;
    // For the display alone: where this block says how long it will take, as which task. It speaks for its
    // slices when several are packed at once. One that is packed alone speaks itself, and `after_slice` is
    // what the block has to do then.
    WorkMeter* meter = nullptr;
    std::size_t task = 0;
    bool is_slice = false;
    std::optional<WorkTime> after_slice;

    // Streams with equal keys share a solid lane.
    std::string key() const { return max_block ? lane + " (bulk)" : lane; }
    std::uint64_t block_size(std::uint64_t profile) const {
        return max_block ? std::min(max_block, profile) : profile;
    }

    // Counts `bytes` of a stream with classification `c` into this block.
    void add(const analysis::Classification& c, std::uint64_t bytes);
};

// Where a stream's bytes go (shared by create and analyze), from the format
// policy of `path` (the item's path in the archive, engine/policy.hpp): the
// group of a solid:<name> rule ("solid <name>"), else the content group with
// solid.group_by_type, otherwise "all"; a rule forcing the method ("store" or
// "codec:<key>") gives the stream a lane of its own within that group,
// named "rule <n> (<pattern> -> <action>)" with n counted from 1, as listed.
BlockHint route_for(const config::Profile& p, const analysis::Classification& c, std::string_view path);

// Raw bytes per block of the bulk streams of documents. A decoded block is held
// whole, so the profile's block size would cost many times the document's size
// in memory when it is extracted.
inline constexpr std::uint64_t kBulkBlock = 16ull << 20;

// Order-0 entropy (bits per byte) from which a block sample is probed and,
// when a fast LZ4 pass saves under 1%, stored without trying the codecs.
inline constexpr double kIncompressibleEntropy = 7.9;

// Maximum raw size per output block when a slow-to-decode codec (bsc, ppmd,
// zpaq >= 3, kanzi >= 7) compresses a large solid block, so parallel decoding
// fits multiple blocks inside the prefetcher budget.
inline constexpr std::uint64_t kSlowDecodeBlockCap = 12ull << 20;

// Maximum allowed stored-cost overhead (in basis points; 35 bps = 0.35%) when
// replacing a slow-decode solid block with independently optimized slices of
// up to `kSlowDecodeBlockCap` bytes.
inline constexpr std::uint64_t kSlowDecodeSplitMaxOverheadBps = 35;

// How much larger than at its old blocks' ratio (in basis points; 100 = 1%) a block may get before an update
// looks for a better method than theirs. Blocks below kMinRecorded are searched in any case: their sample is
// the whole block.
inline constexpr std::uint64_t kRecordedMaxWorseBps = 100;
inline constexpr std::uint64_t kMinRecorded = 1ull << 20;

// Skip post-winner slow-decode splitting when one identified format makes up
// at least this share (basis points; 9500 = 95%) of the block's bytes, since
// single-format blocks (XML, logs, uniform text) lose long-range BWT/PPMd
// context when sliced.
inline constexpr std::uint64_t kSlowDecodeSplitDominantFormatBps = 9500;

// True for codecs whose per-block decode memory or single-thread decode time
// benefits from capping solid block size at `kSlowDecodeBlockCap`.
bool is_slow_decode_codec(std::string_view key, const ParamValues& params) noexcept;

// True when a block's identified format composition is diverse enough (or
// unspecified) to attempt post-winner slow-decode splitting.
bool slow_decode_block_worth_splitting(const BlockHint& hint) noexcept;

// Streams a stream transform may see: between these sizes, held whole in
// memory.
inline constexpr std::uint64_t kMinTransformInput = 64;
inline constexpr std::uint64_t kMaxTransformInput = 256ull << 20;
// Bytes the parts of an item's decomposition may total at every level
//: at most resources.max_expansion_ratio x the item's size, and
// together with the item at most resources.max_expanded_mib.
std::uint64_t decomposition_budget(const config::Profile& p, std::uint64_t item_size);

// The stream transforms to try on a stream, in order (shared by create and
// analyze): the transformations identification recommends that are
// registered, available, and enabled in the profile; none when the policy
// of the stream (classification `c`, item path `path`) allows no nested
// processing (store, no_transforms, depth:0), when its size is outside the
// limits above, or with resources.max_nesting_depth 0.
std::vector<const StreamTransform*> stream_transform_candidates(const config::Profile& p,
                                                                const analysis::Classification& c,
                                                                std::string_view path, std::uint64_t size);
// The first of them, or nullptr.
const StreamTransform* stream_transform_for(const config::Profile& p, const analysis::Classification& c,
                                            std::string_view path, std::uint64_t size);

// Why a stream was or was not stored through a transform (decision record).
struct TransformRecord {
    std::string item;        // archive path of the stream
    std::string part;        // empty for the item itself, else the path of part indices ("2", "2/1")
    std::uint32_t depth = 1; // nesting level of the transform: 1 = applied to the item
    std::string method;      // transform key
    bool applied = false;
    std::string note; // what was found, or why it was not applied
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct OptimizerConfig {
    struct Candidate {
        const MethodEntry* method = nullptr;
        ParamValues params;
    };
    std::vector<Candidate> candidates;              // enabled codecs
    std::vector<Candidate> filters;                 // enabled block filters (stage 6)
    std::vector<Candidate> delta_readers;           // for delta blocks, when no enabled codec reads a base
    std::map<std::string, ParamValues> rule_codecs; // codecs named by format rules
    config::Objective objective = config::Objective::balanced;
    config::Profile::Optimization::Weights weights;
    std::uint32_t depth = 1;
    std::uint32_t max_candidates = 4;
    std::uint32_t max_full = 1;  // candidates compressed in full
    bool check_settings = false; // those with a setting for their content only when a sample confirms it
    std::uint32_t concurrency = 1;
    std::uint32_t min_savings_percent = 0;
    std::uint32_t candidate_deadline_ms = 0;
    std::uint64_t max_decode_memory = 0;     // bytes; 0 = unlimited
    std::uint64_t max_dictionary = 0;        // bytes; 0 = codec settings
    std::uint64_t max_memory = 0;            // bytes; 0 = automatic (2 GiB)
    std::uint64_t max_task_memory = 0;       // bytes; 0 = automatic
    std::uint64_t codec_memory_budget = 0;   // deterministic per-block encoder fitting cap; 0 = uncapped
    std::uint64_t slow_decode_block_cap = 0; // cap raw bytes per output block for slow-decode codecs; 0 = off
    std::optional<double> target_ratio;
    // Shared dictionaries (profile `dictionaries`; D-0035).
    bool dictionaries = false;
    std::uint64_t dictionary_size = 0; // bytes
    std::uint32_t dictionary_effort = 2;
    bool redundant_index = true;
    bool deterministic = false;
    bool second_thread = false; // BlockContext::second_thread
    std::uint64_t min_recorded =
        kMinRecorded; // smaller blocks do not try the method of their old block first
    std::optional<std::chrono::steady_clock::time_point> soft_deadline;
    const Progress* progress = nullptr; // optional: excludes paused time from soft_deadline
    // Optional clock injection for deterministic tests (falls back to progress->now(), then
    // steady_clock::now).
    std::function<std::chrono::steady_clock::time_point()> clock;
    std::chrono::steady_clock::time_point now() const;
};

bool soft_deadline_passed(const OptimizerConfig& cfg);

// Deterministic usable heap budget for `p`, taking the smaller of the
// configured `resources.max_memory_mib` and any OS process memory limit
// minus runtime overhead. Returns 0 when neither limit is set.
std::uint64_t effective_memory_budget(const config::Profile& p) noexcept;

// `start` is the job start; the soft deadline keeps 20% of the time budget
// for in-flight blocks, the index, and verification.
OptimizerConfig make_optimizer_config(const config::Profile& p, bool deterministic,
                                      std::chrono::steady_clock::time_point start);

// Human-readable cost model of an objective (for reports and the GUI).
std::string objective_formula(const OptimizerConfig& cfg);

// An optional candidate, estimate, transform, or user-chosen codec skipped
// (or stored uncompressed) after running out of memory (D-0047).
struct SkippedCandidate {
    std::string kind;      // "candidate", "codec", "estimate", or "transform"
    std::string candidate; // method/probe/transform name
    std::string cap;       // active memory cap text (e.g. "200 MiB")
    std::string reason;    // one-line diagnostic message
    std::optional<std::uint64_t> block;
    std::string item; // archive item path (for transforms / per-item estimates)
};

// Base method key for deduplicating repeated skip warnings (strips codec
// parameters such as "(order=8,memory_mib=64)" for candidate/codec entries).
std::string_view skipped_method_key(const SkippedCandidate& s) noexcept;

struct OptimizedBlock {
    archive::EncodedBlock block;
    std::vector<archive::EncodedBlock> extra_blocks; // slices 1..N-1 when split under slow_decode_block_cap
    bool stored_raw = false;
    std::string fallback_note; // a codec failed or failed verification
    BlockDecision decision;
    std::vector<std::uint64_t> dependencies; // the lane dictionary's stream when the chosen codec reads it
    std::vector<SkippedCandidate> skipped_candidates;
};

// Peak encoder working memory estimate for a block of `raw_size` under `hint`
// and `cfg` (returns at least `raw_size * 2` when stored raw or compressed).
std::uint64_t estimate_block_encode_memory(const OptimizerConfig& cfg, const BlockHint& hint,
                                           std::uint64_t raw_size);

Result<OptimizedBlock> optimize_block(const Bytes& raw, const BlockHint& hint, const OptimizerConfig& cfg,
                                      std::stop_token stop, unsigned threads = 1,
                                      std::uint64_t memory_budget = 0);

// The first step of optimize_block for a block of an update (BlockHint::origins): packs it with the method of
// the old block that held most of it. Nothing when the profile's search would not try that method, or when
// the result is more than kRecordedMaxWorseBps larger than the same bytes were.
Result<std::optional<OptimizedBlock>> pack_as_before(const Bytes& raw, const BlockHint& hint,
                                                     const OptimizerConfig& cfg, const std::stop_token& stop,
                                                     unsigned threads, std::uint64_t memory_budget);

// Archive bytes a block occupies besides its payload: the block header plus
// its descriptor in one or two index copies (offset varint counted as 5 bytes).
std::uint64_t block_overhead(const std::vector<archive::Stage>& stages, std::uint64_t raw_size,
                             std::uint64_t payload, std::uint64_t decode_memory,
                             std::span<const std::uint64_t> dependencies = {}, bool redundant_index = true);

std::string describe_stages(const std::vector<archive::Stage>& stages);

// What packed a block: `chosen`, with the setting its content decided in brackets.
std::string chosen_text(const BlockDecision& d);

} // namespace packer::engine
