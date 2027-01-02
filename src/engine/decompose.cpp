// Recursive decomposition (D-0033); see decompose.hpp.
#include "engine/decompose.hpp"

#include "core/async.hpp"
#include "core/oom_inject.hpp"
#include "core/system_info.hpp"
#include "engine/dedup.hpp"
#include "engine/policy.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <new>
#include <unordered_set>

namespace packer::engine {
namespace {

analysis::Classification classify_part(const Bytes& part) {
    const ByteSpan head = ByteSpan(part).first(std::min(part.size(), analysis::kBase64HeadBytes));
    return analysis::classify(head, part.size(), {});
}

// Bytes of an item's parts the guard measures per solid lane (D-0061), and where
// those are too few.
constexpr std::uint64_t kGuardSample = 1u << 20;
constexpr std::uint64_t kWideGuardSample = 8u << 20;

// What a thread that measures one lane gives back.
struct Measured {
    Result<std::uint64_t> bytes = std::uint64_t{0};
    std::vector<SkippedCandidate> skipped{};
};

// `pieces` concatenated when they total at most `cap` bytes, else
// four windows of a quarter of `cap` spread evenly over them.
Bytes guard_sample(const std::vector<ByteSpan>& pieces, std::uint64_t total,
                   std::uint64_t cap = kGuardSample) {
    Bytes out;
    auto copy = [&](std::uint64_t at, std::uint64_t n) {
        for (const ByteSpan p : pieces) {
            if (n == 0)
                break;
            if (at >= p.size()) {
                at -= p.size();
                continue;
            }
            const std::size_t k = static_cast<std::size_t>(std::min<std::uint64_t>(n, p.size() - at));
            const ByteSpan w = p.subspan(static_cast<std::size_t>(at), k);
            out.insert(out.end(), w.begin(), w.end());
            n -= k;
            at = 0;
        }
    };
    if (total <= cap) {
        copy(0, total);
        return out;
    }
    const std::uint64_t w = cap / 4;
    for (std::uint64_t k = 0; k < 4; ++k)
        copy(k * (total - w) / 3, w);
    return out;
}

// Bytes zstd's fastest level makes of `pieces`, in windows as long as those of
// guard_sample; 0 when it cannot say.
std::uint64_t fast_size(const std::vector<ByteSpan>& pieces, const std::stop_token& stop) {
    constexpr std::size_t kWindow = kGuardSample / 4;
    const auto* e = Registry::instance().find("zstd");
    if (!e || !e->block)
        return 0;
    ParamValues level = default_params(e->info);
    level[0] = 1;
    BlockContext ctx;
    ctx.stop = stop;
    std::uint64_t total = 0;
    try {
        Bytes window;
        window.reserve(kWindow);
        const auto flush = [&] {
            const auto out = e->block->encode(window, level, ctx);
            total += out ? std::min(out->size(), window.size()) : 0;
            window.clear();
            return out.has_value();
        };
        for (ByteSpan p : pieces)
            while (!p.empty()) {
                const std::size_t k = std::min(p.size(), kWindow - window.size());
                window.insert(window.end(), p.begin(), p.begin() + static_cast<std::ptrdiff_t>(k));
                p = p.subspan(k);
                if (window.size() == kWindow && !flush())
                    return 0;
            }
        if (!window.empty() && !flush())
            return 0;
    } catch (const std::bad_alloc&) {
        return 0;
    }
    return total;
}

// Index bytes of a chunk descriptor in both index copies.
constexpr std::uint64_t kChunkEntry = std::uint64_t{2} * 44;

// The pieces as chunk deduplication stores them (D-0034): spans of each
// piece without its chunks that repeat an earlier chunk of the pieces (of
// the same piece in the file scope); `runs` counts the runs of repeats,
// each of which takes a chunk descriptor instead.
std::vector<ByteSpan> deduplicated(const std::vector<ByteSpan>& pieces, const DedupSettings& d,
                                   std::uint64_t& runs) {
    std::vector<ByteSpan> out;
    std::unordered_set<std::uint64_t> seen;
    for (const ByteSpan p : pieces) {
        if (d.scope == DedupScope::file)
            seen.clear();
        std::size_t at = 0, fresh = 0;
        bool repeating = false;
        for (const std::size_t end : chunk_boundaries(p, d.chunking, d.sizes)) {
            const bool repeat = !seen.insert(xxh3_64(p.subspan(at, end - at))).second;
            if (repeat && !repeating) {
                if (at > fresh)
                    out.push_back(p.subspan(fresh, at - fresh));
                ++runs;
            }
            if (!repeat && repeating)
                fresh = at;
            repeating = repeat;
            at = end;
        }
        if (!repeating && p.size() > fresh)
            out.push_back(p.subspan(fresh));
    }
    return out;
}

// A budget above this changes nothing in an output of `tf` for `size` bytes:
// DEFLATE packs to a 1032nd at best, and transforms that do not decompress keep
// the size, or nearly.
std::uint64_t most_expansion(const StreamTransform& tf, std::uint64_t size) {
    const std::string_view key = tf.info().key;
    if (key == "deflate-rebuild")
        return size * 1040;
    return key.ends_with("-rebuild") ? std::numeric_limits<std::uint64_t>::max() : size * 2;
}

// What an output of `tf` depends on besides the number of threads. What is left
// of the budget is less for a part that stands behind one the archive holds.
Digest256 output_key(const StreamTransform& tf, ByteSpan data, const TransformContext& tc, bool can_cut) {
    Blake3 h;
    const std::string head = std::format("{} {} {} {} {} {}|", tf.info().key, data.size(), tc.hint.size(),
                                         std::min(tc.max_expansion, most_expansion(tf, data.size())),
                                         tc.max_stream_inflation, can_cut);
    h.update(as_bytes(head));
    h.update(data);
    h.update(tc.hint);
    return h.finalize();
}

// What the guard's measurement of `pieces` depends on.
Digest256 size_key(const std::vector<ByteSpan>& pieces, const BlockHint& hint, std::uint64_t sample_cap,
                   bool pixels, bool pictures) {
    Blake3 h;
    std::string head = std::format("{} {} {} {} {} {} {} {}|", hint.lane, hint.force_codec, hint.force_store,
                                   hint.max_block, hint.allow_split, sample_cap, pixels, pictures);
    for (const auto* counts : {&hint.formats, &hint.filters}) {
        for (const auto& [key, bytes] : *counts)
            head += std::format("{} {},", key, bytes);
        head += '|';
    }
    for (const ByteSpan p : pieces)
        head += std::format("{} ", p.size());
    h.update(as_bytes(head));
    for (const ByteSpan p : pieces)
        h.update(p);
    return h.finalize();
}

// An item's decomposition held until the guard decides: its nodes in the
// order the decomposer made them, parts the item repeats as its own earlier
// nodes, and parts the real sink already holds as references to them.
class Recording final : public DecompositionSink {
public:
    struct Node {
        std::optional<std::uint64_t> outside; // a stream the real sink holds
        const StreamTransform* tf = nullptr;  // derived when set
        Bytes data;                           // stored nodes
        analysis::Classification c;
        Bytes params;
        std::vector<std::uint64_t> inputs;
        std::uint64_t size = 0;
        Digest256 digest{};
        std::optional<std::pair<Digest256, analysis::Classification>> remembered;
    };

