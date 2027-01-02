// Internal creation pipeline helpers shared between create.cpp and update.cpp:
// solid block builder, whole-stream deduplication, similarity delta bases,
// budget partitioning, and streaming file/archive-stream ingestion.
#pragma once

#include "analysis/identify.hpp"
#include "archive/format.hpp"
#include "archive/reader.hpp"
#include "archive/writer.hpp"
#include "config/profile.hpp"
#include "core/async.hpp"
#include "core/bytes.hpp"
#include "core/error.hpp"
#include "core/hash.hpp"
#include "engine/create.hpp"
#include "engine/decompose.hpp"
#include "engine/dedup.hpp"
#include "engine/dictionary.hpp"
#include "engine/old_version.hpp"
#include "engine/optimizer.hpp"
#include "engine/progress.hpp"
#include "filesystem/file.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace packer::engine::detail {

struct BuilderBudgets {
    std::size_t block_size = 0;
    std::uint64_t capped_budget = 0;
    std::uint64_t budget = 0;
    std::uint64_t temp_limit = 0;
    DedupSettings dedup;
    std::uint64_t dedup_budget = 0;
    std::uint64_t similar_budget = 0;
    std::uint64_t open_budget = 0;
    std::uint64_t inflight_budget = 0;
};

BuilderBudgets compute_builder_budgets(const config::Profile& profile, OptimizerConfig& cfg);

// Whether an eighth or more of the second half of `block` occurs in its first
// half, by one 32-byte window in 256, chosen by its content. What occurs in the
// second half several times counts once. Two threads, if there are, look at a
// half each.
bool repeats_far(ByteSpan block, unsigned threads = 1);

class Builder {
public:
    Builder(archive::ArchiveWriter& w, const OptimizerConfig& cfg, std::size_t block_size, unsigned threads,
            std::uint64_t inflight_budget, std::uint64_t open_budget, std::uint64_t temp_limit,
            const DedupSettings& dedup, std::size_t max_dedup_entries, Progress& pr, std::stop_token stop);
    Builder(const Builder&) = delete;
    Builder& operator=(const Builder&) = delete;
    ~Builder();

    [[nodiscard]] bool chunked() const noexcept { return dedup_.chunked(); }
    [[nodiscard]] const OptimizerConfig& cfg() const noexcept { return cfg_; }

    void begin_stream(const BlockHint& route, analysis::Classification c);
    Status append(ByteSpan data);
    Result<std::vector<archive::ChunkRange>> end_stream();

    [[nodiscard]] std::uint32_t delta_hops(std::uint64_t stream) const;
    [[nodiscard]] bool delta_base_usable(std::uint64_t stream) const {
        return delta_hops(stream) < dedup_.max_delta_depth;
    }
    [[nodiscard]] bool delta_lane(const BlockHint& route) const { return engine::delta_lane(cfg_, route); }

    Result<std::optional<std::vector<archive::ChunkRange>>>
    try_delta(const std::shared_ptr<const Bytes>& data, const BlockHint& route,
              const analysis::Classification& c, std::uint64_t base_stream,
              std::shared_ptr<const Bytes> base);

    Status finish();

    // Of an update: the blocks that are not kept, by the digests of their chunks. A new block then names the
    // old blocks of its bytes (BlockHint::origins).
    using OldChunks = std::unordered_map<Digest256, std::shared_ptr<const OldBlock>, DigestHash>;
    void set_old_chunks(OldChunks chunks) { old_chunks_ = std::move(chunks); }
    // An old version whose blocks are kept, with chunks as the new index numbers them. New content refers to
    // its pieces when it holds them (`referred`); see set_last_version for the others.
    std::size_t add_old_version(OldVersion v);
    // The last version of the file that is appended next (none for a new file): the block that held it, when
    // that is not kept, and the versions whose pieces are the dictionary for what is new in the file.
    void set_last_version(std::shared_ptr<const OldBlock> block, std::vector<std::size_t> versions) {
        last_version_ = std::move(block);
        versions_ = std::move(versions);
    }

