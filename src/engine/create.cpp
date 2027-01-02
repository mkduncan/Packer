#include "engine/create.hpp"

#include "analysis/identify.hpp"
#include "archive/pipeline.hpp"
#include "archive/writer.hpp"
#include "core/async.hpp"
#include "core/build_info.hpp"
#include "core/oom_inject.hpp"
#include "core/unicode.hpp"
#include "engine/create_internal.hpp"
#include "engine/decompose.hpp"
#include "engine/dedup.hpp"
#include "engine/dictionary.hpp"
#include "engine/policy.hpp"
#include "engine/search_ahead.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "filesystem/os.hpp"
#include "filesystem/scan.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace packer::engine {

namespace {
constexpr std::string_view kProfileMark = "; profile ";
}

std::string writer_text(std::string_view builtin) {
    std::string s = std::string(build_info::product_name) + " " + build_info::version;
    if (!builtin.empty())
        s.append(kProfileMark).append(builtin);
    return s;
}

std::string profile_in_writer(std::string_view writer) {
    const auto at = writer.rfind(kProfileMark);
    if (at == std::string_view::npos)
        return {};
    const std::string_view name = writer.substr(at + kProfileMark.size());
    const auto b = config::find_builtin(name);
    return b && b->name == name ? b->name : std::string{};
}

unsigned effective_threads(const config::Profile& p, unsigned requested) noexcept {
    unsigned n = requested ? requested : p.resources.max_threads;
    if (n == 0)
        n = std::max(1u, std::thread::hardware_concurrency());
    return std::min(n, 256u);
}

namespace {

int compare_path_dfs(std::string_view a, std::string_view b) noexcept {
    std::size_t ia = 0;
    std::size_t ib = 0;
    while (ia < a.size() && ib < b.size()) {
        const std::size_t sa = a.find('/', ia);
        const std::size_t sb = b.find('/', ib);
        const std::string_view ca = sa == std::string_view::npos ? a.substr(ia) : a.substr(ia, sa - ia);
        const std::string_view cb = sb == std::string_view::npos ? b.substr(ib) : b.substr(ib, sb - ib);
        if (const int c = ca.compare(cb); c != 0)
            return c < 0 ? -1 : 1;
        const bool a_has = sa != std::string_view::npos;
        const bool b_has = sb != std::string_view::npos;
        if (!a_has && !b_has)
            return 0;
        if (a_has != b_has)
            return a_has ? 1 : -1;
        ia = sa + 1;
        ib = sb + 1;
    }
    if (ia == a.size() && ib == b.size())
        return 0;
    return ia == a.size() ? -1 : 1;
}

} // namespace

std::vector<std::size_t> order_lane_entries(std::span<const std::string> paths,
                                            std::span<const std::uint64_t> sizes,
                                            std::uint64_t solid_block_bytes) {
    const std::size_t n = paths.size();
    std::vector<std::size_t> order(n);
    for (std::size_t i = 0; i < n; ++i)
        order[i] = i;
    if (n <= 1)
        return order;

    // Peel common leading directory components shared by all paths.
    std::size_t prefix = 0;
    while (true) {
        const std::size_t slash = paths[0].find('/', prefix);
        if (slash == std::string::npos)
            break;
        const std::string_view comp = std::string_view(paths[0]).substr(prefix, slash - prefix + 1);
        bool all_match = true;
        for (std::size_t i = 1; i < n; ++i) {
            if (paths[i].size() <= prefix + comp.size() ||
                std::string_view(paths[i]).substr(prefix, comp.size()) != comp) {
                all_match = false;
                break;
            }
        }
        if (!all_match)
            break;
        prefix += comp.size();
    }

    std::vector<std::string_view> trimmed(n), tops(n), subs(n);
    std::unordered_map<std::string_view, std::pair<std::string_view, bool>> sub_tops;
    sub_tops.reserve(n);
    std::uint64_t total_bytes = 0;
    for (std::size_t i = 0; i < n; ++i) {
        trimmed[i] = std::string_view(paths[i]).substr(prefix);
        const std::size_t slash = trimmed[i].find('/');
        if (slash != std::string_view::npos) {
            tops[i] = trimmed[i].substr(0, slash);
            subs[i] = trimmed[i].substr(slash + 1);
            auto [it, inserted] = sub_tops.emplace(subs[i], std::pair{tops[i], false});
            if (!inserted && it->second.first != tops[i])
                it->second.second = true;
        } else {
            subs[i] = trimmed[i];
        }
        if (i < sizes.size())
            total_bytes += sizes[i];
    }

    std::size_t shared_files = 0;
    std::uint64_t shared_bytes = 0;
    for (std::size_t i = 0; i < n; ++i) {
        if (tops[i].empty())
            continue;
        if (const auto it = sub_tops.find(subs[i]); it != sub_tops.end() && it->second.second) {
            ++shared_files;
            if (i < sizes.size())
                shared_bytes += sizes[i];
        }
    }
    const bool parallel_trees = shared_files >= 2 && (shared_files * 10 >= n ||
                                                      (total_bytes > 0 && shared_bytes * 10 >= total_bytes));
    if (!parallel_trees)
        return order;
    if (solid_block_bytes > 0 &&
        (total_bytes <= solid_block_bytes || (total_bytes - solid_block_bytes) <= solid_block_bytes))
        return order;

    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const int cmp = compare_path_dfs(subs[a], subs[b]);
        if (cmp != 0)
            return cmp < 0;
        return std::tie(paths[a], a) < std::tie(paths[b], b);
    });
    return order;
}

namespace {

std::atomic<bool> g_after_chunk_read_enabled{false};
std::mutex g_after_chunk_read_mutex;
testing::AfterChunkReadHook& after_chunk_read_hook() {
    static testing::AfterChunkReadHook hook;
    return hook;
}

void invoke_after_chunk_read(const std::filesystem::path& path, std::uint64_t offset, std::size_t got,
                             int attempt) {
    if (!g_after_chunk_read_enabled.load(std::memory_order_acquire))
        return;
    testing::AfterChunkReadHook copy;
    {
        std::lock_guard lock(g_after_chunk_read_mutex);
        copy = after_chunk_read_hook();
    }
    if (copy)
        copy(path, offset, got, attempt);
}

using namespace archive;

} // namespace

namespace detail {

BuilderBudgets compute_builder_budgets(const config::Profile& profile, OptimizerConfig& cfg) {
    BuilderBudgets bb;
    bb.capped_budget = effective_memory_budget(profile);
    bb.block_size = profile.solid.enabled ? static_cast<std::size_t>(profile.solid.block_mib) << 20
                                          : (std::size_t{1} << 20);
    bb.budget = bb.capped_budget ? bb.capped_budget
                                 : (profile.resources.max_memory_mib ? profile.resources.max_memory_mib << 20
                                                                     : std::uint64_t{2} << 30);
    bb.temp_limit = profile.resources.max_temp_storage_mib << 20;
    bb.dedup = dedup_settings(profile);
    bb.dedup_budget = bb.dedup.chunked() ? bb.budget / 16 : 0;
    bb.similar_budget = bb.dedup.similarity ? bb.budget / 8 : 0;
    const std::uint64_t block_budget =
        bb.budget > bb.dedup_budget + bb.similar_budget ? bb.budget - bb.dedup_budget - bb.similar_budget : 0;
    if (bb.capped_budget && profile.solid.enabled) {
        auto block_size_fits = [&](std::size_t bs) {
            if (std::uint64_t{bs} * 4 > block_budget)
                return false;
            const std::uint64_t open_b = std::max<std::uint64_t>(bs, block_budget / 4);
            const std::uint64_t cb = block_budget > open_b ? block_budget - open_b : 0;
            const std::uint64_t eff_cb = cfg.max_task_memory ? std::min(cb, cfg.max_task_memory) : cb;
            if (eff_cb == 0)
                return false;
            for (const auto& c : cfg.candidates)
                if (c.method && c.method->block && !c.method->block->fit_memory(c.params, bs, eff_cb))
                    return false;
            return true;
        };
        constexpr std::size_t kMinBlock = std::size_t{1} << 20;
        while (bb.block_size > kMinBlock && !block_size_fits(bb.block_size)) {
            const std::size_t half = (bb.block_size / 2) & ~(kMinBlock - 1);
            bb.block_size = std::max(kMinBlock, half);
        }
    }
    bb.dedup.codec_reach = codec_reach(cfg, bb.block_size);
    bb.dedup.longest_reach = codec_reach(cfg, bb.block_size, true);
    if (profile.solid.enabled && bb.block_size > kSlowDecodeBlockCap) {
        bool any_slow = false;
        for (const auto& c : cfg.candidates)
            if (c.method && is_slow_decode_codec(c.method->info.key, c.params))
                any_slow = true;
        for (const auto& [k, p] : cfg.rule_codecs)
            if (is_slow_decode_codec(k, p))
                any_slow = true;
        if (any_slow)
            cfg.slow_decode_block_cap = kSlowDecodeBlockCap;
    }
    bb.open_budget =
        bb.capped_budget
            ? std::max<std::uint64_t>(bb.block_size, block_budget / 4)
            : std::max<std::uint64_t>(
                  bb.block_size,
                  std::min(block_budget / 3,
                           std::max<std::uint64_t>(std::uint64_t{bb.block_size} * 2, 256ull << 20)));
    bb.inflight_budget = block_budget > bb.open_budget ? block_budget - bb.open_budget : 0;
    if (bb.capped_budget)
        cfg.codec_memory_budget =
            cfg.max_task_memory ? std::min(bb.inflight_budget, cfg.max_task_memory) : bb.inflight_budget;
    return bb;
}

bool repeats_far(ByteSpan block, unsigned threads) {
    constexpr std::size_t kWindow = 32;
    const auto load = [&](std::size_t i) {
        std::uint64_t v = 0;
        std::memcpy(&v, block.data() + i, 8);
        return v;
    };
    // 0 for the windows that are not chosen, and for a byte or a pattern that repeats.
    const auto chosen = [&](std::size_t i) -> std::uint64_t {
        const std::uint64_t a = load(i);
        if ((a * 0x9E3779B97F4A7C15u) >> 56 != 0 || a == load(i + 8))
            return 0;
        std::uint64_t h = a;
        for (const std::size_t k : {8u, 16u, 24u})
            h = (h ^ load(i + k)) * 0xC2B2AE3D27D4EB4Fu + (h >> 29);
        return h;
    };
    const auto windows = [&](std::size_t from, std::size_t to) {
        std::vector<std::uint64_t> out;
        out.reserve((to - from) / 200);
        for (std::size_t i = from; i + kWindow <= to; ++i)
            if (const auto h = chosen(i))
                out.push_back(h);
        std::ranges::sort(out);
        return out;
    };
    const std::size_t half = block.size() / 2;
    std::vector<std::uint64_t> first, second;
    if (threads > 1) {
        auto other = spawn_task([&] { return windows(0, half); });
        second = windows(half, block.size());
        first = other.get();
    } else {
        first = windows(0, half);
        second = windows(half, block.size());
    }
    const std::size_t all = second.size();
    // What comes again within the second half needs no larger block.
    second.erase(std::ranges::unique(second).begin(), second.end());
    const auto seen = static_cast<std::size_t>(
        std::ranges::count_if(second, [&](std::uint64_t h) { return std::ranges::binary_search(first, h); }));
    return all >= 64 && seen * 25 >= all * 4;
}

Builder::Builder(ArchiveWriter& w, const OptimizerConfig& cfg, std::size_t block_size, unsigned threads,
                 std::uint64_t inflight_budget, std::uint64_t open_budget, std::uint64_t temp_limit,
                 const DedupSettings& dedup, std::size_t max_dedup_entries, Progress& pr,
                 std::stop_token stop)
    : w_(w), cfg_(cfg), block_size_(block_size), threads_(std::max(1u, threads)),
      inflight_budget_(inflight_budget), open_budget_(open_budget), temp_limit_(temp_limit), dedup_(dedup),
      max_dedup_entries_(max_dedup_entries), chunker_(dedup.chunking, dedup.sizes), pr_(pr),
      stop_(std::move(stop)), base_chunk_id_(w_.index().chunks.size()), all_chunks_(w_.index().chunks),
      owner_(base_chunk_id_, nullptr), next_block_(w_.index().blocks.size()),
      expected_real_block_(w_.index().blocks.size()) {
    pr_.meter().reset(threads_);
    // Blocks that are there already keep their numbers, for the chunks that are made of them.
    logical_to_real_.reserve(static_cast<std::size_t>(next_block_));
    for (std::uint64_t b = 0; b < next_block_; ++b)
        logical_to_real_.push_back({{0, b}});
}

Builder::~Builder() {
    for (auto& [key, lane] : lanes_) {
        if (lane.dict_state == Lane::DictState::training && lane.training.valid()) {
            lane.training.wait();
            pr_.memory_in_use -= lane.training_bytes;
            lane.dict_state = Lane::DictState::none;
        }
    }
    for (auto& p : inflight_) {
        if (p.result.valid())
            p.result.wait();
        const std::uint64_t rel = p.reserved_bytes;
        inflight_bytes_ -= std::min(inflight_bytes_, rel);
        pr_.memory_in_use -= rel;
    }
    inflight_.clear();
    if (open_bytes_) {
        pr_.memory_in_use -= open_bytes_;
        open_bytes_ = 0;
    }
}

void Builder::begin_stream(const BlockHint& route, analysis::Classification c) {
    close_current();
    auto [it, inserted] = lanes_.try_emplace(route.key());
    if (inserted)
        it->second.hint = route;
    cur_ = &it->second;
    for (const auto v : versions_)
        if (std::find(cur_->versions.begin(), cur_->versions.end(), v) == cur_->versions.end())
            cur_->versions.push_back(v);
    class_ = std::move(c);
    stream_first_ = all_chunks_.size();
    ranges_.clear();
    pending_.clear();
    chunker_.reset();
    run_.reset();
    dedup_entries_ -= file_seen_.size();
    file_seen_.clear();
}

Status Builder::append(ByteSpan data) {
    if (!chunked()) {
        PACKER_TRY_STATUS(append_new(data));
        return {};
    }
    while (!data.empty()) {
        const auto s = chunker_.scan(data);
        const ByteSpan part = data.first(s.consumed);
        data = data.subspan(s.consumed);
        if (s.cut && pending_.empty()) {
            PACKER_TRY_STATUS(emit(part));
            continue;
        }
        pending_.insert(pending_.end(), part.begin(), part.end());
        if (s.cut) {
            PACKER_TRY_STATUS(emit(pending_));
            pending_.clear();
        }
    }
    return {};
}

Result<std::vector<ChunkRange>> Builder::end_stream() {
    if (chunked()) {
        if (!pending_.empty()) {
            PACKER_TRY_STATUS(emit(pending_));
            pending_.clear();
        }
        end_run();
        chunker_.reset();
    }
    close_current();
    PACKER_TRY_STATUS(drain_ready());
    std::vector<ChunkRange> out;
    out.swap(ranges_);
    return out;
}

std::uint32_t Builder::delta_hops(std::uint64_t stream) const {
    std::uint32_t h = 0;
    for (const auto& r : w_.index().streams[static_cast<std::size_t>(stream)].chunks)
        for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
            if (c < base_chunk_id_ || owner_[static_cast<std::size_t>(c)])
                continue;
            const auto it = delta_hops_.find(all_chunks_[static_cast<std::size_t>(c)].block);
            if (it != delta_hops_.end())
                h = std::max(h, it->second);
        }
    return h;
}