    explicit Recording(DecompositionSink& real) : real_(real) {}

    Result<std::uint64_t> store(const Bytes& data, const analysis::Classification& c) override {
        Node n;
        n.data = data;
        n.c = c;
        n.size = data.size();
        nodes.push_back(std::move(n));
        return nodes.size() - 1;
    }

    Result<std::uint64_t> derive(const StreamTransform& tf, Bytes params, std::vector<std::uint64_t> inputs,
                                 std::uint64_t size, const Digest256& digest) override {
        Node n;
        n.tf = &tf;
        n.params = std::move(params);
        n.inputs = std::move(inputs);
        n.size = size;
        n.digest = digest;
        nodes.push_back(std::move(n));
        return nodes.size() - 1;
    }

    bool shares_parts() const override { return real_.shares_parts(); }

    std::optional<std::uint64_t> find(const Digest256& d, std::uint64_t size,
                                      const analysis::Classification& c) override {
        if (const auto it = local_.find({d, size}); it != local_.end())
            return it->second;
        const auto id = real_.find(d, size, c);
        if (!id)
            return std::nullopt;
        Node n;
        n.outside = id;
        n.size = size;
        nodes.push_back(std::move(n));
        return nodes.size() - 1;
    }

    void remember(const Digest256& d, std::uint64_t size, const analysis::Classification& c,
                  std::uint64_t id) override {
        local_.emplace(std::pair{d, size}, id);
        nodes[static_cast<std::size_t>(id)].remembered.emplace(d, c);
    }

    // Writes node `id` to the real sink after the nodes it reads, with the
    // calls and lookups the decomposer made, in its order.
    Result<std::uint64_t> replay(std::uint64_t id) {
        if (const auto it = written_.find(id); it != written_.end())
            return it->second;
        Node& n = nodes[static_cast<std::size_t>(id)];
        std::uint64_t out = 0;
        if (n.outside) {
            out = *n.outside;
        } else if (!n.tf) {
            PACKER_TRY_ASSIGN(out, real_.store(n.data, n.c));
        } else {
            std::vector<std::uint64_t> inputs;
            for (const std::uint64_t in : n.inputs) {
                PACKER_TRY_ASSIGN(const std::uint64_t r, replay(in));
                inputs.push_back(r);
            }
            PACKER_TRY_ASSIGN(out,
                              real_.derive(*n.tf, std::move(n.params), std::move(inputs), n.size, n.digest));
        }
        if (n.remembered)
            real_.remember(n.remembered->first, n.size, n.remembered->second, out);
        written_.emplace(id, out);
        return out;
    }