    std::uint64_t blocks = 0, stored_blocks = 0;
    double blocked_seconds = 0;
    std::uint64_t duplicate_chunks = 0, duplicate_chunk_bytes = 0;
    bool dedup_index_full = false;
    std::map<std::string, std::uint64_t> methods;
    std::vector<std::string> notes;
    std::vector<SkippedCandidate> skipped_candidates;
    std::vector<BlockDecision> decisions;
    std::vector<TransformRecord> transforms;
    std::uint64_t dictionaries_trained = 0, dictionaries = 0, dictionary_bytes = 0, dictionary_blocks = 0;
    std::vector<std::string> dictionary_notes;
    std::uint64_t similar_streams = 0, delta_blocks = 0, delta_bytes = 0, delta_reading_base = 0;
    std::uint64_t delta_left_to_codec = 0, delta_not_paying = 0, delta_estimated_savings = 0,
                  delta_early_seals = 0;

private:
    struct Where {
        std::uint64_t chunk = 0, delta = 0, length = 0;
    };
    using ChunkMap = std::unordered_map<Digest256, Where, DigestHash>;

    struct Lane {
        Bytes buf;
        std::optional<std::uint64_t> open;
        std::vector<std::uint64_t> chunk_ids;
        BlockHint hint;
        ChunkMap seen;
        enum class DictState { none, training, testing, done } dict_state = DictState::none;
        TaskHandle<std::pair<Result<Bytes>, double>> training;
        std::uint64_t training_bytes = 0;
        double training_seconds = 0;
        std::shared_ptr<const Bytes> dict;
        std::uint64_t dict_cost = 0, dict_gain = 0;
        std::uint32_t dict_tests = 0;
        std::uint64_t sealed = 0;
        std::uint64_t grown = 0;           // raw bytes of the open block, when more than the profile's
        std::vector<std::size_t> versions; // of the files in `buf`
    };
    static constexpr std::uint32_t kMaxDictionaryTests = 8;
    struct Run {
        Where where;
        Blake3 hash;
        explicit Run(const Where& w) : where(w) {}
    };
    // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
    struct Pending {
        TaskHandle<Result<OptimizedBlock>> result;
        std::uint64_t id = 0;
        std::uint64_t raw_size = 0;
        std::uint64_t reserved_bytes = 0;
        bool delta = false;
        std::map<std::string, std::uint64_t> formats;
    };

    bool codec_sees(std::uint64_t stream, const BlockHint& route, std::uint64_t size) const;
    Bytes fresh_bytes(ByteSpan data, const BlockHint& route) const;
    ChunkMap& scope_map();
    Status emit(ByteSpan chunk);
    bool codec_reaches(const Where& w, ByteSpan chunk) const;
    void extend_run(const Where& w, ByteSpan chunk);
    void end_run();
    void add_ref(std::uint64_t id);
    Result<std::optional<Where>> append_new(ByteSpan data);
    std::uint64_t open_chunk(Lane& L);
    void close_chunk(Lane& L);
    void close_current();
    Lane& fullest();
    Status start_training(Lane& L);
    Status dictionary_step(Lane& L);
    Status seal_dictionary(Lane& L);
    bool may_grow(const Lane& L) const;
    Status seal(Lane& L);
    std::optional<BlockHint::Dictionary> old_dictionary(const std::vector<std::size_t>& versions);
    std::uint64_t block_need(const BlockHint& hint, std::uint64_t raw_bytes) const;
    Status drain_ready();
    Status drain_inflight();
    Status throttle_for(std::uint64_t need);
    void launch(std::uint64_t id, std::shared_ptr<const Bytes> raw, BlockHint hint, bool delta = false);
    Status write_front();
    void record_block(const Pending& p, const std::string& method, std::size_t candidates,
                      std::uint64_t stored, const std::vector<archive::EncodedBlock>& extra = {});