Result<std::optional<std::vector<ChunkRange>>> Builder::try_delta(const std::shared_ptr<const Bytes>& data,
                                                                  const BlockHint& route,
                                                                  const analysis::Classification& c,
                                                                  std::uint64_t base_stream,
                                                                  std::shared_ptr<const Bytes> base) {
    ++similar_streams;
    if (codec_sees(base_stream, route, data->size())) {
        ++delta_left_to_codec;
        return std::nullopt;
    }
    if (cfg_.codec_memory_budget != 0)
        PACKER_TRY_STATUS(drain_inflight());
    const DeltaEstimate est =
        delta_estimate(*data, fresh_bytes(*data, route), *base, cfg_, &skipped_candidates);
    const std::uint64_t cost =
        block_overhead({}, data->size(), est.with, data->size(), std::span(&base_stream, 1));
    std::set<const Lane*> open;
    for (const auto& r : w_.index().streams[static_cast<std::size_t>(base_stream)].chunks)
        for (std::uint64_t k = r.first; k < r.first + r.count; ++k)
            if (const Lane* L = owner_[static_cast<std::size_t>(k)])
                open.insert(L);
    const std::uint64_t seal_margin = (!open.empty() && block_size_ > (1u << 20)) ? est.without / 32 : 0;
    if (est.with + cost + seal_margin >= est.without) {
        ++delta_not_paying;
        return std::nullopt;
    }
    delta_estimated_savings += est.without - est.with - cost;
    close_current();
    for (auto& [key, lane] : lanes_)
        if (open.contains(&lane)) {
            PACKER_TRY_STATUS(seal(lane));
            ++delta_early_seals;
        }
    const std::uint64_t id = next_block_++;
    ChunkDesc ch;
    ch.block = id;
    ch.length = data->size();
    ch.digest = Blake3::hash(*data);
    all_chunks_.push_back(ch);
    owner_.push_back(nullptr);
    delta_hops_[id] = delta_hops(base_stream) + 1;
    BlockHint hint = route;
    hint.lane = "delta (" + route.lane + ")";
    hint.formats.clear();
    hint.filters.clear();
    hint.contents.clear();
    hint.add(c, data->size());
    hint.dictionary = BlockHint::Dictionary{base_stream, std::move(base), true};
    ++delta_blocks;
    delta_bytes += data->size();
    PACKER_TRY_STATUS(throttle_for(block_need(hint, data->size())));
    launch(id, data, std::move(hint), true);
    return std::vector<ChunkRange>{{all_chunks_.size() - 1, 1}};
}

Status Builder::finish() {
    close_current();
    finishing_ = true;
    for (auto& [key, lane] : lanes_)
        if (!lane.buf.empty())
            PACKER_TRY_STATUS(seal(lane));
    for (auto& [key, lane] : lanes_) {
        if (lane.dict_state == Lane::DictState::training) {
            auto [r, seconds] = lane.training.get();
            lane.dict_state = Lane::DictState::done;
            pr_.add_stage_time("dictionary training", seconds);
            pr_.memory_in_use -= lane.training_bytes;
            if (!r && r.error().code == ErrorCode::out_of_memory)
                return std::unexpected(r.error());
            dictionary_notes.push_back(std::format("lane {}: dictionary trained ({:.2f} s) but the lane "
                                                   "had no further block",
                                                   lane.hint.lane, seconds));
        }
        if (lane.dict_state == Lane::DictState::testing)
            dictionary_notes.push_back(std::format("lane {}: dictionary not stored: estimated savings {} "
                                                   "bytes over the lane's {} later blocks < its "
                                                   "cost {} bytes (trained on {} bytes in {:.2f} s)",
                                                   lane.hint.lane, lane.dict_gain, lane.dict_tests,
                                                   lane.dict_cost, lane.training_bytes,
                                                   lane.training_seconds));
    }
    while (!inflight_.empty())
        PACKER_TRY_STATUS(write_front());
    for (std::size_t i = base_chunk_id_; i < all_chunks_.size(); ++i) {
        auto& ch = all_chunks_[i];
        if (ch.block >= logical_to_real_.size() ||
            logical_to_real_[static_cast<std::size_t>(ch.block)].empty())
            return make_error(ErrorCode::internal, "missing block mapping for chunk");
        const auto& map = logical_to_real_[static_cast<std::size_t>(ch.block)];
        if (map.size() == 1) {
            ch.block = map[0].second;
            continue;
        }
        auto it = std::upper_bound(map.begin(), map.end(), ch.offset,
                                   [](std::uint64_t off, const auto& entry) { return off < entry.first; });
        if (it == map.begin())
            return make_error(ErrorCode::internal, "chunk offset precedes block slice map");
        --it;
        ch.block = it->second;
        ch.offset -= it->first;
    }
    w_.index().chunks = std::move(all_chunks_);
    return {};
}

bool Builder::codec_sees(std::uint64_t stream, const BlockHint& route, std::uint64_t size) const {
    const auto it = lanes_.find(route.key());
    if (it == lanes_.end() || !dedup_.longest_reach || !codec_lane(route))
        return false;
    const Lane& L = it->second;
    if (L.buf.size() + size > std::max(L.grown, route.block_size(block_size_)))
        return false;
    std::uint64_t first = std::numeric_limits<std::uint64_t>::max();
    for (const auto& r : w_.index().streams[static_cast<std::size_t>(stream)].chunks)
        for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
            if (owner_[static_cast<std::size_t>(c)] != &L)
                return false;
            first = std::min(first, all_chunks_[static_cast<std::size_t>(c)].offset);
        }
    return first <= L.buf.size() && L.buf.size() + size - first <= dedup_.longest_reach;
}

Bytes Builder::fresh_bytes(ByteSpan data, const BlockHint& route) const {
    if (!chunked())
        return Bytes(data.begin(), data.end());
    const ChunkMap* m = &seen_;
    if (dedup_.scope == DedupScope::group) {
        const auto it = lanes_.find(route.key());
        m = it == lanes_.end() ? nullptr : &it->second.seen;
    }
    Bytes out;
    std::size_t at = 0;
    for (const auto end : chunk_boundaries(data, dedup_.chunking, dedup_.sizes)) {
        const ByteSpan c = data.subspan(at, end - at);
        if (!m || !m->contains(Blake3::hash(c)))
            out.insert(out.end(), c.begin(), c.end());
        at = end;
    }
    return out;
}

Builder::ChunkMap& Builder::scope_map() {
    switch (dedup_.scope) {
    case DedupScope::group:
        return cur_->seen;
    case DedupScope::file:
        return file_seen_;
    case DedupScope::archive:
        break;
    }
    return seen_;
}

Status Builder::emit(ByteSpan chunk) {
    const Digest256 d = Blake3::hash(chunk);
    ChunkMap& m = scope_map();
    const auto it = m.find(d);
    const bool own_block = it != m.end() && cur_->hint.max_block != 0 && it->second.chunk >= stream_first_ &&
                           owner_[static_cast<std::size_t>(it->second.chunk)] != cur_;
    const Where* earlier =
        it != m.end() && !own_block && !codec_reaches(it->second, chunk) ? &it->second : nullptr;
    if (it == m.end())
        if (const auto old = old_pieces_.find(d); old != old_pieces_.end()) {
            earlier = &old->second;
            referred_.insert(d);
        }
    if (earlier) {
        extend_run(*earlier, chunk);
        ++duplicate_chunks;
        duplicate_chunk_bytes += chunk.size();
        pr_.update_stats([&](LiveStats& st) {
            ++st.duplicate_chunks;
            st.duplicate_bytes += chunk.size();
        });
        return {};
    }
    end_run();
    PACKER_TRY_ASSIGN(const std::optional<Where> at, append_new(chunk));
    if (own_block && at)
        it->second = *at;
    if (!at || it != m.end())
        return {};
    if (dedup_entries_ < max_dedup_entries_) {
        m.emplace(d, *at);
        ++dedup_entries_;
    } else {
        dedup_index_full = true;
    }
    return {};
}

bool Builder::codec_reaches(const Where& w, ByteSpan chunk) const {
    if (owner_[static_cast<std::size_t>(w.chunk)] != cur_)
        return false;
    const std::uint64_t from = all_chunks_[static_cast<std::size_t>(w.chunk)].offset + w.delta;
    return engine::codec_reaches(dedup_, cur_->buf.size() - from, codec_lane(cur_->hint), chunk);
}

void Builder::extend_run(const Where& w, ByteSpan chunk) {
    if (run_ && run_->where.chunk == w.chunk && run_->where.delta + run_->where.length == w.delta) {
        run_->where.length += w.length;
        run_->hash.update(chunk);
        return;
    }
    end_run();
    close_current();
    run_.emplace(w);
    run_->hash.update(chunk);
}

void Builder::end_run() {
    if (!run_)
        return;
    const Where w = run_->where;
    const ChunkDesc p = all_chunks_[static_cast<std::size_t>(w.chunk)];
    if (w.delta == 0 && w.length == p.length) {
        add_ref(w.chunk);
    } else {
        ChunkDesc r;
        r.block = p.block;
        r.offset = p.offset + w.delta;
        r.length = w.length;
        r.digest = run_->hash.finalize();
        Lane* owner = owner_[static_cast<std::size_t>(w.chunk)];
        const std::uint64_t id = all_chunks_.size();
        all_chunks_.push_back(r);
        owner_.push_back(owner);
        if (owner)
            owner->chunk_ids.push_back(id);
        add_ref(id);
    }
    run_.reset();
}

void Builder::add_ref(std::uint64_t id) {
    if (!ranges_.empty() && ranges_.back().first + ranges_.back().count == id)
        ++ranges_.back().count;
    else
        ranges_.push_back({id, 1});
}

Result<std::optional<Builder::Where>> Builder::append_new(ByteSpan data) {
    if (!inflight_.empty())
        PACKER_TRY_STATUS(drain_ready());
    std::optional<Where> at;
    bool first = true;
    while (!data.empty()) {
        Lane& L = *cur_;
        const std::uint64_t id = L.open ? *L.open : open_chunk(L);
        ChunkDesc& c = all_chunks_[static_cast<std::size_t>(id)];
        const auto block_size = static_cast<std::size_t>(L.grown ? L.grown : L.hint.block_size(block_size_));
        std::size_t take = std::min(block_size - L.buf.size(), data.size());
        if (cfg_.slow_decode_block_cap != 0 && cfg_.slow_decode_block_cap < block_size) {
            const std::size_t cap = static_cast<std::size_t>(cfg_.slow_decode_block_cap);
            const std::size_t rem = cap - (L.buf.size() % cap);
            take = std::min(take, rem);
        }
        if (first && take == data.size())
            at = Where{id, c.length, take};
        first = false;
        L.buf.insert(L.buf.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(take));
        c.length += take;
        L.hint.add(class_, take);
        open_bytes_ += take;
        pr_.memory_in_use += take;
        data = data.subspan(take);
        if (L.buf.size() == block_size && may_grow(L)) {
            L.grown = std::uint64_t{block_size} * 2;
            L.buf.reserve(static_cast<std::size_t>(L.grown));
        } else if (L.buf.size() == block_size) {
            PACKER_TRY_STATUS(seal(L));
        } else {
            if (cfg_.slow_decode_block_cap != 0 && cfg_.slow_decode_block_cap < block_size &&
                (L.buf.size() % static_cast<std::size_t>(cfg_.slow_decode_block_cap)) == 0)
                close_chunk(L);
            if (open_bytes_ > open_budget_)
                PACKER_TRY_STATUS(seal(fullest()));
        }
    }
    return at;
}