    std::vector<Node> nodes;

private:
    DecompositionSink& real_;
    std::map<std::pair<Digest256, std::uint64_t>, std::uint64_t> local_;
    std::map<std::uint64_t, std::uint64_t> written_;
};

} // namespace

void Findings::keep(const Digest256& key, Outputs o) {
    for (Made& m : o.made)
        m.key.reset(); // whoever takes it does not keep it again
    const std::lock_guard lock(m_);
    outputs_.insert_or_assign(key, std::move(o));
}

std::optional<Findings::Outputs> Findings::take(const Digest256& key) {
    const std::lock_guard lock(m_);
    auto node = outputs_.extract(key);
    return node ? std::optional(std::move(node.mapped())) : std::nullopt;
}

void Findings::keep_size(const Digest256& key, std::uint64_t bytes) {
    const std::lock_guard lock(m_);
    sizes_.emplace(key, bytes);
}

std::optional<std::uint64_t> Findings::size(const Digest256& key) const {
    const std::lock_guard lock(m_);
    const auto it = sizes_.find(key);
    return it == sizes_.end() ? std::nullopt : std::optional(it->second);
}

std::uint64_t Findings::bytes() const {
    const std::lock_guard lock(m_);
    std::uint64_t n = 0;
    for (const auto& [_, o] : outputs_)
        for (const Made& m : o.made) {
            n += m.out.params.size();
            for (const Bytes& p : m.out.parts)
                n += p.size();
        }
    return n;
}

Decomposer::Decomposer(DecompositionSink& sink, std::vector<TransformRecord>& records,
                       const config::Profile& profile, std::string_view name,
                       std::optional<std::chrono::steady_clock::time_point> deadline, std::stop_token stop,
                       std::uint64_t item_size, unsigned threads, const OptimizerConfig* guard,
                       std::vector<SkippedCandidate>* skipped)
    : sink_(&sink), records_(records), profile_(profile), name_(name), deadline_(deadline),
      stop_(std::move(stop)), threads_(threads), guard_(guard), skipped_(skipped),
      budget_(decomposition_budget(profile, item_size)), limit_(profile.resources.max_nesting_depth),
      item_size_(item_size) {}

std::string Decomposer::memory_cap_text() const {
    const std::uint64_t configured =
        profile_.resources.max_memory_mib ? profile_.resources.max_memory_mib << 20 : std::uint64_t{2} << 30;
    return sysinfo::format_memory_cap(configured, profile_.resources.max_task_memory_mib << 20);
}

// PDF and old Office files hold page images and masks that inflate to dozens
// of times their size. Inflating such a stream saves at most its compressed
// size, and every inflated byte costs time and memory in both directions, so
// streams above this ratio stay compressed (0: no limit). The higher profiles
// pay more per byte; Balanced loses more by a stream left compressed.
std::uint32_t Decomposer::stream_inflation_limit() const {
    if (!document_)
        return 0;
    return profile_.optimization.analysis_depth >= 2 ? 48 : 100;
}

Result<std::uint64_t> Decomposer::put(const Bytes& data, const analysis::Classification& c,
                                      const Digest256* digest, std::uint32_t depth, const std::string& part,
                                      const Hint& hint) {
    if (depth == 0) {
        document_ = c.base_format == "pdf" || c.base_format == "ole";
        zip_ = c.base_format == "zip";
    }
    if (depth > 0 && document_ && !c.bulk && data.size() > kBulkBlock && data.size() / 4 > item_size_) {
        analysis::Classification bulk = c;
        bulk.bulk = true;
        return put(data, bulk, digest, depth, part, hint);
    }
    if (depth == 0 && (guard_ || reencode_))
        return item(data, c, digest, part, hint);
    // Parts identical to a stream stored earlier are shared, not decomposed
    // again (the item's own stream is looked up by the caller).
    std::optional<Digest256> own;
    if (depth > 0 && sink_->shares_parts()) {
        own = digest ? *digest : Blake3::hash(data);
        if (const auto id = sink_->find(*own, data.size(), c))
            return *id;
    }
    PACKER_TRY_ASSIGN(const std::uint64_t id, place(data, c, digest, depth, part, hint));
    if (own)
        sink_->remember(*own, data.size(), c, id);
    return id;
}

Result<std::uint64_t> Decomposer::place(const Bytes& data, const analysis::Classification& c,
                                        const Digest256* digest, std::uint32_t depth, const std::string& part,
                                        const Hint& hint) {
    // A depth rule matching this stream limits everything below it (e.g.
    // "type:zip -> depth:1" opens archives one level deep wherever they are).
    struct Restore {
        std::uint32_t& v;
        std::uint32_t old;
        ~Restore() { v = old; }
    } restore{limit_, limit_};
    if (const auto d = resolve_policy(profile_, {name_, &c}).depth_limit(profile_))
        limit_ = static_cast<std::uint32_t>(std::min<std::uint64_t>(limit_, std::uint64_t{depth} + *d));
    if (depth < limit_) {
        if (hint.boundaries && hint.boundaries->size() > 1) {
            PACKER_TRY_ASSIGN(const auto id,
                              split_substreams(data, *hint.boundaries, hint.substreams, digest, depth, part));
            if (id)
                return *id;
        }
        std::vector<std::string_view> extra_chain;
        std::vector<const StreamTransform*> cands = candidates(data, c, hint);
        for (std::size_t ci = 0; ci < cands.size(); ++ci) {
            const StreamTransform* tf = cands[ci];
            if (deadline_ && std::chrono::steady_clock::now() >= *deadline_) {
                TransformRecord rec = record(*tf, depth, part);
                rec.note =
                    "not attempted: the item's processing deadline (resources.item_deadline_seconds) passed";
                records_.push_back(std::move(rec));
                break;
            }
            const bool named = tf->info().key == hint.transform;
            std::vector<std::string_view> tail;
            if (named) {
                tail = hint.next_transforms;
            } else if (const auto it = std::find(hint.next_transforms.begin(), hint.next_transforms.end(),
                                                 tf->info().key);
                       it != hint.next_transforms.end()) {
                tail.assign(it + 1, hint.next_transforms.end());
            } else if (const auto it2 = std::find(extra_chain.begin(), extra_chain.end(), tf->info().key);
                       it2 != extra_chain.end()) {
                tail.assign(it2 + 1, extra_chain.end());
            }
            std::vector<std::string_view> fallback;
            PACKER_TRY_ASSIGN(const auto id,
                              attempt(*tf, data, digest, depth, part, named ? hint.context : ByteSpan{},
                                      named ? hint.ready : nullptr, tail, &fallback));
            if (id)
                return *id;
            if (!fallback.empty()) {
                extra_chain = std::move(fallback);
                for (const auto key : extra_chain) {
                    if (const StreamTransform* next_tf = hinted(key, data.size()))
                        if (std::find(cands.begin(), cands.end(), next_tf) == cands.end())
                            cands.push_back(next_tf);
                }
            }
        }
    }
    if (filled_)
        filled_->tell(static_cast<std::int64_t>(data.size()));
    return sink_->store(data, c);
}

Result<std::uint64_t> Decomposer::item(const Bytes& data, const analysis::Classification& c,
                                       const Digest256* digest, const std::string& part, const Hint& hint) {
    PACKER_TRY_ASSIGN(const auto kept, recorded(data, c, digest, part, hint, data));
    if (kept)
        return *kept;
    if (reencode_) {
        if (auto made = reencode_(decomposition_budget(profile_, data.size()))) {
            Reencoded r{std::move(*made), {}};
            r.digest = Blake3::hash(r.data);
            budget_ = decomposition_budget(profile_, r.data.size());
            const std::size_t from = records_.size();
            auto again = recorded(r.data, c, &r.digest, part, hint, data);
            for (std::size_t i = from; i < records_.size(); ++i)
                records_[i].note = std::format("re-encoded ({} -> {} bytes, fidelity content): {}",
                                               data.size(), r.data.size(), records_[i].note);
            if (!again)
                return std::unexpected(again.error());
            if (const auto& id = *again) {
                reencoded_ = std::move(r);
                return *id;
            }
        }
    }
    return sink_->store(data, c);
}

// The item is decomposed into a recording. When a transform applied and
// the stored parts it reaches total more than the item and a 64th (the
// transform expanded the data, as decompressing ones do), they are grouped
// by the solid lane each goes to, and each group and the item as it is are
// measured with the profile's chunk deduplication and block selection on a
// sample (estimate); the recording is written to the sink when the parts,
// with their index entries, are estimated smaller, else the item is stored
// as it is. The measurement of the parts is skipped when their raw size is
// already smaller than the item's estimate. Parts that do not expand the
// item are kept unmeasured: a block its codecs do not shrink is stored raw,
// so they take little more than the item at worst, and their gains across
// items in a solid block are beyond a per-item estimate. The exception is a
// transform whose parts are smaller only because its input was written
// wastefully (measure_parts).
// Without the guard, a recording a transform applied to is written as it
// is. `as_is` is what the item would be stored as instead (the item
// itself, or the original of a re-encoding, whose parts are always
// measured: a re-encoding is kept only when estimated smaller); nothing
// is written to the sink unless the recording is kept.
Result<std::optional<std::uint64_t>> Decomposer::recorded(const Bytes& data,
                                                          const analysis::Classification& c,
                                                          const Digest256* digest, const std::string& part,
                                                          const Hint& hint, const Bytes& as_is) {
    Recording rec(*sink_);
    const std::size_t first = records_.size();
    struct Restore {
        DecompositionSink*& v;
        DecompositionSink* old;
        ~Restore() { v = old; }
    } restore{sink_, sink_};
    sink_ = &rec;
    PACKER_TRY_ASSIGN(const std::uint64_t root, place(data, c, digest, 0, part, hint));
    sink_ = restore.old;
    if (!rec.nodes[static_cast<std::size_t>(root)].tf)
        return std::optional<std::uint64_t>{};
    if (!guard_)
        return rec.replay(root);

    std::vector<bool> reached(rec.nodes.size());
    for (std::vector<std::uint64_t> todo{root}; !todo.empty();) {
        const auto i = static_cast<std::size_t>(todo.back());
        todo.pop_back();
        if (reached[i])
            continue;
        reached[i] = true;
        todo.insert(todo.end(), rec.nodes[i].inputs.begin(), rec.nodes[i].inputs.end());
    }
    // Index entries in both index copies: a stored stream's descriptor and
    // its chunk's; a derived stream's descriptor with its digest, parameters,
    // and inputs.
    constexpr std::uint64_t kStored = std::uint64_t{2} * 11 + kChunkEntry;
    std::uint64_t parts = 0, raw = 0, pixels = 0;
    std::map<std::string, std::pair<BlockHint, std::vector<ByteSpan>>> lanes;
    for (std::size_t i = 0; i < rec.nodes.size(); ++i) {
        const auto& n = rec.nodes[i];
        if (!reached[i] || n.outside)
            continue;
        if (n.tf) {
            parts += 2 * (11 + 32 + n.params.size() + 5 * n.inputs.size());
            continue;
        }
        parts += kStored;
        raw += n.size;
        if (n.c.format == "pixels")
            pixels += n.size;
        BlockHint h = route_for(profile_, n.c, name_);
        const std::string key = h.key();
        auto& lane = lanes.try_emplace(key, std::move(h), std::vector<ByteSpan>{}).first->second;
        lane.first.add(n.c, n.size);
        lane.second.push_back(n.data);
    }
    const std::uint64_t extra_index = parts > kStored ? parts - kStored : 0;
    if (&as_is == &data && (for_dedup_ || (!measure_ && raw + extra_index <= data.size() + data.size() / 64)))
        return rec.replay(root);
    BlockHint own = route_for(profile_, c, name_);
    own.add(c, as_is.size());
    pixels_ = pixels > raw / 2;
    pictures_ = pixels > kGuardSample;
    // The members of a large ZIP file repeat each other, and the windows of the
    // small sample lie too far apart to show it (D-0112).
    const bool wide_mem_ok =
        guard_->codec_memory_budget == 0 || guard_->codec_memory_budget >= kWideGuardSample * 4;
    const std::uint64_t sample =
        zip_ && wide_mem_ok && raw > 4 * kGuardSample ? kWideGuardSample : kGuardSample;
    // When the parts are larger than the item, all of them have to be measured:
    // side by side then, with the item itself.
    std::map<std::string, TaskHandle<Measured>> ahead;
    if (threads_ > 1 && guard_->codec_memory_budget == 0 && parts + raw >= as_is.size() + kStored) {
        for (const auto& [key, lane] : lanes)
            ahead.emplace(key, spawn_task([this, &lane, sample] {
                              Measured m;
                              m.bytes = measure(lane.second, lane.first, sample, m.skipped);
                              return m;
                          }));
    }
    auto orig_res = estimate({ByteSpan(as_is)}, own, sample);
    if (!orig_res) {
        if (orig_res.error().code == ErrorCode::out_of_memory) {
            const std::string cap = memory_cap_text();
            if (skipped_)
                skipped_->push_back({"estimate", "transform guard", cap,
                                     std::format("skipped transform guard (out of memory, memory cap {}): {}",
                                                 cap, orig_res.error().message),
                                     std::nullopt, std::string(name_)});
            for (std::size_t i = first; i < records_.size(); ++i) {
                if (!records_[i].applied)
                    continue;
                records_[i].applied = false;
                records_[i].note = std::format("{}; not kept: out of memory (memory cap {}): {}",
                                               records_[i].note, cap, orig_res.error().message);
            }
            return std::optional<std::uint64_t>{};
        }
        return std::unexpected(orig_res.error());
    }
    const std::uint64_t base_parts = parts;
    const std::uint64_t original = *orig_res;
    std::uint64_t stored = original + kStored;
    if (parts + raw < stored) {
        parts += raw;
    } else {
        for (const auto& [key, lane] : lanes) {
            Result<std::uint64_t> e_res = std::uint64_t{0};
            if (const auto it = ahead.find(key); it != ahead.end()) {
                Measured m = it->second.get();
                if (skipped_)
                    std::ranges::move(m.skipped, std::back_inserter(*skipped_));
                e_res = std::move(m.bytes);
            } else {
                e_res = estimate(lane.second, lane.first, sample);
            }
            if (!e_res) {
                if (e_res.error().code == ErrorCode::out_of_memory) {
                    const std::string cap = memory_cap_text();
                    if (skipped_)
                        skipped_->push_back(
                            {"estimate", "transform guard", cap,
                             std::format("skipped transform guard (out of memory, memory cap {}): {}", cap,
                                         e_res.error().message),
                             std::nullopt, std::string(name_)});
                    for (std::size_t i = first; i < records_.size(); ++i) {
                        if (!records_[i].applied)
                            continue;
                        records_[i].applied = false;
                        records_[i].note = std::format("{}; not kept: out of memory (memory cap {}): {}",
                                                       records_[i].note, cap, e_res.error().message);
                    }
                    return std::optional<std::uint64_t>{};
                }
                return std::unexpected(e_res.error());
            }
            parts += *e_res;
        }
        // The inflated streams of a PDF or old Office file repeat each other, and
        // four windows of 256 KiB lie too far apart to show it. A narrow rejection
        // of one is measured again on 8 MiB.
        if (document_ && wide_mem_ok && parts >= stored && parts < stored * 2 && raw > 4 * kGuardSample) {
            const std::uint64_t wide = std::min(raw, kWideGuardSample);
            bool wide_ok = true;
            std::uint64_t wide_stored = stored;
            auto wo_res = estimate({ByteSpan(as_is)}, own, wide);
            if (!wo_res) {
                if (wo_res.error().code != ErrorCode::out_of_memory)
                    return std::unexpected(wo_res.error());
                wide_ok = false;
            } else {
                wide_stored = *wo_res + kStored;
            }
            std::uint64_t wide_parts = base_parts;
            if (wide_ok) {
                for (const auto& [key, lane] : lanes) {
                    auto e_res = estimate(lane.second, lane.first, wide);
                    if (!e_res) {
                        if (e_res.error().code != ErrorCode::out_of_memory)
                            return std::unexpected(e_res.error());
                        wide_ok = false;
                        break;
                    }
                    wide_parts += *e_res;
                }
            }
            if (wide_ok) {
                stored = wide_stored;
                parts = wide_parts;
            }
        }
    }
    if (parts < stored)
        return rec.replay(root);
    for (std::size_t i = first; i < records_.size(); ++i) {
        if (!records_[i].applied)
            continue;
        records_[i].applied = false;
        records_[i].note =
            std::format("{}; not kept: its parts would take about {} bytes, the stream as it is "
                        "about {}",
                        records_[i].note, parts, stored);
    }
    return std::optional<std::uint64_t>{};
}

// Bytes the profile's chunk deduplication and block selection give
// `pieces`, concatenated as a solid block holds them: the chunk
// descriptors of their repeats, and the payload of the rest, measured on
// guard_sample and scaled to its size. Above kGuardSample, methods slower than
// 2 MB/s are left out: they take longer than the decision is worth (D-0094).
// One picture of a file takes many times the bytes of another as large, so
// where there are pixels the sample is scaled by what zstd's fastest level
// makes of it and of the whole (D-0102).
Result<std::uint64_t> Decomposer::estimate(const std::vector<ByteSpan>& pieces, const BlockHint& hint,
                                           std::uint64_t sample_cap) const {
    std::vector<SkippedCandidate> skipped;
    auto bytes = measure(pieces, hint, sample_cap, skipped);
    if (skipped_)
        std::ranges::move(skipped, std::back_inserter(*skipped_));
    return bytes;
}

// What estimate does, for several threads at a time.
Result<std::uint64_t> Decomposer::measure(const std::vector<ByteSpan>& pieces, const BlockHint& hint,
                                          std::uint64_t sample_cap,
                                          std::vector<SkippedCandidate>& skipped) const {
    if (!filled_ && !used_)
        return measure_now(pieces, hint, sample_cap, skipped);
    const Digest256 key = size_key(pieces, hint, sample_cap, pixels_, pictures_);
    if (used_)
        if (const auto known = used_->size(key))
            return *known;
    auto bytes = measure_now(pieces, hint, sample_cap, skipped);
    if (filled_ && bytes && skipped.empty())
        filled_->keep_size(key, *bytes);
    return bytes;
}

Result<std::uint64_t> Decomposer::measure_now(const std::vector<ByteSpan>& pieces, const BlockHint& hint,
                                              std::uint64_t sample_cap,
                                              std::vector<SkippedCandidate>& skipped) const {
    const DedupSettings d = dedup_settings(profile_);
    std::uint64_t runs = 0;
    const std::vector<ByteSpan> kept = d.chunked() ? deduplicated(pieces, d, runs) : pieces;
    std::uint64_t total = 0;
    for (const ByteSpan p : kept)
        total += p.size();
    const std::uint64_t refs = runs * kChunkEntry;
    if (total == 0)
        return refs;
    Bytes sample;
    if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::transform_guard, name_, total))
        return make_error(ErrorCode::out_of_memory, "transform guard sample: out of memory");
    try {
        sample = guard_sample(kept, total, sample_cap);
    } catch (const std::bad_alloc&) {
        return make_error(ErrorCode::out_of_memory, "transform guard sample: out of memory");
    }
    OptimizerConfig cfg = *guard_;
    cfg.check_settings = false; // a few tenths of a percent decide nothing here
    if (sample_cap > kGuardSample || pixels_) {
        std::erase_if(cfg.candidates, [](const OptimizerConfig::Candidate& c) {
            return modeled_speed(c.method->info.key, c.params).encode_mbps < 2.0;
        });
        if (cfg.candidates.empty())
            cfg.candidates = guard_->candidates;
    }
    struct Encoders {
        const Findings* told;
        std::int64_t bytes;
        ~Encoders() {
            if (told)
                told->tell(-bytes);
        }
    } encoders{filled_, static_cast<std::int64_t>(estimate_block_encode_memory(cfg, hint, sample.size()))};
    if (filled_)
        filled_->tell(encoders.bytes);
    PACKER_TRY_ASSIGN(OptimizedBlock b, optimize_block(sample, hint, cfg, stop_));
    for (auto& s : b.skipped_candidates) {
        if (s.kind == "candidate" || s.kind == "codec")
            s.kind = "estimate";
        s.item = std::string(name_);
        skipped.push_back(std::move(s));
    }
    const std::uint64_t payload = std::min<std::uint64_t>(b.block.payload.size(), sample.size());
    if (pictures_ && total > sample.size()) {
        const std::uint64_t all = fast_size(kept, stop_), part = fast_size({ByteSpan(sample)}, stop_);
        if (all && part)
            return std::min(payload * all / part, total) + refs;
    }
    return payload * total / sample.size() + refs;
}