    archive::ArchiveWriter& w_;
    const OptimizerConfig& cfg_;
    std::size_t block_size_;
    unsigned threads_;
    std::uint64_t inflight_budget_;
    std::uint64_t inflight_bytes_ = 0;
    std::uint64_t open_budget_;
    std::uint64_t temp_limit_;
    DedupSettings dedup_;
    std::size_t max_dedup_entries_;
    Chunker chunker_;
    Bytes pending_;
    std::optional<Run> run_;
    std::vector<archive::ChunkRange> ranges_;
    std::uint64_t stream_first_ = 0;
    ChunkMap seen_;
    ChunkMap file_seen_;
    std::size_t dedup_entries_ = 0;
    Progress& pr_;
    std::stop_token stop_;
    std::map<std::string, Lane> lanes_;
    bool finishing_ = false;
    Lane* cur_ = nullptr;
    analysis::Classification class_;
    std::uint64_t open_bytes_ = 0;
    std::size_t base_chunk_id_ = 0;
    std::vector<archive::ChunkDesc> all_chunks_;
    std::vector<Lane*> owner_;
    std::unordered_map<std::uint64_t, std::uint32_t> delta_hops_;
    std::deque<Pending> inflight_;
    std::uint64_t next_block_ = 0;
    std::uint64_t expected_real_block_ = 0;
    std::vector<std::vector<std::pair<std::uint64_t, std::uint64_t>>> logical_to_real_;
    OldChunks old_chunks_;
    std::shared_ptr<const OldBlock> last_version_;
    std::vector<OldVersion> old_versions_;
    std::vector<std::size_t> versions_; // of the file that is appended
    ChunkMap old_pieces_;
    DigestSet referred_; // pieces that new content refers to
};

struct ReadOutcome {
    std::uint64_t stream = 0;
    std::uint64_t size = 0;
    Digest256 digest{};
    bool fresh = true;
    std::optional<archive::ContentOrigin> origin;
};

class SharedStreams {
public:
    SharedStreams(const DedupSettings& s, Progress& pr)
        : on_(s.shares_streams()), group_(s.scope == DedupScope::group), pr_(pr) {}

    [[nodiscard]] bool active() const noexcept { return on_; }
    [[nodiscard]] bool group_scoped() const noexcept { return group_; }
    [[nodiscard]] bool size_seen(std::uint64_t size) const { return on_ && sizes_.contains(size); }
    std::optional<std::uint64_t> find(const Digest256& d, std::uint64_t size, std::string_view lane);
    void add(const Digest256& d, std::uint64_t size, std::string_view lane, std::uint64_t stream);
    void forget(std::uint64_t stream);

    std::uint64_t shared = 0, shared_bytes = 0;

private:
    using Key = std::tuple<Digest256, std::uint64_t, std::string>;
    [[nodiscard]] Key key(const Digest256& d, std::uint64_t size, std::string_view lane) const {
        return {d, size, group_ ? std::string(lane) : std::string()};
    }
    bool on_, group_;
    Progress& pr_;
    std::map<Key, std::uint64_t> map_;
    std::set<std::uint64_t> sizes_;
};

class SimilarStreams {
public:
    SimilarStreams(const DedupSettings& s, std::uint64_t budget, Progress& pr)
        : on_(s.similarity), group_(s.scope == DedupScope::group), threshold_(s.threshold), budget_(budget),
          pr_(pr) {}
    SimilarStreams(const SimilarStreams&) = delete;
    SimilarStreams& operator=(const SimilarStreams&) = delete;
    ~SimilarStreams() { pr_.memory_in_use -= held_; }

    [[nodiscard]] bool eligible(std::uint64_t size) const {
        return on_ && size >= kMinSimilarSize && size <= budget_ / 4;
    }