std::uint64_t Builder::open_chunk(Lane& L) {
    const std::uint64_t id = all_chunks_.size();
    ChunkDesc c;
    c.offset = L.buf.size();
    all_chunks_.push_back(c);
    owner_.push_back(&L);
    L.chunk_ids.push_back(id);
    L.open = id;
    add_ref(id);
    return id;
}

void Builder::close_chunk(Lane& L) {
    if (!L.open)
        return;
    ChunkDesc& c = all_chunks_[static_cast<std::size_t>(*L.open)];
    c.digest = Blake3::hash(
        ByteSpan(L.buf).subspan(static_cast<std::size_t>(c.offset), static_cast<std::size_t>(c.length)));
    const auto old = old_chunks_.find(c.digest);
    if (const auto& block = old != old_chunks_.end() ? old->second : last_version_)
        L.hint.origins.push_back({c.offset, c.length, block});
    L.open.reset();
}

void Builder::close_current() {
    if (cur_)
        close_chunk(*cur_);
}

std::size_t Builder::add_old_version(OldVersion v) {
    if (v.referred && chunked() && dedup_.scope != DedupScope::file)
        for (const auto& p : v.pieces)
            old_pieces_.try_emplace(p.digest, Where{p.chunk, p.offset, p.length});
    old_versions_.push_back(std::move(v));
    return old_versions_.size() - 1;
}

// The pieces of these versions that nothing new refers to, as a stream over the kept blocks that hold them.
std::optional<BlockHint::Dictionary> Builder::old_dictionary(const std::vector<std::size_t>& versions) {
    struct Part {
        std::uint64_t chunk, offset;
        Bytes content;
    };
    std::vector<Part> parts;
    DigestSet taken;
    std::uint64_t total = 0;
    for (const auto v : versions)
        for (const auto& p : old_versions_[v].pieces) {
            if (p.content.empty() || total + p.length > kMaxVersionDictionary ||
                referred_.contains(p.digest) || !taken.insert(p.digest).second)
                continue;
            total += p.length;
            if (parts.empty() || parts.back().chunk != p.chunk ||
                parts.back().offset + parts.back().content.size() != p.offset)
                parts.push_back({p.chunk, p.offset, {}});
            parts.back().content.insert(parts.back().content.end(), p.content.begin(), p.content.end());
        }
    if (parts.empty())
        return std::nullopt;
    StreamDesc s;
    s.size = total;
    auto content = std::make_shared<Bytes>();
    content->reserve(static_cast<std::size_t>(total));
    for (const auto& p : parts) {
        ChunkDesc c = all_chunks_[static_cast<std::size_t>(p.chunk)];
        std::uint64_t id = p.chunk;
        if (p.offset != 0 || p.content.size() != c.length) {
            id = all_chunks_.size();
            c.offset += p.offset;
            c.length = p.content.size();
            c.digest = Blake3::hash(p.content);
            all_chunks_.push_back(c);
            owner_.push_back(nullptr);
        }
        s.chunks.push_back({id, 1});
        content->insert(content->end(), p.content.begin(), p.content.end());
    }
    auto& streams = w_.index().streams;
    streams.push_back(std::move(s));
    return BlockHint::Dictionary{streams.size() - 1, std::move(content), true};
}

Builder::Lane& Builder::fullest() {
    Lane* best = nullptr;
    for (auto& [key, lane] : lanes_)
        if (!best || lane.buf.size() > best->buf.size())
            best = &lane;
    return *best;
}

Status Builder::start_training(Lane& L) {
    if (cfg_.codec_memory_budget != 0)
        PACKER_TRY_STATUS(drain_inflight());
    std::vector<std::uint64_t> cuts{0, L.buf.size()};
    for (const auto c : L.chunk_ids)
        cuts.push_back(all_chunks_[static_cast<std::size_t>(c)].offset);
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    std::vector<std::pair<std::size_t, std::size_t>> pieces;
    for (std::size_t i = 0; i + 1 < cuts.size(); ++i)
        for (std::uint64_t o = cuts[i]; o < cuts[i + 1]; o += 128u << 10)
            pieces.emplace_back(static_cast<std::size_t>(o), static_cast<std::size_t>(std::min<std::uint64_t>(
                                                                 128u << 10, cuts[i + 1] - o)));
    const std::uint64_t budget = training_budget(cfg_.dictionary_size);
    const std::size_t stride =
        std::max<std::size_t>(1, static_cast<std::size_t>((L.buf.size() + budget - 1) / budget));
    auto data = std::make_shared<Bytes>();
    auto sizes = std::make_shared<std::vector<std::size_t>>();
    for (std::size_t i = 0; i < pieces.size() && data->size() < budget; i += stride) {
        const auto [off, len] = pieces[i];
        data->insert(data->end(), L.buf.begin() + static_cast<std::ptrdiff_t>(off),
                     L.buf.begin() + static_cast<std::ptrdiff_t>(off + len));
        sizes->push_back(len);
    }
    L.training_bytes = data->size();
    pr_.memory_in_use += L.training_bytes;
    if (cfg_.codec_memory_budget != 0) {
        const auto t0 = std::chrono::steady_clock::now();
        auto r = train_dictionary(*data, *sizes, cfg_.dictionary_size, cfg_.dictionary_effort,
                                  analysis::holds_text(L.hint.lane));
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        L.training_seconds = seconds;
        pr_.add_stage_time("dictionary training", seconds);
        pr_.memory_in_use -= L.training_bytes;
        ++dictionaries_trained;
        L.dict_state = Lane::DictState::done;
        if (!r && r.error().code == ErrorCode::out_of_memory)
            return std::unexpected(r.error());
        if (!r || r->empty()) {
            dictionary_notes.push_back(std::format("lane {}: no dictionary ({}; {:.2f} s)", L.hint.lane,
                                                   r ? std::string("empty") : r.error().message, seconds));
            return {};
        }
        L.dict = std::make_shared<const Bytes>(std::move(*r));
        L.dict_cost = dictionary_cost(*L.dict, cfg_, L.hint, &skipped_candidates);
        L.dict_state = Lane::DictState::testing;
        return {};
    }
    L.training = spawn_task([data, sizes, size = cfg_.dictionary_size, effort = cfg_.dictionary_effort,
                             text = analysis::holds_text(L.hint.lane)] {
        const auto t0 = std::chrono::steady_clock::now();
        auto r = train_dictionary(*data, *sizes, size, effort, text);
        return std::pair{std::move(r),
                         std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()};
    });
    L.dict_state = Lane::DictState::training;
    ++dictionaries_trained;
    return {};
}

Status Builder::dictionary_step(Lane& L) {
    const std::uint64_t n = L.sealed++;
    using S = Lane::DictState;
    if (L.dict_state == S::none) {
        if (n == 0 && !finishing_ && dictionary_lane(cfg_, L.hint))
            PACKER_TRY_STATUS(start_training(L));
        return {};
    }
    if (L.dict_state == S::training) {
        auto [r, seconds] = L.training.get();
        L.dict_state = S::done;
        L.training_seconds = seconds;
        pr_.add_stage_time("dictionary training", seconds);
        pr_.memory_in_use -= L.training_bytes;
        if (!r && r.error().code == ErrorCode::out_of_memory)
            return std::unexpected(r.error());
        if (!r || r->empty()) {
            dictionary_notes.push_back(std::format("lane {}: no dictionary ({}; {:.2f} s)", L.hint.lane,
                                                   r ? std::string("empty") : r.error().message, seconds));
            return {};
        }
        L.dict = std::make_shared<const Bytes>(std::move(*r));
        if (cfg_.codec_memory_budget != 0)
            PACKER_TRY_STATUS(drain_inflight());
        L.dict_cost = dictionary_cost(*L.dict, cfg_, L.hint, &skipped_candidates);
        L.dict_state = S::testing;
    }
    if (L.dict_state != S::testing)
        return {};
    if (cfg_.codec_memory_budget != 0)
        PACKER_TRY_STATUS(drain_inflight());
    L.dict_gain += dictionary_gain(L.buf, *L.dict, cfg_, L.hint, &skipped_candidates);
    ++L.dict_tests;
    if (L.dict_gain >= L.dict_cost) {
        dictionary_notes.push_back(std::format(
            "lane {}: {}-byte dictionary (trained on {} bytes in {:.2f} s) stored after {} test block{}: "
            "estimated savings {} bytes >= its cost {} bytes",
            L.hint.lane, L.dict->size(), L.training_bytes, L.training_seconds, L.dict_tests,
            L.dict_tests == 1 ? "" : "s", L.dict_gain, L.dict_cost));
        L.dict_state = S::done;
        return seal_dictionary(L);
    }
    if (L.dict_tests >= kMaxDictionaryTests) {
        dictionary_notes.push_back(std::format("lane {}: dictionary not stored: estimated savings {} "
                                               "bytes over {} blocks < its cost {} bytes "
                                               "(trained on {} bytes in {:.2f} s)",
                                               L.hint.lane, L.dict_gain, L.dict_tests, L.dict_cost,
                                               L.training_bytes, L.training_seconds));
        L.dict_state = S::done;
        L.dict.reset();
    }
    return {};
}

Status Builder::seal_dictionary(Lane& L) {
    const std::uint64_t id = next_block_++;
    std::shared_ptr<const Bytes> raw = L.dict;
    ChunkDesc c;
    c.block = id;
    c.length = raw->size();
    c.digest = Blake3::hash(*raw);
    all_chunks_.push_back(c);
    owner_.push_back(nullptr);
    StreamDesc s;
    s.size = raw->size();
    s.chunks = {{all_chunks_.size() - 1, 1}};
    auto& streams = w_.index().streams;
    streams.push_back(std::move(s));
    L.hint.dictionary = BlockHint::Dictionary{streams.size() - 1, raw};
    ++dictionaries;
    dictionary_bytes += raw->size();
    BlockHint hint;
    hint.lane = "dictionary (" + L.hint.lane + ")";
    hint.formats["dictionary"] = raw->size();
    PACKER_TRY_STATUS(throttle_for(block_need(hint, raw->size())));
    launch(id, std::move(raw), std::move(hint));
    return {};
}

// Whether a full block becomes twice as large: its content repeats over a
// distance that the next block would cut, a codec sees that, and the limits of
// the profile hold for a block of that size (D-0116).
bool Builder::may_grow(const Lane& L) const {
    constexpr std::uint64_t kSmallest = 32ull << 20, kLargest = 128ull << 20;
    const std::uint64_t size = std::uint64_t{L.buf.size()} * 2;
    if (cfg_.depth == 0 || block_size_ < kSmallest || size > kLargest || size > open_budget_ ||
        L.hint.max_block || !codec_lane(L.hint) ||
        (cfg_.max_decode_memory && size * 2 > cfg_.max_decode_memory) ||
        (cfg_.codec_memory_budget && block_need(L.hint, size) > cfg_.codec_memory_budget))
        return false;
    return repeats_far(L.buf, threads_);
}

Status Builder::seal(Lane& L) {
    close_chunk(L);
    PACKER_TRY_STATUS(dictionary_step(L));
    const std::uint64_t id = next_block_++;
    for (const auto c : L.chunk_ids) {
        all_chunks_[static_cast<std::size_t>(c)].block = id;
        owner_[static_cast<std::size_t>(c)] = nullptr;
    }
    L.chunk_ids.clear();
    auto raw = std::make_shared<Bytes>(std::move(L.buf));
    L.buf = Bytes();
    BlockHint hint = L.hint;
    hint.grown = L.grown && raw->size() > hint.block_size(block_size_) ? raw->size() : 0;
    L.grown = 0;
    // A large block is hardly made of small changes, and a dictionary would keep it from being cut.
    if (!hint.dictionary && raw->size() <= 2 * kMaxVersionDictionary)
        hint.dictionary = old_dictionary(L.versions);
    L.versions = &L == cur_ ? versions_ : std::vector<std::size_t>{};
    hint.allow_split = (cfg_.slow_decode_block_cap != 0 && !hint.dictionary);
    L.hint.formats.clear();
    L.hint.filters.clear();
    L.hint.contents.clear();
    L.hint.origins.clear();
    open_bytes_ -= raw->size();
    pr_.memory_in_use -= raw->size();
    PACKER_TRY_STATUS(throttle_for(block_need(hint, raw->size())));
    launch(id, std::move(raw), std::move(hint));
    return {};
}

std::uint64_t Builder::block_need(const BlockHint& hint, std::uint64_t raw_bytes) const {
    return std::max(raw_bytes * 3, estimate_block_encode_memory(cfg_, hint, raw_bytes));
}

Status Builder::drain_ready() {
    while (!inflight_.empty() && inflight_.front().result.ready())
        PACKER_TRY_STATUS(write_front());
    return {};
}