std::vector<const StreamTransform*>
Decomposer::candidates(const Bytes& data, const analysis::Classification& c, const Hint& hint) const {
    std::vector<const StreamTransform*> out;
    auto push = [&](std::string_view key) {
        if (const StreamTransform* tf = hinted(key, data.size()))
            if (std::find(out.begin(), out.end(), tf) == out.end())
                out.push_back(tf);
    };
    push(hint.transform);
    for (const auto k : hint.next_transforms)
        push(k);
    if (hint.remainder)
        return out;
    for (const auto* tf : stream_transform_candidates(profile_, c, name_, data.size()))
        if (std::find(out.begin(), out.end(), tf) == out.end())
            out.push_back(tf);
    return out;
}

// The transform a parent names, when it may run on `size` bytes.
const StreamTransform* Decomposer::hinted(std::string_view key, std::size_t size) const {
    if (key.empty() || size < kMinTransformInput || size > kMaxTransformInput ||
        !config::method_enabled(profile_, key))
        return nullptr;
    const auto* e = Registry::instance().find(key);
    return e && e->transform && e->availability == Availability::available ? e->transform : nullptr;
}

// Whether a separated piece would be worth its own stream: identification
// recommends a transform for it.
bool Decomposer::worth_separating(ByteSpan piece) const {
    if (piece.size() < kMinTransformInput || piece.size() > kMaxTransformInput)
        return false;
    const ByteSpan head = piece.first(std::min(piece.size(), analysis::kBase64HeadBytes));
    return !stream_transform_candidates(profile_, analysis::classify(head, piece.size(), {}), name_,
                                        piece.size())
                .empty();
}