    struct Base {
        std::uint64_t stream = 0;
        std::shared_ptr<const Bytes> content;
    };
    template <class Usable>
    std::optional<Base> find(const Sketch& s, std::string_view lane, Usable usable) {
        std::unordered_map<std::uint64_t, std::uint32_t> hits;
        for (const auto f : s)
            if (const auto it = inv_.find(f); it != inv_.end())
                for (const auto id : it->second)
                    ++hits[id];
        std::vector<std::pair<std::uint32_t, std::uint64_t>> order;
        order.reserve(hits.size());
        for (const auto& [id, n] : hits)
            order.emplace_back(n, id);
        std::sort(order.begin(), order.end(), std::greater<>());
        std::optional<Base> best;
        std::uint32_t best_r = 0;
        std::uint64_t best_id = 0;
        for (std::size_t k = 0; k < std::min<std::size_t>(order.size(), 16); ++k) {
            const std::uint64_t id = order[k].second;
            const Item& it = items_[static_cast<std::size_t>(id - first_)];
            if (group_ && it.lane != lane)
                continue;
            const std::uint32_t r = resemblance(s, it.sketch);
            if (r < threshold_ || (best && (r < best_r || (r == best_r && id <= best_id))) ||
                !usable(it.stream))
                continue;
            best = Base{it.stream, it.content};
            best_r = r;
            best_id = id;
        }
        return best;
    }
    void add(Sketch s, std::uint64_t stream, std::shared_ptr<const Bytes> content, std::string_view lane);
    void forget(std::uint64_t stream);

    std::uint64_t dropped = 0;

private:
    struct Item {
        Sketch sketch;
        std::uint64_t stream = 0;
        std::shared_ptr<const Bytes> content;
        std::string lane;
    };
    void drop(const Item& it, std::uint64_t id);
    bool on_, group_;
    std::uint32_t threshold_;
    std::uint64_t budget_;
    Progress& pr_;
    std::uint64_t held_ = 0, first_ = 0;
    std::deque<Item> items_;
    std::unordered_map<std::uint64_t, std::vector<std::uint64_t>> inv_;
};

Result<ReadOutcome>
read_stream_into(Builder& b, SharedStreams& shared, SimilarStreams& similar, archive::Index& index,
                 const std::filesystem::path& path, std::string_view name, const config::Profile& profile,
                 bool deterministic, bool reencode, const std::optional<fs::FileStamp>& expected_identity,
                 fs::FileStamp* stamp_out, Progress& pr, const std::stop_token& stop, unsigned threads,
                 Findings* found = nullptr); // what a SearchAhead found in the file

Result<ReadOutcome> copy_stream_reencode(archive::ArchiveReader& reader, std::uint64_t old_stream,
                                         std::uint64_t expected_size, const Digest256& expected_digest,
                                         Builder& b, SharedStreams& shared, SimilarStreams& similar,
                                         archive::Index& index, std::string_view name,
                                         const config::Profile& profile, bool deterministic, Progress& pr,
                                         const std::stop_token& stop, unsigned threads);

// Takes over a file of the old archive that has not changed, when not all of its blocks are kept. The way it
// was taken apart stays. Of the parts that are stored, the chunks in kept blocks stay where they are, and the
// others are read and packed again. `chunk_map` holds the new number of each kept chunk, and `stream_map`
// that of each stream, or the largest number; what is made here is entered. Returns the new stream.
Result<std::uint64_t> copy_parts(archive::ArchiveReader& reader, std::uint64_t old_stream,
                                 const std::vector<std::uint64_t>& chunk_map,
                                 std::vector<std::uint64_t>& stream_map, Builder& b, archive::Index& index,
                                 std::string_view name, const config::Profile& profile, Progress& pr,
                                 const std::stop_token& stop);

bool same_path(const std::filesystem::path& a, const std::filesystem::path& b);

void append_skip_summaries(const std::filesystem::path& output, const Builder& b,
                           std::vector<ItemIssue>& issues);

} // namespace packer::engine::detail