Status Builder::drain_inflight() {
    while (!inflight_.empty())
        PACKER_TRY_STATUS(write_front());
    return {};
}

Status Builder::throttle_for(std::uint64_t need) {
    PACKER_TRY_STATUS(drain_ready());
    while (!inflight_.empty() && (inflight_.size() >= threads_ || inflight_bytes_ + need > inflight_budget_))
        PACKER_TRY_STATUS(write_front());
    return {};
}

void Builder::launch(std::uint64_t id, std::shared_ptr<const Bytes> raw, BlockHint hint, bool delta) {
    const std::uint64_t raw_bytes = raw->size();
    const std::uint64_t per_contender = block_need(hint, raw_bytes);
    const std::size_t active = inflight_.size() + 1;
    const std::uint64_t rem_mem = inflight_budget_ > inflight_bytes_ + per_contender
                                      ? inflight_budget_ - (inflight_bytes_ + per_contender)
                                      : 0;
    const std::uint64_t per_extra = std::max<std::uint64_t>(per_contender, 64ull << 20);
    const unsigned mem_threads =
        1u + static_cast<unsigned>(std::min<std::uint64_t>(threads_ - 1, rem_mem / per_extra));
    const unsigned max_intra = finishing_ ? threads_ : std::max<unsigned>(1u, cfg_.max_full);
    const unsigned block_threads =
        std::min({std::max(1u, threads_ / static_cast<unsigned>(active)), mem_threads, max_intra});
    const std::uint64_t reserved =
        per_contender + (block_threads > 1 ? static_cast<std::uint64_t>(block_threads - 1) * per_extra : 0);
    const std::uint64_t task_budget = inflight_budget_ ? std::min(reserved, inflight_budget_) : reserved;
    inflight_bytes_ += reserved;
    pr_.memory_in_use += reserved;
    Pending p;
    p.id = id;
    p.raw_size = raw_bytes;
    p.reserved_bytes = reserved;
    p.delta = delta;
    p.formats = hint.formats;
    hint.meter = &pr_.meter();
    hint.task = hint.meter->add(raw_bytes);
    // What is still to be read, and what lies in the open blocks.
    const std::uint64_t total = pr_.total_bytes.load();
    hint.meter->set_waiting(total - std::min(total, pr_.done_bytes.load()) + open_bytes_);
    // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
    p.result = spawn_task([raw = std::move(raw), hint = std::move(hint), &cfg = cfg_, stop = stop_, &pr = pr_,
                           block_threads, task_budget]() mutable {
        const auto t0 = std::chrono::steady_clock::now();
        auto r = optimize_block(*raw, hint, cfg, stop, block_threads, task_budget);
        raw.reset();
        hint.meter->finish(hint.task);
        pr.add_stage_time("optimize and encode", seconds_since(t0));
        return r;
    });
    inflight_.push_back(std::move(p));
    pr_.update_stats([](LiveStats& st) { ++st.blocks_queued; });
}

Status Builder::write_front() {
    Pending p = std::move(inflight_.front());
    inflight_.pop_front();
    const auto t0 = std::chrono::steady_clock::now();
    auto r = p.result.get();
    const double waited = seconds_since(t0);
    pr_.add_stage_time("wait for encoders", waited);
    blocked_seconds += waited;
    const std::uint64_t released = p.reserved_bytes;
    inflight_bytes_ -= std::min(inflight_bytes_, released);
    pr_.memory_in_use -= released;
    if (!r)
        return std::unexpected(r.error());
    const auto t1 = std::chrono::steady_clock::now();
    const std::uint64_t before = w_.position();
    PACKER_TRY_ASSIGN(const std::uint64_t first_id, w_.add_block(r->block, r->dependencies));
    std::vector<std::pair<std::uint64_t, std::uint64_t>> map_entries;
    map_entries.reserve(1 + r->extra_blocks.size());
    map_entries.emplace_back(0, first_id);
    std::uint64_t slice_off = r->block.raw_size;
    for (const auto& eb : r->extra_blocks) {
        PACKER_TRY_ASSIGN(const std::uint64_t sid, w_.add_block(eb, {}));
        map_entries.emplace_back(slice_off, sid);
        slice_off += eb.raw_size;
    }
    const double wrote = seconds_since(t1);
    pr_.add_stage_time("write blocks", wrote);
    blocked_seconds += wrote;
    if (first_id != expected_real_block_)
        return make_error(ErrorCode::internal, "block written out of order");
    expected_real_block_ += 1 + r->extra_blocks.size();
    if (p.id >= logical_to_real_.size())
        logical_to_real_.resize(static_cast<std::size_t>(p.id) + 1);
    logical_to_real_[static_cast<std::size_t>(p.id)] = std::move(map_entries);
    auto is_store_block = [](const EncodedBlock& eb) {
        return eb.stages.size() == 1 && eb.stages[0].method.id == 0;
    };
    record_block(p, describe_stages(r->block.stages), r->decision.candidates.size(), w_.position() - before,
                 r->extra_blocks);
    blocks += 1 + r->extra_blocks.size();
    if (!r->dependencies.empty())
        ++(p.delta ? delta_reading_base : dictionary_blocks);
    if (r->extra_blocks.empty()) {
        if (r->stored_raw)
            ++stored_blocks;
    } else {
        if (is_store_block(r->block))
            ++stored_blocks;
        for (const auto& eb : r->extra_blocks)
            if (is_store_block(eb))
                ++stored_blocks;
    }
    if (!r->fallback_note.empty())
        notes.push_back(std::format("block {}: {}", first_id, r->fallback_note));
    for (auto& s : r->skipped_candidates) {
        s.block = first_id;
        skipped_candidates.push_back(std::move(s));
    }
    ++methods[describe_stages(r->block.stages)];
    for (const auto& eb : r->extra_blocks)
        ++methods[describe_stages(eb.stages)];
    r->decision.block = first_id;
    decisions.push_back(std::move(r->decision));
    pr_.output_bytes = w_.position();
    pr_.temp_bytes = w_.position();
    if (temp_limit_ && w_.position() > temp_limit_)
        return make_error(ErrorCode::limit_exceeded,
                          std::format("the archive's temporary file reached the {} MiB storage limit "
                                      "(resources.max_temp_storage_mib); no archive was written",
                                      temp_limit_ >> 20));
    return {};
}

void Builder::record_block(const Pending& p, const std::string& method, std::size_t candidates,
                           std::uint64_t stored, const std::vector<EncodedBlock>& extra) {
    pr_.update_stats([&](LiveStats& st) {
        st.blocks_done += 1 + extra.size();
        ++st.methods[method];
        for (const auto& eb : extra)
            ++st.methods[describe_stages(eb.stages)];
        st.candidates += candidates;
        std::uint64_t total = 0;
        for (const auto& [f, n] : p.formats)
            total += n;
        if (total == 0) {
            auto& sv = st.formats["unidentified"];
            sv.in += p.raw_size;
            sv.out += stored;
            return;
        }
        std::uint64_t given = 0, seen = 0;
        for (const auto& [f, n] : p.formats) {
            seen += n;
            const auto upto =
                static_cast<std::uint64_t>(static_cast<long double>(stored) * static_cast<long double>(seen) /
                                           static_cast<long double>(total));
            auto& sv = st.formats[f];
            sv.in += n;
            sv.out += upto - given;
            given = upto;
        }
    });
}

std::optional<std::uint64_t> SharedStreams::find(const Digest256& d, std::uint64_t size,
                                                 std::string_view lane) {
    if (!on_)
        return std::nullopt;
    const auto it = map_.find(key(d, size, lane));
    if (it == map_.end())
        return std::nullopt;
    ++shared;
    shared_bytes += size;
    pr_.update_stats([&](LiveStats& st) {
        ++st.duplicate_streams;
        st.duplicate_bytes += size;
    });
    return it->second;
}

void SharedStreams::add(const Digest256& d, std::uint64_t size, std::string_view lane, std::uint64_t stream) {
    if (!on_)
        return;
    map_.try_emplace(key(d, size, lane), stream);
    sizes_.insert(size);
}

void SharedStreams::forget(std::uint64_t stream) {
    std::erase_if(map_, [&](const auto& kv) { return kv.second == stream; });
}

void SimilarStreams::add(Sketch s, std::uint64_t stream, std::shared_ptr<const Bytes> content,
                         std::string_view lane) {
    const std::uint64_t id = first_ + items_.size();
    for (const auto f : s)
        inv_[f].push_back(id);
    held_ += content->size();
    pr_.memory_in_use += content->size();
    items_.push_back({std::move(s), stream, std::move(content), std::string(lane)});
    while (held_ > budget_) {
        drop(items_.front(), first_++);
        items_.pop_front();
        ++dropped;
    }
}

void SimilarStreams::forget(std::uint64_t stream) {
    if (items_.empty() || items_.back().stream != stream)
        return;
    drop(items_.back(), first_ + items_.size() - 1);
    items_.pop_back();
}

void SimilarStreams::drop(const Item& it, std::uint64_t id) {
    for (const auto f : it.sketch) {
        auto& v = inv_[f];
        std::erase(v, id);
        if (v.empty())
            inv_.erase(f);
    }
    held_ -= it.content->size();
    pr_.memory_in_use -= it.content->size();
}

// Appends `bytes` as one stored stream in the lane its classification and
// name route it to; returns the stream id.
Result<std::uint64_t> put_stream(Builder& b, Index& index, ByteSpan bytes, const analysis::Classification& c,
                                 std::string_view name, const config::Profile& profile) {
    b.begin_stream(route_for(profile, c, name), c);
    PACKER_TRY_STATUS(b.append(bytes));
    PACKER_TRY_ASSIGN(std::vector<ChunkRange> ranges, b.end_stream());
    StreamDesc s;
    s.size = bytes.size();
    s.chunks = std::move(ranges);
    index.streams.push_back(std::move(s));
    return index.streams.size() - 1;
}

// Stores decomposed streams in the archive being written; identical parts
// share one stream (or derived stream).
class BuilderSink final : public DecompositionSink {
public:
    BuilderSink(Builder& b, SharedStreams& shared, Index& index, const config::Profile& profile,
                std::string_view name)
        : b_(b), shared_(shared), index_(index), profile_(profile), name_(name) {}

    Result<std::uint64_t> store(const Bytes& data, const analysis::Classification& c) override {
        return put_stream(b_, index_, data, c, name_, profile_);
    }

    bool shares_parts() const override { return shared_.active(); }
    std::optional<std::uint64_t> find(const Digest256& d, std::uint64_t size,
                                      const analysis::Classification& c) override {
        return shared_.find(d, size, route_for(profile_, c, name_).lane);
    }
    void remember(const Digest256& d, std::uint64_t size, const analysis::Classification& c,
                  std::uint64_t id) override {
        shared_.add(d, size, route_for(profile_, c, name_).lane, id);
    }

    Result<std::uint64_t> derive(const StreamTransform& tf, Bytes params, std::vector<std::uint64_t> inputs,
                                 std::uint64_t size, const Digest256& digest) override {
        StreamDesc d;
        d.kind = StreamKind::derived;
        d.size = size;
        d.method = {tf.info().id, tf.info().version};
        d.params = std::move(params);
        d.inputs = std::move(inputs);
        d.digest = digest;
        index_.streams.push_back(std::move(d));
        return index_.streams.size() - 1;
    }

private:
    Builder& b_;
    SharedStreams& shared_;
    Index& index_;
    const config::Profile& profile_;
    std::string_view name_;
};