// Whether parts produced at `depth` can still be transformed: splitting a
// container is worthwhile only for its pieces' transformations.
bool Decomposer::room_below(std::uint32_t depth) const {
    return depth + 2 <= limit_;
}

TransformRecord Decomposer::record(const StreamTransform& tf, std::uint32_t depth,
                                   const std::string& part) const {
    TransformRecord rec;
    rec.item = std::string(name_);
    rec.part = part;
    rec.depth = depth + 1;
    rec.method = std::string(tf.info().key);
    return rec;
}

// Separates the sub-streams worth transforming (container-split with the
// boundaries and hints the parent reported); nothing when none is. A hinted
// sub-stream is separated when its transform applies to it, and its part
// then uses that transform's output.
Result<std::optional<std::uint64_t>>
Decomposer::split_substreams(const Bytes& data, const std::vector<std::uint64_t>& at,
                             const std::vector<const PartHint*>& hints, const Digest256* digest,
                             std::uint32_t depth, const std::string& part) {
    const StreamTransform& tf = transforms::container_split();
    if (!config::method_enabled(profile_, tf.info().key) || !room_below(depth))
        return std::optional<std::uint64_t>{};
    std::vector<transforms::Piece> pieces;
    std::vector<const PartHint*> piece_hints;
    std::vector<std::optional<Findings::Made>> ready(1); // none for the skeleton
    for (std::size_t k = 0; k < at.size(); ++k) {
        const std::uint64_t lo = at[k], hi = k + 1 < at.size() ? at[k + 1] : data.size();
        if (lo >= hi || hi > data.size())
            continue;
        const ByteSpan piece =
            ByteSpan(data).subspan(static_cast<std::size_t>(lo), static_cast<std::size_t>(hi - lo));
        const PartHint* h = nullptr;
        for (const PartHint* ph : hints)
            if (ph->offset == lo)
                h = ph;
        std::optional<Findings::Made> pre;
        if (const StreamTransform* named = h ? hinted(h->transform, piece.size()) : nullptr) {
            TransformRecord rec = record(*named, depth, part);
            PACKER_TRY_ASSIGN(pre, run(*named, piece, h->context, rec));
            if (!pre) {
                rec.note += std::format(" (the sub-stream at byte {})", lo);
                records_.push_back(std::move(rec));
            }
        }
        if (pre || worth_separating(piece)) {
            pieces.push_back({lo, hi - lo});
            piece_hints.push_back(pre ? h : nullptr);
            ready.push_back(std::move(pre));
        }
    }
    if (pieces.empty())
        return std::optional<std::uint64_t>{};
    PACKER_TRY_ASSIGN(TransformOutput out, transforms::container_split_output(data, pieces));
    out.note = std::format("nested streams: {}", out.note);
    // Separated pieces keep their hints; pieces beyond the parameter limit
    // stay in the skeleton.
    for (std::size_t j = 0; j < piece_hints.size() && j + 1 < out.parts.size(); ++j)
        if (piece_hints[j])
            out.hints.push_back({j + 1, 0, piece_hints[j]->transform, piece_hints[j]->context});
    Findings::Made made{std::move(out)};
    auto id = apply(tf, data, made, digest, depth, part, {}, &ready);
    for (auto& r : ready)
        if (r && r->key)
            keep(std::move(*r));
    return id;
}