// Reads one data stream (file content or alternate stream) into the builder
// with change detection: size, timestamps, and identity are compared before
// and after reading; a changed file is re-read (at most twice). The stream
// is classified from its first bytes to choose its lane, or, when a stream
// transform applies to it, read whole and stored through the transform. A
// stream identical to an earlier one shares it (whole-file deduplication):
// without chunk deduplication a stream as large as an earlier one is hashed
// before anything is stored, and a transform is not run for a duplicate.
Result<ReadOutcome> read_stream_into(Builder& b, SharedStreams& shared, SimilarStreams& similar, Index& index,
                                     const std::filesystem::path& path, std::string_view name,
                                     const config::Profile& profile, bool deterministic, bool reencode,
                                     const std::optional<fs::FileStamp>& expected_identity,
                                     fs::FileStamp* stamp_out, Progress& pr, const std::stop_token& stop,
                                     unsigned threads, Findings* found) {
    for (int attempt = 0; attempt < 3; ++attempt) {
        const auto item_start = std::chrono::steady_clock::now();
        const auto item_paused0 = pr.paused_duration();
        PACKER_TRY_ASSIGN(fs::InputFile f,
                          expected_identity ? fs::InputFile::open_source(path) : fs::InputFile::open(path));
        PACKER_TRY_ASSIGN(const fs::FileStamp before, f.stamp());
        if (expected_identity && !before.same_identity(*expected_identity))
            return make_error(ErrorCode::changed_during_read,
                              "source file identity changed since scanning (replaced with another file or "
                              "link)");
        if (stamp_out)
            *stamp_out = before;
        auto stamp_unchanged = [&]() -> Result<bool> {
            PACKER_TRY_ASSIGN(const fs::FileStamp cur, f.stamp());
            return cur.same_identity(before) && cur.size == before.size && cur.mtime_ns == before.mtime_ns &&
                   cur.change_ns == before.change_ns;
        };
        // A byte beyond the recorded size means the file grew.
        auto unchanged = [&]() -> Result<bool> {
            PACKER_TRY_ASSIGN(const bool ok, stamp_unchanged());
            if (!ok)
                return false;
            std::uint8_t extra = 0;
            auto more = f.read_at(before.size, MutableByteSpan(&extra, 1));
            return !(more && *more != 0);
        };
        if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::create_buffer, "read_buffer",
                                                 before.size))
            throw std::bad_alloc();
        Bytes buf(std::min<std::uint64_t>(before.size, 4u << 20));
        // A file as large as an earlier stream is hashed first, so a duplicate
        // adds no bytes to the blocks (chunks it repeats may be left to the
        // codec, which would store them again).
        if (before.size > 0 && shared.size_seen(before.size)) {
            Blake3 pre;
            analysis::Classification pre_cls;
            std::uint64_t off = 0;
            while (off < before.size) {
                pr.pause_point(stop);
                if (stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
                const std::size_t want =
                    static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), before.size - off));
                PACKER_TRY_ASSIGN(const std::size_t got, f.read_at(off, MutableByteSpan(buf).first(want)));
                if (got == 0)
                    break; // file shrank while reading
                const ByteSpan part = ByteSpan(buf).first(got);
                if (off == 0)
                    pre_cls = analysis::classify(part, before.size, name);
                pre.update(part);
                off += got;
                if (off < before.size) {
                    PACKER_TRY_ASSIGN(const bool ok, stamp_unchanged());
                    if (!ok)
                        break;
                }
            }
            PACKER_TRY_ASSIGN(const bool same, unchanged());
            if (off != before.size || !same)
                continue;
            const Digest256 digest = pre.finalize();
            if (const auto id = shared.find(digest, before.size, route_for(profile, pre_cls, name).lane)) {
                pr.done_bytes += before.size;
                return ReadOutcome{*id, before.size, digest, false};
            }
        }
        bool begun = false;
        analysis::Classification cls;
        BlockHint route;
        const StreamTransform* tf = nullptr;
        bool sim = false; // looked up among similar streams (D-0036)
        Bytes whole;      // the stream, when a transform or the similarity lookup will see it
        auto begin = [&](ByteSpan head) {
            cls = analysis::classify(head, before.size, name);
            route = route_for(profile, cls, name);
            tf = stream_transform_for(profile, cls, name, before.size);
            sim = !tf && similar.eligible(before.size) && b.delta_lane(route);
            if (tf || sim)
                whole.reserve(static_cast<std::size_t>(before.size));
            else
                b.begin_stream(route, cls);
            begun = true;
        };
        Blake3 h;
        std::uint64_t off = 0;
        bool changed = false;
        while (off < before.size) {
            pr.pause_point(stop);
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const std::size_t want =
                static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), before.size - off));
            PACKER_TRY_ASSIGN(const std::size_t got, f.read_at(off, MutableByteSpan(buf).first(want)));
            if (got == 0) {
                changed = true; // file shrank while reading
                break;
            }
            const ByteSpan part = ByteSpan(buf).first(got);
            invoke_after_chunk_read(path, off, got, attempt);
            if (off + got < before.size) {
                PACKER_TRY_ASSIGN(const bool ok, stamp_unchanged());
                if (!ok) {
                    changed = true;
                    break;
                }
            }
            if (!begun)
                begin(part);
            h.update(part);
            if (tf || sim)
                whole.insert(whole.end(), part.begin(), part.end());
            else
                PACKER_TRY_STATUS(b.append(part));
            off += got;
            pr.done_bytes += got;
        }
        if (!begun && !changed)
            begin({});
        std::vector<ChunkRange> ranges;
        if (begun && !tf && !sim) {
            PACKER_TRY_ASSIGN(ranges, b.end_stream());
        }
        PACKER_TRY_ASSIGN(const bool same, unchanged());
        if (changed || !same) {
            pr.done_bytes -= std::min<std::uint64_t>(pr.done_bytes, off);
            continue; // chunks of this attempt stay unreferenced
        }
        const Digest256 digest = h.finalize();
        // Empty streams are not hashed first.
        if (const auto id = shared.find(digest, before.size, route.lane))
            return ReadOutcome{*id, before.size, digest, false};
        std::uint64_t id = 0;
        if (tf) {
            std::optional<std::chrono::steady_clock::time_point> deadline;
            if (!deterministic && profile.resources.item_deadline_seconds)
                deadline = item_start + (pr.paused_duration() - item_paused0) +
                           std::chrono::seconds(profile.resources.item_deadline_seconds);
            BuilderSink sink(b, shared, index, profile, name);
            Decomposer d(sink, b.transforms, profile, name, deadline, stop, before.size, threads,
                         profile.optimization.transform_guard ? &b.cfg() : nullptr, &b.skipped_candidates);
            d.use(found);
            std::uint64_t origin_kind = 0;
            if (reencode) {
                if (cls.format == "png") {
                    origin_kind = 1;
                    d.allow_reencoding(
                        [&](std::uint64_t max) { return transforms::png_reencode(whole, max); });
                } else if (cls.format == "gzip") {
                    origin_kind = 2;
                    d.allow_reencoding(
                        [&](std::uint64_t max) { return transforms::gzip_reencode(whole, max); });
                } else if (cls.format == "zstd") {
                    origin_kind = 3;
                    d.allow_reencoding(
                        [&](std::uint64_t max) { return transforms::zstd_reencode(whole, max); });
                } else if (cls.format == "bzip2") {
                    origin_kind = 4;
                    d.allow_reencoding(
                        [&](std::uint64_t max) { return transforms::bzip2_reencode(whole, max); });
                } else if (cls.format == "xz") {
                    origin_kind = 5;
                    d.allow_reencoding(
                        [&](std::uint64_t max) { return transforms::xz_reencode(whole, max); });
                } else if ([](std::string_view k) {
                               return k == "zip" || k == "jar" || k == "apk" || k == "ooxml" || k == "epub" ||
                                      k == "odf";
                           }(cls.format) ||
                           [](std::string_view k) {
                               return k == "zip" || k == "jar" || k == "apk" || k == "ooxml" || k == "epub" ||
                                      k == "odf";
                           }(cls.base_format)) {
                    origin_kind = 6;
                    d.allow_reencoding(
                        [&](std::uint64_t max) { return transforms::zip_reencode(whole, max); });
                } else if (cls.format == "webp") {
                    origin_kind = 7;
                    d.allow_reencoding(
                        [&](std::uint64_t max) { return transforms::webp_reencode(whole, max); });
                } else if (cls.format == "jxl") {
                    origin_kind = 8;
                    d.allow_reencoding(
                        [&](std::uint64_t max) { return transforms::jxl_reencode(whole, max); });
                }
            }
            PACKER_TRY_ASSIGN(id, d.put(whole, cls, &digest, 0, {}));
            if (const auto& r = d.reencoded()) {
                shared.add(r->digest, r->data.size(), route.lane, id);
                return ReadOutcome{id, r->data.size(), r->digest, true,
                                   archive::ContentOrigin{origin_kind, before.size, digest}};
            }
        } else {
            // A similar stream is coded against its base when that pays,
            // else stored as usual; either way it may serve as a base later.
            std::shared_ptr<const Bytes> content;
            Sketch sketch;
            if (sim) {
                content = std::make_shared<const Bytes>(std::move(whole));
                sketch = similarity_sketch(*content);
                std::optional<std::vector<ChunkRange>> delta;
                if (auto base = similar.find(sketch, route.lane,
                                             [&](std::uint64_t s) { return b.delta_base_usable(s); })) {
                    PACKER_TRY_ASSIGN(
                        delta, b.try_delta(content, route, cls, base->stream, std::move(base->content)));
                }
                if (delta) {
                    ranges = std::move(*delta);
                } else {
                    b.begin_stream(route, cls);
                    PACKER_TRY_STATUS(b.append(*content));
                    PACKER_TRY_ASSIGN(ranges, b.end_stream());
                }
            }
            StreamDesc s;
            s.size = before.size;
            s.chunks = std::move(ranges);
            index.streams.push_back(std::move(s));
            id = index.streams.size() - 1;
            if (sim)
                similar.add(std::move(sketch), id, std::move(content), route.lane);
        }
        shared.add(digest, before.size, route.lane, id);
        return ReadOutcome{id, before.size, digest};
    }
    return make_error(ErrorCode::changed_during_read, "file kept changing while it was read; not archived");
}

Result<ReadOutcome> copy_stream_reencode(ArchiveReader& reader, std::uint64_t old_stream,
                                         std::uint64_t expected_size, const Digest256& expected_digest,
                                         Builder& b, SharedStreams& shared, SimilarStreams& similar,
                                         Index& index, std::string_view name, const config::Profile& profile,
                                         bool deterministic, Progress& pr, const std::stop_token& stop,
                                         unsigned threads) {
    if (shared.active() && !shared.group_scoped()) {
        if (const auto id = shared.find(expected_digest, expected_size, "")) {
            pr.done_bytes += expected_size;
            return ReadOutcome{*id, expected_size, expected_digest, false};
        }
    }
    const auto item_start = std::chrono::steady_clock::now();
    const auto item_paused0 = pr.paused_duration();
    bool begun = false;
    analysis::Classification cls;
    BlockHint route;
    const StreamTransform* tf = nullptr;
    bool sim = false;
    Bytes whole;
    auto begin = [&](ByteSpan head) {
        cls = analysis::classify(head, expected_size, name);
        route = route_for(profile, cls, name);
        tf = stream_transform_for(profile, cls, name, expected_size);
        sim = !tf && similar.eligible(expected_size) && b.delta_lane(route);
        if (tf || sim)
            whole.reserve(static_cast<std::size_t>(expected_size));
        else
            b.begin_stream(route, cls);
        begun = true;
    };
    Blake3 h;
    std::uint64_t got_total = 0;
    const Status read_st = reader.read_stream(
        old_stream,
        [&](ByteSpan part) -> Status {
            pr.pause_point(stop);
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            if (part.empty())
                return {};
            if (!begun)
                begin(part);
            h.update(part);
            if (tf || sim)
                whole.insert(whole.end(), part.begin(), part.end());
            else
                PACKER_TRY_STATUS(b.append(part));
            got_total += part.size();
            pr.done_bytes += part.size();
            return {};
        },
        stop);
    PACKER_TRY_STATUS(read_st);
    if (!begun)
        begin({});
    std::vector<ChunkRange> ranges;
    if (begun && !tf && !sim) {
        PACKER_TRY_ASSIGN(ranges, b.end_stream());
    }
    const Digest256 digest = h.finalize();
    if (got_total != expected_size || digest != expected_digest)
        return make_error(ErrorCode::verification_failed,
                          "old archive stream " + std::to_string(old_stream) + " digest mismatch");
    if (const auto id = shared.find(digest, expected_size, route.lane))
        return ReadOutcome{*id, expected_size, digest, false};
    std::uint64_t id = 0;
    if (tf) {
        std::optional<std::chrono::steady_clock::time_point> deadline;
        if (!deterministic && profile.resources.item_deadline_seconds)
            deadline = item_start + (pr.paused_duration() - item_paused0) +
                       std::chrono::seconds(profile.resources.item_deadline_seconds);
        BuilderSink sink(b, shared, index, profile, name);
        Decomposer d(sink, b.transforms, profile, name, deadline, stop, expected_size, threads,
                     profile.optimization.transform_guard ? &b.cfg() : nullptr, &b.skipped_candidates);
        PACKER_TRY_ASSIGN(id, d.put(whole, cls, &digest, 0, {}));
    } else {
        std::shared_ptr<const Bytes> content;
        Sketch sketch;
        if (sim) {
            content = std::make_shared<const Bytes>(std::move(whole));
            sketch = similarity_sketch(*content);
            std::optional<std::vector<ChunkRange>> delta;
            if (auto base = similar.find(sketch, route.lane,
                                         [&](std::uint64_t s) { return b.delta_base_usable(s); })) {
                PACKER_TRY_ASSIGN(delta,
                                  b.try_delta(content, route, cls, base->stream, std::move(base->content)));
            }
            if (delta) {
                ranges = std::move(*delta);
            } else {
                b.begin_stream(route, cls);
                PACKER_TRY_STATUS(b.append(*content));
                PACKER_TRY_ASSIGN(ranges, b.end_stream());
            }
        }
        StreamDesc s;
        s.size = expected_size;
        s.chunks = std::move(ranges);
        index.streams.push_back(std::move(s));
        id = index.streams.size() - 1;
        if (sim)
            similar.add(std::move(sketch), id, std::move(content), route.lane);
    }
    shared.add(digest, expected_size, route.lane, id);
    return ReadOutcome{id, expected_size, digest};
}

Result<std::uint64_t> copy_parts(ArchiveReader& reader, std::uint64_t old_stream,
                                 const std::vector<std::uint64_t>& chunk_map,
                                 std::vector<std::uint64_t>& stream_map, Builder& b, Index& index,
                                 std::string_view name, const config::Profile& profile, Progress& pr,
                                 const std::stop_token& stop) {
    const Index& old = reader.index();
    struct ReadBy {
        const StreamDesc* stream;
        std::size_t input;
    };
    std::map<std::uint64_t, ReadBy> reached{{old_stream, {nullptr, 0}}}; // inputs have smaller identifiers
    for (std::vector<std::uint64_t> todo{old_stream}; !todo.empty();) {
        const StreamDesc& d = old.streams[static_cast<std::size_t>(todo.back())];
        todo.pop_back();
        for (std::size_t i = 0; i < d.inputs.size(); ++i)
            if (reached.try_emplace(d.inputs[i], ReadBy{&d, i}).second)
                todo.push_back(d.inputs[i]);
    }

    const auto read_chunk = [&](std::uint64_t id, const auto& sink) -> Status {
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const ChunkDesc& ch = old.chunks[static_cast<std::size_t>(id)];
        PACKER_TRY_ASSIGN(const auto block, reader.block(ch.block, stop));
        const ByteSpan data = ByteSpan(*block).subspan(static_cast<std::size_t>(ch.offset),
                                                       static_cast<std::size_t>(ch.length));
        if (Blake3::hash(data) != ch.digest)
            return make_error(ErrorCode::verification_failed,
                              "chunk " + std::to_string(id) + " digest mismatch");
        return sink(data);
    };
    const auto head_of = [&](const StreamDesc& d) -> Result<Bytes> {
        Bytes head;
        for (const auto& r : d.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count; ++c) {
                if (head.size() >= analysis::kBase64HeadBytes)
                    return head;
                PACKER_TRY_STATUS(read_chunk(c, [&](ByteSpan data) -> Status {
                    const auto part =
                        data.first(std::min(data.size(), analysis::kBase64HeadBytes - head.size()));
                    head.insert(head.end(), part.begin(), part.end());
                    return {};
                }));
            }
        return head;
    };
    // A part is classified as when the file was taken apart (Decomposer::apply and put).
    const std::uint64_t item_size = old.streams[static_cast<std::size_t>(old_stream)].size;
    std::optional<bool> document;
    const auto classify = [&](const StreamDesc& d, const ReadBy& by) -> Result<analysis::Classification> {
        PACKER_TRY_ASSIGN(const Bytes head, head_of(d));
        if (!by.stream)
            return analysis::classify(head, d.size, name);
        const auto made_by = [&](const StreamTransform& tf) {
            return by.input == 1 && by.stream->method.id == tf.info().id;
        };
        if (made_by(transforms::gif_rebuild()))
            return analysis::pixel_classification();
        analysis::Classification c = analysis::classify(head, d.size, {});
        if (made_by(transforms::column_split()))
            c.format = c.base_format = "columns";
        if (d.size > kBulkBlock && d.size / 4 > item_size) {
            if (!document) {
                // The first part of a document begins as the document does.
                const StreamDesc* first = &old.streams[static_cast<std::size_t>(old_stream)];
                while (!first->inputs.empty())
                    first = &old.streams[static_cast<std::size_t>(first->inputs.front())];
                PACKER_TRY_ASSIGN(const Bytes start, head_of(*first));
                const std::string format = analysis::classify(start, item_size, name).base_format;
                document = format == "pdf" || format == "ole";
            }
            c.bulk = *document;
        }
        return c;
    };

    constexpr auto kNone = std::numeric_limits<std::uint64_t>::max();
    for (const auto& [id, by] : reached) {
        std::uint64_t& number = stream_map[static_cast<std::size_t>(id)];
        if (number != kNone)
            continue;
        const StreamDesc& d = old.streams[static_cast<std::size_t>(id)];
        StreamDesc s;
        s.kind = d.kind;
        s.size = d.size;
        s.method = d.method;
        s.params = d.params;
        s.digest = d.digest;
        for (const auto in : d.inputs)
            s.inputs.push_back(stream_map[static_cast<std::size_t>(in)]);
        const auto add = [&](const ChunkRange& r) {
            if (!s.chunks.empty() && s.chunks.back().first + s.chunks.back().count == r.first)
                s.chunks.back().count += r.count;
            else
                s.chunks.push_back(r);
        };
        const auto close = [&]() -> Status {
            PACKER_TRY_ASSIGN(const std::vector<ChunkRange> made, b.end_stream());
            for (const auto& r : made)
                add(r);
            return {};
        };
        std::optional<analysis::Classification> c;
        bool open = false;
        for (const auto& r : d.chunks)
            for (std::uint64_t k = r.first; k < r.first + r.count; ++k) {
                const std::uint64_t kept = chunk_map[static_cast<std::size_t>(k)];
                if (kept != kNone) {
                    if (std::exchange(open, false))
                        PACKER_TRY_STATUS(close());
                    add({kept, 1});
                    continue;
                }
                if (!c) {
                    PACKER_TRY_ASSIGN(c, classify(d, by));
                }
                if (!std::exchange(open, true))
                    b.begin_stream(route_for(profile, *c, name), *c);
                PACKER_TRY_STATUS(read_chunk(k, [&](ByteSpan data) { return b.append(data); }));
            }
        if (open)
            PACKER_TRY_STATUS(close());
        index.streams.push_back(std::move(s));
        number = index.streams.size() - 1;
    }
    return stream_map[static_cast<std::size_t>(old_stream)];
}

bool same_path(const std::filesystem::path& a, const std::filesystem::path& b) {
#if defined(_WIN32)
    const std::wstring& x = a.native();
    const std::wstring& y = b.native();
    return x.size() == y.size() && CompareStringOrdinal(x.data(), static_cast<int>(x.size()), y.data(),
                                                        static_cast<int>(y.size()), TRUE) == CSTR_EQUAL;
#else
    return a == b;
#endif
}

void append_skip_summaries(const std::filesystem::path& output, const Builder& b,
                           std::vector<ItemIssue>& issues) {
    struct SkipSummary {
        std::string item;
        std::optional<std::uint64_t> first_block;
        std::string reason;
        std::size_t count = 0;
    };
    std::map<std::pair<std::string, std::string>, std::size_t> skip_index;
    std::vector<SkipSummary> skip_summaries;
    for (const auto& s : b.skipped_candidates) {
        const auto k = std::make_pair(s.kind, std::string(skipped_method_key(s)));
        auto [it, inserted] = skip_index.emplace(k, skip_summaries.size());
        if (inserted) {
            skip_summaries.push_back(
                {!s.item.empty() ? s.item : fs::os::display(output), s.block, s.reason, 1});
        } else {
            ++skip_summaries[it->second].count;
        }
    }
    for (auto& sm : skip_summaries) {
        std::string msg;
        if (sm.count == 1) {
            msg = sm.first_block ? std::format("block {}: {}", *sm.first_block, sm.reason) : sm.reason;
        } else {
            msg = sm.first_block
                      ? std::format("{} ({} times, first on block {})", sm.reason, sm.count, *sm.first_block)
                      : std::format("{} ({} times)", sm.reason, sm.count);
        }
        issues.push_back({std::move(sm.item), std::move(msg), false});
    }
}

} // namespace detail

namespace {

using namespace archive;
using detail::Builder;
using detail::read_stream_into;
using detail::ReadOutcome;
using detail::same_path;
using detail::SharedStreams;
using detail::SimilarStreams;

std::array<std::uint8_t, 16> derive_uuid(const fs::ScanResult& scan, const config::Profile& p) {
    Blake3 h;
    auto put = [&](std::string_view s) {
        const std::uint64_t n = s.size();
        h.update(ByteSpan(reinterpret_cast<const std::uint8_t*>(&n), 8));
        h.update(as_bytes(s));
    };
    put(build_info::version);
    // Only settings that shape the output: not names, threads, or the
    // post-write verification switch.
    config::Profile shaping = p;
    shaping.name.clear();
    shaping.description.clear();
    shaping.builtin = false;
    // Settings that never change the bytes in deterministic mode. The memory
    // limit stays: it decides when open blocks are sealed early, how many
    // chunks the deduplication index holds, and how many delta bases are
    // kept. The decoder memory, dictionary, and task memory limits shape
    // selection and stay too.
    shaping.resources.max_threads = 0;
    shaping.resources.max_temp_storage_mib = 0;
    shaping.resources.item_deadline_seconds = 0;
    shaping.optimization.max_concurrent_candidates = 1;
    shaping.optimization.candidate_deadline_ms = 0;
    shaping.optimization.time_budget_seconds = 0;
    shaping.optimization.hard_time_limit = false;
    shaping.optimization.target_is_best_effort = true;
    shaping.verification = {};
    put(config::profile_to_json(shaping));
    for (const auto& se : scan.entries) {
        const auto& e = se.entry;
        put(std::format("{}|{}|{}|{}|{}", e.parent, static_cast<int>(e.type), e.size, e.link_target,
                        se.alt_streams.size()));
        put(e.name);
    }
    const Digest256 d = h.finalize();
    std::array<std::uint8_t, 16> u{};
    std::memcpy(u.data(), d.data(), 16);
    return u;
}

// Phase 1b: strip host-dependent metadata (timestamps, ownership, security
// descriptors, and extended attributes) in deterministic mode (D-0088 / D-0090).
void apply_deterministic_stripping(fs::ScanResult& scan, const CreateOptions& o, CreateReport& rep,
                                   WriterOptions& wo) {
    for (auto& se : scan.entries) {
        se.entry.meta.mtime_ns.reset();
        se.entry.meta.btime_ns.reset();
        se.entry.meta.atime_ns.reset();
        se.entry.meta.uid.reset();
        se.entry.meta.gid.reset();
        se.entry.meta.owner.reset();
        se.entry.meta.group.reset();
        se.entry.meta.security_descriptor.reset();
        se.entry.meta.xattrs.clear();
    }
    if (o.scan.capture_atime)
        rep.notes.push_back("deterministic mode: filesystem timestamps (mtime, btime, atime) are "
                            "omitted so archive bytes do not depend on host clock or checkout times");
    if (o.scan.capture_ownership || o.scan.capture_security || o.scan.capture_xattrs)
        rep.notes.push_back("deterministic mode: host identity metadata (uid, gid, owner, group, "
                            "security descriptors, and extended attributes) is omitted for "
                            "cross-host reproducibility");
    wo.uuid = derive_uuid(scan, o.profile);
}

// Bytes that the search of the next files may hold.
constexpr std::uint64_t kSearchedAhead = 96ull << 20;

// Phase 2: read, classify, transform, deduplicate, and ingest every scanned
// entry and its alternate streams into the block builder and index.
Status ingest_scan_entries(fs::ScanResult& scan, const CreateOptions& o, ArchiveWriter& w, Builder& b,
                           SharedStreams& shared, SimilarStreams& similar, unsigned threads,
                           const std::function<bool()>& check_hard_limit,
                           const std::function<Error(const Error&)>& failed, CreateReport& rep, Progress& pr,
                           const std::stop_token& stop) {
    Index& x = w.index();
    std::vector<std::uint64_t> ref(scan.entries.size(), 0);
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, std::uint64_t> link_targets;
    const std::filesystem::path out_abs = std::filesystem::absolute(o.output).lexically_normal();

    auto read_time = [&, t = std::chrono::steady_clock::now(), blocked = 0.0]() mutable {
        const auto now = std::chrono::steady_clock::now();
        pr.add_stage_time(
            "read, identify, and deduplicate",
            std::max(0.0, std::chrono::duration<double>(now - t).count() - (b.blocked_seconds - blocked)));
        t = now;
        blocked = b.blocked_seconds;
    };
    std::vector<std::string> paths(scan.entries.size());
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const Entry& en = scan.entries[i].entry;
        const std::string n = unicode::to_display_utf8(en.name);
        paths[i] = en.parent ? paths[static_cast<std::size_t>(en.parent - 1)] + "/" + n : n;
    }
    auto make_item_error = [&](const std::string& shown, const Error& err) -> Status {
        const bool fatal = err.code == ErrorCode::cancelled || err.code == ErrorCode::out_of_memory ||
                           err.code == ErrorCode::limit_exceeded || err.code == ErrorCode::internal;
        if (fatal || o.unreadable == UnreadablePolicy::abort) {
            w.abandon();
            if (fatal)
                return std::unexpected(failed(err));
            return std::unexpected(Error{err.code, shown + ": " + err.message});
        }
        rep.issues.push_back({shown, err.message, true});
        ++pr.warnings;
        return {};
    };