// Runs `tf` forward on `data`; without an output, `rec` says why.
Result<std::optional<Findings::Made>> Decomposer::run(const StreamTransform& tf, ByteSpan data,
                                                      ByteSpan context, TransformRecord& rec,
                                                      Findings::Outputs* sections) const {
    constexpr std::string_view kNothing =
        "not applied: the transform found nothing to rebuild or store more compactly";
    if (budget_ == 0) {
        rec.note = "not applied: the item's decomposition budget is used up (resources.max_expansion_ratio, "
                   "max_expanded_mib)";
        return std::optional<Findings::Made>{};
    }
    TransformContext tc;
    tc.stop = stop_;
    tc.max_expansion = budget_;
    tc.threads = threads_;
    tc.hint = context;
    tc.deadline = deadline_;
    tc.max_stream_inflation = stream_inflation_limit();
    std::optional<Digest256> key;
    if (filled_ || used_)
        key = output_key(tf, data, tc, sections != nullptr);
    if (used_)
        if (auto known = used_->take(*key)) {
            if (!known->sections.empty()) {
                *sections = std::move(*known);
                return std::optional<Findings::Made>{};
            }
            if (!known->made.empty())
                return std::move(known->made.front());
            rec.note = kNothing;
            return std::optional<Findings::Made>{};
        }
    std::vector<transforms::DeflateSection> cut;
    Result<std::optional<TransformOutput>> r = make_error(ErrorCode::internal, "transform not run");
    if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::transform_forward, tf.info().key,
                                             data.size())) {
        r = make_error(ErrorCode::out_of_memory, std::string(tf.info().key) + ": out of memory");
    } else {
        try {
            r = sections && &tf == &transforms::deflate_rebuild()
                    ? transforms::deflate_rebuild_sections(data, tc, cut)
                    : tf.forward(data, tc);
        } catch (const std::bad_alloc&) {
            r = make_error(ErrorCode::out_of_memory, std::string(tf.info().key) + ": out of memory");
        }
    }
    if (!r && r.error().code == ErrorCode::cancelled)
        return std::unexpected(r.error());
    if (!r && r.error().code == ErrorCode::out_of_memory) {
        const std::string cap = memory_cap_text();
        rec.note = std::format("not applied: out of memory (memory cap {}): {}", cap, r.error().message);
        if (skipped_)
            skipped_->push_back({"transform", std::string(tf.info().key), cap,
                                 std::format("skipped transform {} (out of memory, memory cap {}): {}",
                                             tf.info().key, cap, r.error().message),
                                 std::nullopt, std::string(name_)});
    } else if (!r)
        rec.note = "not applied: " + r.error().message;
    else if (!*r && deadline_ && std::chrono::steady_clock::now() >= *deadline_)
        rec.note = "not applied: the item's processing deadline (resources.item_deadline_seconds) passed";
    else if (!*r && cut.empty()) {
        rec.note = kNothing;
        if (filled_)
            filled_->keep(*key, {});
    } else if (*r) {
        return Findings::Made{std::move(**r), false, filled_ ? key : std::nullopt};
    }
    for (auto& s : cut) {
        sections->sections.push_back({s.offset, s.length});
        sections->made.push_back({std::move(s.out), false, filled_ ? key : std::nullopt});
    }
    return std::optional<Findings::Made>{};
}