    if (o.profile.solid.enabled) {
        using InodeKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
        std::map<InodeKey, std::size_t> scan_inodes;
        std::vector<std::optional<std::size_t>> hardlink_canon(scan.entries.size());
        std::vector<std::size_t> ingest_indices;
        ingest_indices.reserve(scan.entries.size());
        for (std::size_t i = 0; i < scan.entries.size(); ++i) {
            const fs::ScanEntry& se = scan.entries[i];
            if (se.entry.type != EntryType::file || same_path(se.source, out_abs))
                continue;
            if (se.stamp && se.stamp->link_count > 1) {
                const InodeKey key{se.stamp->volume, se.stamp->file_id_lo, se.stamp->file_id_hi};
                if (auto [it, inserted] = scan_inodes.emplace(key, i); !inserted) {
                    hardlink_canon[i] = it->second;
                    continue;
                }
            }
            ingest_indices.push_back(i);
        }
        if (ingest_indices.size() >= 2) {
            std::vector<std::string> file_paths;
            std::vector<std::uint64_t> file_sizes;
            file_paths.reserve(ingest_indices.size());
            file_sizes.reserve(ingest_indices.size());
            for (const std::size_t idx : ingest_indices) {
                file_paths.push_back(paths[idx]);
                file_sizes.push_back(scan.entries[idx].entry.size);
            }
            const std::uint64_t solid_bytes =
                o.profile.solid.enabled
                    ? static_cast<std::uint64_t>(o.profile.solid.block_mib) * (1024ull * 1024ull)
                    : 0ull;
            const auto perm = order_lane_entries(file_paths, file_sizes, solid_bytes);
            std::vector<std::size_t> ordered;
            ordered.reserve(ingest_indices.size());
            for (const std::size_t p : perm)
                ordered.push_back(ingest_indices[p]);
            ingest_indices = std::move(ordered);
        }

        struct FileIngest {
            bool tried = false;
            bool ok = false;
            bool alt_failed = false;
            ReadOutcome outcome;
            fs::FileStamp stamp;
            std::vector<archive::AltStream> alt_streams;
            std::uint64_t alt_bytes = 0;
        };
        std::vector<FileIngest> ingested(scan.entries.size());
        auto ingest_one_file = [&](std::size_t idx, Findings* found) -> Status {
            fs::ScanEntry& se = scan.entries[idx];
            const std::string shown = fs::os::display(se.source);
            pr.set_item(shown);
            FileIngest& fi = ingested[idx];
            fi.tried = true;
            auto r =
                read_stream_into(b, shared, similar, x, se.source, paths[idx], o.profile, o.deterministic,
                                 o.profile.optimization.fidelity == config::Fidelity::content, se.stamp,
                                 &fi.stamp, pr, stop, threads, found);
            if (!r)
                return make_item_error(shown, r.error());
            fi.outcome = *r;
            for (const auto& a : se.alt_streams) {
#if defined(_WIN32)
                std::filesystem::path ap = se.source.native() + L":" + unicode::wtf8_to_wide(a.name);
#else
                std::filesystem::path ap = se.source;
#endif
                auto ar = read_stream_into(b, shared, similar, x, ap,
                                           paths[idx] + ":" + unicode::to_display_utf8(a.name), o.profile,
                                           o.deterministic, false, std::nullopt, nullptr, pr, stop, threads);
                if (!ar) {
                    PACKER_TRY_STATUS(
                        make_item_error(shown, Error{ar.error().code, "alternate stream '" +
                                                                          unicode::to_display_utf8(a.name) +
                                                                          "': " + ar.error().message}));
                    fi.alt_failed = true;
                    break;
                }
                fi.alt_streams.push_back({a.name, ar->size, ar->stream, ar->digest});
                fi.alt_bytes += ar->size;
            }
            fi.ok = !fi.alt_failed;
            return {};
        };
        std::vector<SearchAhead::File> files;
        files.reserve(ingest_indices.size());
        for (const std::size_t i : ingest_indices)
            files.push_back({&scan.entries[i].source, paths[i], scan.entries[i].entry.size});
        // Under a memory limit one file after another is searched: how much is left
        // for a transform must not depend on the files beside it.
        SearchAhead ahead(std::move(files), o.profile, b.cfg(), shared.active(),
                          o.deterministic ? 0 : o.profile.resources.item_deadline_seconds,
                          b.cfg().codec_memory_budget ? 1 : threads, kSearchedAhead, stop);
        for (std::size_t at = 0; at < ingest_indices.size(); ++at) {
            read_time();
            pr.pause_point(stop);
            (void)check_hard_limit();
            if (stop.stop_requested()) {
                w.abandon();
                return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
            }
            const auto found = ahead.take(at);
            PACKER_TRY_STATUS(ingest_one_file(ingest_indices[at], found.get()));
        }

        for (std::size_t i = 0; i < scan.entries.size(); ++i) {
            read_time();
            pr.pause_point(stop);
            (void)check_hard_limit();
            if (stop.stop_requested()) {
                w.abandon();
                return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
            }
            fs::ScanEntry& se = scan.entries[i];
            Entry e = se.entry;
            if (e.parent != 0) {
                e.parent = ref[static_cast<std::size_t>(e.parent - 1)];
                if (e.parent == 0)
                    continue; // parent was dropped
            }
            const std::string shown = fs::os::display(se.source);
            pr.set_item(shown);
            if (e.type == EntryType::file) {
                if (same_path(se.source, out_abs))
                    continue; // an existing archive being replaced
                if (const auto canon_opt = hardlink_canon[i]; canon_opt.has_value()) {
                    const std::size_t canon = *canon_opt;
                    std::optional<std::uint64_t> target;
                    if (ref[canon] != 0) {
                        target = ref[canon] - 1;
                    } else if (se.stamp) {
                        const InodeKey key{se.stamp->volume, se.stamp->file_id_lo, se.stamp->file_id_hi};
                        if (auto it = link_targets.find(key); it != link_targets.end())
                            target = it->second;
                    }
                    if (target.has_value()) {
                        auto validate_alias = [&]() -> Result<fs::FileStamp> {
                            PACKER_TRY_ASSIGN(fs::InputFile f, fs::InputFile::open_source(se.source));
                            PACKER_TRY_ASSIGN(const fs::FileStamp before, f.stamp());
                            if (se.stamp && !before.same_identity(*se.stamp))
                                return make_error(
                                    ErrorCode::changed_during_read,
                                    "source file identity changed since scanning (replaced with "
                                    "another file or link)");
                            return before;
                        };
                        auto vr = validate_alias();
                        if (!vr) {
                            PACKER_TRY_STATUS(make_item_error(shown, vr.error()));
                            continue;
                        }
                        e.type = EntryType::hardlink;
                        e.hardlink_target = *target;
                        e.size = 0;
                        x.entries.push_back(std::move(e));
                        ref[i] = x.entries.size();
                        ++rep.hardlinks;
                        ++pr.done_items;
                        continue;
                    }
                    // Canonical target was skipped; read this link directly as a fallback.
                    PACKER_TRY_STATUS(ingest_one_file(i, nullptr));
                }
                FileIngest& fi = ingested[i];
                if (!fi.ok)
                    continue;
                const ReadOutcome& r = fi.outcome;
                const fs::FileStamp& st = fi.stamp;
                if (st.link_count > 1) {
                    const auto key = std::make_tuple(st.volume, st.file_id_lo, st.file_id_hi);
                    if (auto it = link_targets.find(key); it != link_targets.end()) {
                        if (r.fresh && r.stream + 1 == x.streams.size()) {
                            x.streams.pop_back();
                            shared.forget(r.stream);
                            similar.forget(r.stream);
                        }
                        e.type = EntryType::hardlink;
                        e.hardlink_target = it->second;
                        e.size = 0;
                        x.entries.push_back(std::move(e));
                        ref[i] = x.entries.size();
                        ++rep.hardlinks;
                        ++pr.done_items;
                        continue;
                    }
                    link_targets.emplace(key, x.entries.size());
                }
                e.size = r.size;
                e.stream = r.stream;
                e.digest = r.digest;
                const auto& origin = r.origin;
                e.meta.content_origin = origin;
                e.meta.alt_streams = std::move(fi.alt_streams);
                rep.input_bytes += (origin ? origin->size : r.size) + fi.alt_bytes;
                if (origin)
                    ++rep.reencoded_files;
                ++rep.files;
                x.entries.push_back(std::move(e));
                ref[i] = x.entries.size();
                ++pr.done_items;
                continue;
            }
            for (const auto& a : se.alt_streams) {
#if defined(_WIN32)
                std::filesystem::path ap = se.source.native() + L":" + unicode::wtf8_to_wide(a.name);
#else
                std::filesystem::path ap = se.source;
#endif
                auto r = read_stream_into(b, shared, similar, x, ap,
                                          paths[i] + ":" + unicode::to_display_utf8(a.name), o.profile,
                                          o.deterministic, false, std::nullopt, nullptr, pr, stop, threads);
                if (!r) {
                    PACKER_TRY_STATUS(make_item_error(
                        shown, Error{r.error().code, "alternate stream '" + unicode::to_display_utf8(a.name) +
                                                         "': " + r.error().message}));
                    break;
                }
                e.meta.alt_streams.push_back({a.name, r->size, r->stream, r->digest});
                rep.input_bytes += r->size;
            }
            if (e.type == EntryType::directory)
                ++rep.directories;
            if (e.type == EntryType::symlink)
                ++rep.links;
            if (e.type == EntryType::special)
                ++rep.specials;
            x.entries.push_back(std::move(e));
            ref[i] = x.entries.size();
            ++pr.done_items;
        }
        read_time();
        return {};
    }

    for (std::size_t i = 0; i < scan.entries.size(); ++i) {
        read_time();
        pr.pause_point(stop);
        (void)check_hard_limit();
        if (stop.stop_requested()) {
            w.abandon();
            return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
        }
        fs::ScanEntry& se = scan.entries[i];
        Entry e = se.entry;
        if (e.parent != 0) {
            e.parent = ref[static_cast<std::size_t>(e.parent - 1)];
            if (e.parent == 0)
                continue; // parent was dropped
        }
        const std::string shown = fs::os::display(se.source);
        pr.set_item(shown);
        auto item_error = [&](const Error& err) -> Status { return make_item_error(shown, err); };
        if (e.type == EntryType::file) {
            if (same_path(se.source, out_abs))
                continue; // an existing archive being replaced
            fs::FileStamp st;
            auto r = read_stream_into(b, shared, similar, x, se.source, paths[i], o.profile, o.deterministic,
                                      o.profile.optimization.fidelity == config::Fidelity::content, se.stamp,
                                      &st, pr, stop, threads);
            if (!r) {
                PACKER_TRY_STATUS(item_error(r.error()));
                continue;
            }
            if (st.link_count > 1) {
                const auto key = std::make_tuple(st.volume, st.file_id_lo, st.file_id_hi);
                if (auto it = link_targets.find(key); it != link_targets.end()) {
                    if (r->fresh) {
                        x.streams.pop_back();
                        shared.forget(r->stream);
                        similar.forget(r->stream);
                    }
                    e.type = EntryType::hardlink;
                    e.hardlink_target = it->second;
                    e.size = 0;
                    x.entries.push_back(std::move(e));
                    ref[i] = x.entries.size();
                    ++rep.hardlinks;
                    ++pr.done_items;
                    continue;
                }
                link_targets.emplace(key, x.entries.size());
            }
            e.size = r->size;
            e.stream = r->stream;
            e.digest = r->digest;
            const auto& origin = r->origin;
            e.meta.content_origin = origin;
            rep.input_bytes += origin ? origin->size : r->size;
            if (origin)
                ++rep.reencoded_files;
            ++rep.files;
        }
        bool alt_failed = false;
        for (const auto& a : se.alt_streams) {
#if defined(_WIN32)
            std::filesystem::path ap = se.source.native() + L":" + unicode::wtf8_to_wide(a.name);
#else
            std::filesystem::path ap = se.source;
#endif
            auto r =
                read_stream_into(b, shared, similar, x, ap, paths[i] + ":" + unicode::to_display_utf8(a.name),
                                 o.profile, o.deterministic, false, std::nullopt, nullptr, pr, stop, threads);
            if (!r) {
                PACKER_TRY_STATUS(
                    item_error(Error{r.error().code, "alternate stream '" + unicode::to_display_utf8(a.name) +
                                                         "': " + r.error().message}));
                alt_failed = true;
                break;
            }
            e.meta.alt_streams.push_back({a.name, r->size, r->stream, r->digest});
            rep.input_bytes += r->size;
        }
        if (alt_failed && e.type == EntryType::file)
            continue;
        if (e.type == EntryType::directory)
            ++rep.directories;
        if (e.type == EntryType::symlink)
            ++rep.links;
        if (e.type == EntryType::special)
            ++rep.specials;
        x.entries.push_back(std::move(e));
        ref[i] = x.entries.size();
        ++pr.done_items;
    }
    read_time();
    return {};
}

// Phase 4: populate final summary statistics, deduplication, dictionary, and
// delta-coding notes on CreateReport after commit succeeds.
void populate_create_report(CreateReport& rep, std::uint64_t archive_size, const ArchiveWriter& w, Builder& b,
                            const SharedStreams& shared, const SimilarStreams& similar,
                            const DedupSettings& dedup, std::uint64_t budget) {
    rep.archive_bytes = archive_size;
    rep.encryption_overhead_bytes = w.encryption_overhead();
    rep.recovery_bytes = w.recovery_bytes();
    rep.blocks = b.blocks;
    rep.stored_blocks = b.stored_blocks;
    for (const auto& [m, n] : b.methods)
        rep.methods.push_back(std::format("{} x{}", m, n));
    rep.decisions = std::move(b.decisions);
    rep.transforms = std::move(b.transforms);
    if (dedup.enabled) {
        rep.dedup.strategy = std::string(chunking_name(dedup.chunking));
        if (dedup.chunked())
            rep.dedup.strategy += std::format(", {} KiB average", dedup.sizes.avg >> 10);
        rep.dedup.strategy += std::format(", {} scope", scope_name(dedup.scope));
        if (dedup.chunked() && dedup.codec_reach)
            rep.dedup.strategy +=
                std::format(", repeats within {} KiB of a block left to its codec", dedup.codec_reach >> 10);
    }
    rep.dedup.duplicate_chunks = b.duplicate_chunks;
    rep.dedup.duplicate_chunk_bytes = b.duplicate_chunk_bytes;
    rep.dedup.shared_streams = shared.shared;
    rep.dedup.shared_stream_bytes = shared.shared_bytes;
    rep.dedup.index_full = b.dedup_index_full;
    rep.dictionaries = {b.dictionaries_trained, b.dictionaries, b.dictionary_bytes, b.dictionary_blocks,
                        std::move(b.dictionary_notes)};
    rep.deltas = {b.similar_streams, b.delta_blocks, b.delta_bytes, b.delta_reading_base, {}};
    if (dedup.similarity) {
        auto& dn = rep.deltas.notes;
        dn.push_back(std::format(
            "similarity threshold {}%, delta chains of at most {}; streams of {} KiB to {} MiB "
            "looked up",
            dedup.threshold, dedup.max_delta_depth, kMinSimilarSize >> 10, (budget / 8 / 4) >> 20));
        if (b.delta_blocks)
            dn.push_back(std::format(
                "{} streams delta-coded; the quick test (zstd level 1-6 or brotli level 1-5) estimated {} "
                "bytes saved",
                b.delta_blocks, b.delta_estimated_savings));
        if (b.delta_left_to_codec)
            dn.push_back(
                std::format("{} similar streams left to the codec: the whole base is in the same open block "
                            "within its reach",
                            b.delta_left_to_codec));
        if (b.delta_not_paying)
            dn.push_back(
                std::format("{} similar streams stored as usual: the quick test showed no savings beyond a "
                            "block's overhead",
                            b.delta_not_paying));
        if (b.delta_early_seals)
            dn.push_back(std::format("{} open blocks sealed early so that a delta block could read its base",
                                     b.delta_early_seals));
        if (b.delta_blocks > b.delta_reading_base)
            dn.push_back(std::format("{} delta blocks measured smaller without their base",
                                     b.delta_blocks - b.delta_reading_base));
        if (similar.dropped)
            dn.push_back(
                std::format("{} streams dropped from the delta bases (oldest first) to stay within {} MiB",
                            similar.dropped, (budget / 8) >> 20));
    }
    if (b.dedup_index_full)
        rep.notes.push_back(
            "deduplication: the chunk digest index reached its share of resources.max_memory_mib; "
            "later chunks were stored without being indexed");
    if (rep.target_ratio && rep.input_bytes)
        rep.target_met =
            static_cast<double>(archive_size) <= *rep.target_ratio * static_cast<double>(rep.input_bytes);
}

} // namespace

Result<CreateReport> create_archive(const CreateOptions& o, Progress& pr,
                                    const std::stop_token& external_stop) {
    CreateReport rep;
    rep.archive = o.output;
    if (o.inputs.empty())
        return make_error(ErrorCode::invalid_argument, "no inputs given");
    const auto issues = config::validate_profile(o.profile);
    if (config::has_errors(issues))
        return make_error(ErrorCode::invalid_argument,
                          "profile '" + o.profile.name + "' is invalid:\n" + config::format_issues(issues));
    // Fail before any work when the archive would not be allowed to replace an
    // existing file (the final rename checks again, in case one appears meanwhile).
    if (std::error_code ec; !o.overwrite && std::filesystem::exists(o.output, ec))
        return make_error(ErrorCode::already_exists,
                          "'" + fs::os::display(o.output) +
                              "' already exists and replacing it was not requested");
    // Hard time limit: a watchdog cancels the job; cancellation
    // writes no archive. It covers scanning, compression, and the commit,
    // excluding time spent paused (D-0086).
    pr.reset(JobPhase::scanning);
    std::stop_source internal;
    std::stop_callback forward(external_stop, [&] { internal.request_stop(); });
    const std::stop_token stop = internal.get_token();
    const auto& opt = o.profile.optimization;
    std::atomic<bool> hard_expired{false};
    auto check_hard_limit = [&]() -> bool {
        if (!opt.hard_time_limit || !opt.time_budget_seconds)
            return false;
        if (pr.elapsed_seconds() >= static_cast<double>(opt.time_budget_seconds)) {
            hard_expired = true;
            internal.request_stop();
            return true;
        }
        return false;
    };
    std::mutex watchdog_mutex;
    std::condition_variable watchdog_cv;
    StopThread watchdog;
    if (opt.hard_time_limit && opt.time_budget_seconds) {
        watchdog = start_stop_thread([&](std::stop_token st) {
            std::stop_callback wake(st, [&] {
                {
                    std::lock_guard lock(watchdog_mutex);
                }
                watchdog_cv.notify_all();
            });
            std::unique_lock lock(watchdog_mutex);
            while (!st.stop_requested()) {
                if (check_hard_limit())
                    return;
                watchdog_cv.wait_for(lock, std::chrono::milliseconds(20),
                                     [&] { return st.stop_requested(); });
            }
        });
    }
    auto failed = [&](const Error& e) -> Error {
        if (hard_expired && e.code == ErrorCode::cancelled)
            return Error{ErrorCode::cancelled,
                         std::format("hard time limit of {} s reached; no archive was written",
                                     opt.time_budget_seconds)};
        return e;
    };

    const auto scan_start = std::chrono::steady_clock::now();
    fs::ScanOptions scan_options = o.scan;
    scan_options.exclude_rule = exclusion_rule(o.profile);
    auto scanned = fs::scan(o.inputs, scan_options, stop, [&](std::uint64_t n, std::uint64_t bytes) {
        pr.total_items = n;
        pr.total_bytes = bytes;
    });
    if (!scanned)
        return std::unexpected(failed(scanned.error()));
    fs::ScanResult scan = std::move(*scanned);
    for (const auto& i : scan.issues)
        rep.issues.push_back({i.path, i.message, i.skipped});
    rep.excluded = std::move(scan.excluded);
    pr.total_items = scan.entries.size();
    pr.total_bytes = scan.total_bytes;
    pr.add_stage_time("scan", seconds_since(scan_start));
    pr.phase = JobPhase::compressing;

    OptimizerConfig cfg = make_optimizer_config(o.profile, o.deterministic, pr.started_at());
    cfg.progress = &pr;
    rep.objective = std::string(config::objective_name(opt.objective)) + ": " + objective_formula(cfg);
    rep.target_ratio = opt.target_archive_ratio;
    if (o.deterministic &&
        (opt.time_budget_seconds || opt.candidate_deadline_ms || o.profile.resources.item_deadline_seconds))
        rep.notes.push_back(
            "deterministic mode: wall-clock limits (soft time budget, candidate deadline, and per-item "
            "deadline) do not limit candidate evaluation so selection never depends on timing");
    WriterOptions wo;
    wo.overwrite = o.overwrite;
    wo.redundant_index = o.profile.verification.redundant_index;
    wo.deterministic = o.deterministic;
    wo.writer_name = writer_text(config::same_as_builtin(o.profile));
    if (o.deterministic)
        apply_deterministic_stripping(scan, o, rep, wo);
    wo.encryption = o.encryption;
    if (o.recovery_percent != 0 &&
        (o.recovery_percent < kMinRecoveryPercent || o.recovery_percent > kMaxRecoveryPercent))
        return make_error(ErrorCode::invalid_argument, std::format("a recovery record takes {} to {} percent",
                                                                   kMinRecoveryPercent, kMaxRecoveryPercent));
    wo.recovery_percent = o.recovery_percent;
    wo.recovery_threads = effective_threads(o.profile, o.threads);
    wo.recovery_step = [&pr, &stop](std::uint64_t) -> Status {
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        return {};
    };
    // Temporary files a killed earlier run left for this archive (crash recovery).
    rep.leftovers = fs::remove_leftover_temporaries(o.output.has_parent_path() ? o.output.parent_path() : ".",
                                                    {o.output.filename()});
    PACKER_TRY_ASSIGN(ArchiveWriter w, ArchiveWriter::create(o.output, wo));

    const unsigned threads = effective_threads(o.profile, o.threads);
    cfg.second_thread = threads > 1;
    const detail::BuilderBudgets bb = detail::compute_builder_budgets(o.profile, cfg);
    const std::uint64_t capped_budget = bb.capped_budget;
    const std::size_t block_size = bb.block_size;
    const std::uint64_t budget = bb.budget;
    const std::uint64_t temp_limit = bb.temp_limit;
    pr.temp_limit = temp_limit;
    const DedupSettings& dedup = bb.dedup;
    const std::uint64_t dedup_budget = bb.dedup_budget;
    const std::uint64_t similar_budget = bb.similar_budget;
    const std::uint64_t open_budget = bb.open_budget;
    const std::uint64_t inflight_budget = bb.inflight_budget;
    Builder b(w, cfg, block_size, threads, inflight_budget, open_budget, temp_limit, dedup,
              static_cast<std::size_t>(dedup_budget / 128), pr, stop);
    SharedStreams shared(dedup, pr);
    SimilarStreams similar(dedup, similar_budget, pr);

    PACKER_TRY_STATUS(ingest_scan_entries(scan, o, w, b, shared, similar, threads, check_hard_limit, failed,
                                          rep, pr, stop));
    auto fin = b.finish();
    if (!fin) {
        w.abandon();
        return std::unexpected(failed(fin.error()));
    }
    for (auto& n : b.notes)
        rep.issues.push_back({fs::os::display(o.output), n, false});
    detail::append_skip_summaries(o.output, b, rep.issues);
    rep.skipped_candidates = std::move(b.skipped_candidates);
    if (soft_deadline_passed(cfg))
        rep.notes.push_back(
            std::format("soft time budget: 80% of {} s passed during compression; later blocks "
                        "evaluated fewer candidates",
                        opt.time_budget_seconds));
    pr.phase = JobPhase::writing;
    if (stop.stop_requested()) {
        w.abandon();
        return std::unexpected(failed(Error{ErrorCode::cancelled, "cancelled"}));
    }
    // Size limits and post-write verification run on the synced temporary file
    // before it is renamed to the final archive name (threat-model.md).
    const auto finish_start = std::chrono::steady_clock::now();
    double verify_seconds = 0.0;
    auto size = w.finish([&](std::uint64_t archive_size, const std::filesystem::path& temp_path) -> Status {
        if (temp_limit && archive_size > temp_limit)
            return make_error(
                ErrorCode::limit_exceeded,
                std::format("the archive needs {} bytes, above the {} MiB temporary storage limit; "
                            "no archive was written",
                            archive_size, temp_limit >> 20));
        if (opt.target_archive_ratio && !opt.target_is_best_effort && rep.input_bytes &&
            static_cast<double>(archive_size) >
                *opt.target_archive_ratio * static_cast<double>(rep.input_bytes))
            return make_error(
                ErrorCode::limit_exceeded,
                std::format("the archive would be {} bytes (ratio {:.3f}), above the required target "
                            "ratio {:.3f}; no archive was written",
                            archive_size,
                            static_cast<double>(archive_size) / static_cast<double>(rep.input_bytes),
                            *opt.target_archive_ratio));
        watchdog = {};
        if (o.profile.verification.post_write_archive_verification) {
            pr.phase = JobPhase::verifying;
            const auto verify_start = std::chrono::steady_clock::now();
            Progress vp;
            vp.pause_from = &pr;
            VerifyOptions vo;
            vo.threads = threads;
            if (o.encryption)
                vo.password = [&o] { return archive::SecretBytes::copy(o.encryption->password); };
            if (capped_budget)
                vo.decode_ahead_bytes = std::min(vo.decode_ahead_bytes, inflight_budget);
            else if (o.profile.resources.max_memory_mib)
                vo.decode_ahead_bytes =
                    std::min(vo.decode_ahead_bytes, std::uint64_t{o.profile.resources.max_memory_mib} << 20);
            auto vr = verify_archive(temp_path, vo, vp, external_stop);
            verify_seconds = seconds_since(verify_start);
            pr.add_stage_time("verify", verify_seconds);
            if (!vr)
                return std::unexpected(vr.error());
            if (!vr->ok() || !vr->recovery_warning.empty()) {
                std::string why = vr->recovery_warning.empty() ? "" : "\n  " + vr->recovery_warning;
                for (const auto& p : vr->problems)
                    why += "\n  " + p.path + ": " + p.message;
                return make_error(ErrorCode::verification_failed,
                                  "the written archive failed post-write verification:" + why);
            }
            rep.post_write_verified = true;
        }
        return {};
    });
    watchdog = {};
    if (!size) {
        w.abandon();
        return std::unexpected(failed(size.error()));
    }
    pr.add_stage_time("index and finish", std::max(0.0, seconds_since(finish_start) - verify_seconds));
    pr.temp_bytes = 0;
    populate_create_report(rep, *size, w, b, shared, similar, dedup, budget);
    pr.output_bytes = *size;
    rep.seconds = pr.elapsed_seconds();
    pr.phase = JobPhase::finished;
    return rep;
}

void testing::set_after_chunk_read_hook(AfterChunkReadHook hook) {
    const bool enable = static_cast<bool>(hook);
    {
        std::lock_guard lock(g_after_chunk_read_mutex);
        after_chunk_read_hook() = std::move(hook);
    }
    g_after_chunk_read_enabled.store(enable, std::memory_order_release);
}

} // namespace packer::engine