Result<std::optional<std::uint64_t>> Decomposer::attempt(const StreamTransform& tf, const Bytes& data,
                                                         const Digest256* digest, std::uint32_t depth,
                                                         const std::string& part, ByteSpan context,
                                                         Findings::Made* ready,
                                                         std::span<const std::string_view> next_hints,
                                                         std::vector<std::string_view>* fallback_hints) {
    std::vector<std::string_view> skeleton_hints(next_hints.begin(), next_hints.end());
    std::optional<Findings::Made> out;
    TransformRecord rec = record(tf, depth, part);
    if (&tf == &transforms::container_split()) {
        // Only pieces with a transform to try are separated; without any,
        // splitting would change nothing but the layout. Pieces separated for
        // sharing with identical streams (ar members) need neither.
        TransformContext lctx;
        lctx.stop = stop_;
        lctx.deadline = deadline_;
        const auto layout = transforms::container_layout(data, &lctx);
        auto collect_skel = [&] {
            std::vector<std::string_view> sk = layout->skeleton_transforms;
            if (sk.empty() && layout->deflated_entries)
                sk.push_back("deflate-rebuild");
            return sk;
        };
        if (!layout) {
            rec.note = "not applied: no container the transform can split";
        } else if (layout->pieces.empty()) {
            rec.note = std::format("not applied: the {} holds no stored members to separate", layout->kind);
            if (fallback_hints)
                *fallback_hints = collect_skel();
        } else if (layout->for_deduplication) {
            for_dedup_ = true;
            PACKER_TRY_ASSIGN(TransformOutput o, transforms::container_split_output(data, layout->pieces));
            o.note = layout->kind + ": " + o.note;
            out = Findings::Made{std::move(o)};
        } else if (!room_below(depth)) {
            rec.note =
                "not applied: the nesting depth limit (resources.max_nesting_depth) leaves no level to "
                "transform its pieces";
        } else {
            std::vector<transforms::Piece> pieces;
            for (const auto& pc : layout->pieces)
                if (worth_separating(ByteSpan(data).subspan(static_cast<std::size_t>(pc.offset),
                                                            static_cast<std::size_t>(pc.length))))
                    pieces.push_back(pc);
            if (pieces.empty()) {
                rec.note = std::format("not applied: none of the {} {} pieces has a transformation to try",
                                       layout->pieces.size(), layout->kind);
                if (fallback_hints)
                    *fallback_hints = collect_skel();
            } else {
                PACKER_TRY_ASSIGN(TransformOutput o, transforms::container_split_output(data, pieces));
                o.note = layout->kind + ": " + o.note;
                out = Findings::Made{std::move(o)};
                skeleton_hints = collect_skel();
            }
        }
    } else if (ready) {
        out = std::move(*ready);
    } else {
        Findings::Outputs sections;
        const bool can_cut =
            room_below(depth) && config::method_enabled(profile_, transforms::container_split().info().key);
        PACKER_TRY_ASSIGN(out, run(tf, data, context, rec, can_cut ? &sections : nullptr));
        if (!sections.sections.empty())
            return apply_sections(data, sections, digest, depth, part);
    }
    if (!out) {
        records_.push_back(std::move(rec));
        return std::optional<std::uint64_t>{};
    }
    auto id = apply(tf, data, *out, digest, depth, part, skeleton_hints);
    if (ready && ready->key) // the caller keeps it
        *ready = std::move(*out);
    else if (out->key)
        keep(std::move(*out));
    return id;
}

void Decomposer::keep(Findings::Made made) {
    const Digest256 key = *made.key;
    Findings::Outputs o;
    o.made.push_back(std::move(made)); // a list of initializers would copy it
    filled_->keep(key, std::move(o));
}

// Separates sections of more DEFLATE streams than one stream table holds: the
// first stays as the skeleton, and each is rebuilt from its own output.
Result<std::optional<std::uint64_t>> Decomposer::apply_sections(const Bytes& data,
                                                                Findings::Outputs& sections,
                                                                const Digest256* digest, std::uint32_t depth,
                                                                const std::string& part) {
    constexpr std::string_view kRebuild = "deflate-rebuild";
    const std::vector<transforms::Piece> pieces(sections.sections.begin() + 1, sections.sections.end());
    const std::optional<Digest256> key = sections.made.front().key;
    std::vector<std::optional<Findings::Made>> ready(std::make_move_iterator(sections.made.begin()),
                                                     std::make_move_iterator(sections.made.end()));
    PACKER_TRY_ASSIGN(TransformOutput out, transforms::container_split_output(data, pieces));
    out.note = std::format("DEFLATE streams in {} sections: {}", ready.size(), out.note);
    for (std::size_t j = 1; j < out.parts.size(); ++j)
        out.hints.push_back({j, 0, std::string(kRebuild), {}});
    Findings::Made made{std::move(out)};
    auto id = apply(transforms::container_split(), data, made, digest, depth, part, std::span(&kRebuild, 1),
                    &ready);
    if (key) {
        sections.made.clear();
        for (auto& r : ready)
            if (r)
                sections.made.push_back(std::move(*r));
        filled_->keep(*key, std::move(sections));
    }
    return id;
}

// Verifies `made` against `data` and, when it reproduces it within the
// budget, stores the parts (each decomposed further) and the derived stream
// over them.
Result<std::optional<std::uint64_t>> Decomposer::apply(const StreamTransform& tf, const Bytes& data,
                                                       Findings::Made& made, const Digest256* digest,
                                                       std::uint32_t depth, const std::string& part,
                                                       std::span<const std::string_view> skeleton_hints,
                                                       std::vector<std::optional<Findings::Made>>* ready) {
    const TransformOutput& out = made.out;
    TransformRecord rec = record(tf, depth, part);
    std::uint64_t total = 0;
    for (const auto& p : out.parts)
        total += p.size();
    if (total > budget_) {
        rec.note = std::format("not applied: its parts ({} bytes) exceed the item's remaining decomposition "
                               "budget ({} bytes; resources.max_expansion_ratio, max_expanded_mib)",
                               total, budget_);
        records_.push_back(std::move(rec));
        return std::optional<std::uint64_t>{};
    }
    if (filled_)
        filled_->tell(static_cast<std::int64_t>(total));
    Result<bool> back = true;
    if (!made.proven) {
        TransformContext tc;
        tc.stop = stop_;
        tc.threads = threads_;
        const std::vector<ByteSpan> spans(out.parts.begin(), out.parts.end());
        if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::transform_inverse,
                                                 tf.info().key, data.size())) {
            back = make_error(ErrorCode::out_of_memory, std::string(tf.info().key) + ": out of memory");
        } else {
            try {
                back = tf.inverse(spans, out.params, data.size(), tc).transform([&](const Bytes& b) {
                    return b == data;
                });
            } catch (const std::bad_alloc&) {
                back = make_error(ErrorCode::out_of_memory, std::string(tf.info().key) + ": out of memory");
            }
        }
    }
    if (!back && back.error().code == ErrorCode::cancelled)
        return std::unexpected(back.error());
    if (!back && back.error().code == ErrorCode::out_of_memory) {
        const std::string cap = memory_cap_text();
        rec.note = std::format("not applied: out of memory (memory cap {}): {}", cap, back.error().message);
        if (skipped_)
            skipped_->push_back({"transform", std::string(tf.info().key), cap,
                                 std::format("skipped transform {} (out of memory, memory cap {}): {}",
                                             tf.info().key, cap, back.error().message),
                                 std::nullopt, std::string(name_)});
        records_.push_back(std::move(rec));
        return std::optional<std::uint64_t>{};
    }
    if (!back || !*back) {
        rec.note = "not applied: the inverse did not reproduce the stream" +
                   (back ? std::string() : ": " + back.error().message);
        records_.push_back(std::move(rec));
        return std::optional<std::uint64_t>{};
    }
    made.proven = true;
    budget_ -= total;
    measure_ = measure_ || out.measure_parts;
    rec.applied = true;
    rec.note = out.note;
    records_.push_back(std::move(rec));
    std::vector<std::uint64_t> inputs;
    for (std::size_t i = 0; i < out.parts.size(); ++i) {
        Hint h;
        h.remainder = i == 0 || out.terminal_parts;
        if (i == 0 && !skeleton_hints.empty()) {
            h.transform = skeleton_hints.front();
            h.next_transforms.assign(skeleton_hints.begin() + 1, skeleton_hints.end());
        }
        if (ready && i < ready->size()) {
            if (auto& item = (*ready)[i])
                h.ready = &*item;
        }
        if (i < out.part_boundaries.size())
            h.boundaries = &out.part_boundaries[i];
        const bool split = h.boundaries && h.boundaries->size() > 1;
        for (const PartHint& ph : out.hints) {
            if (ph.part != i)
                continue;
            if (split) {
                h.substreams.push_back(&ph);
            } else if (ph.offset == 0) {
                h.transform = ph.transform;
                h.context = ph.context;
            }
        }
        const std::string sub = part.empty() ? std::to_string(i + 1) : part + "/" + std::to_string(i + 1);
        analysis::Classification c =
            out.pixels == i ? analysis::pixel_classification() : classify_part(out.parts[i]);
        if (out.columns == i)
            c.format = c.base_format = "columns";
        else if (i > 0 && c.format == "unknown" && as_string_view(data).starts_with("wOFF"))
            c.format = c.base_format = "font"; // the tables of a web font
        PACKER_TRY_ASSIGN(const std::uint64_t id, put(out.parts[i], c, nullptr, depth + 1, sub, h));
        inputs.push_back(id);
    }
    PACKER_TRY_ASSIGN(const std::uint64_t id, sink_->derive(tf, out.params, std::move(inputs), data.size(),
                                                            digest ? *digest : Blake3::hash(data)));
    return std::optional<std::uint64_t>(id);
}

std::string decomposition_key(const config::Profile& p) {
    config::Profile k = p;
    k.name.clear();
    k.description.clear();
    k.builtin = false;
    return config::profile_to_json(k);
}

} // namespace packer::engine
