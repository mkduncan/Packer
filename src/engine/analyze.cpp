#include "engine/analyze.hpp"

#include "archive/codec.hpp"
#include "archive/writer.hpp"
#include "core/async.hpp"
#include "core/hash.hpp"
#include "core/unicode.hpp"
#include "engine/create.hpp"
#include "engine/decompose.hpp"
#include "engine/dedup.hpp"
#include "engine/dictionary.hpp"
#include "engine/policy.hpp"
#include "filesystem/file.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>

namespace packer::engine {

namespace {

using Clock = std::chrono::steady_clock;
using archive::EntryType;

constexpr std::uint64_t kExactLimit = 128u << 10;   // duplicate keys cover the whole content up to here
constexpr std::uint64_t kEdge = 64u << 10;          // head and tail hashed for larger files
constexpr std::uint64_t kMinShare = 4u << 20;       // smallest per-lane sample budget
constexpr std::uint64_t kMinSampleBlock = 1u << 20; // smallest sample block (or the solid block, if smaller)
constexpr std::uint64_t kSubBlockSamples = 8; // target sample count when samples are smaller than blocks
constexpr std::uint64_t kMaxSamplesPerLane = 64;

std::string size_text(std::uint64_t b) {
    if (b >= (1ull << 30))
        return std::format("{:.1f} GiB", static_cast<double>(b) / (1ull << 30));
    if (b >= (1ull << 20))
        return std::format("{:.1f} MiB", static_cast<double>(b) / (1ull << 20));
    if (b >= 1024)
        return std::format("{:.1f} KiB", static_cast<double>(b) / 1024);
    return std::format("{} B", b);
}

struct Stream {
    std::filesystem::path source;
    std::string path; // relative to the inputs, '/'-separated; alternate streams as path:name
    std::string name; // the name create matches format rules against
    std::uint64_t size = 0;
    std::size_t entry = 0;
    bool alt = false;
    bool readable = true;
    bool hardlink = false; // a further name of a file counted earlier: stored once
    std::size_t link_first = 0;
    analysis::Classification c;
    Digest256 key{}; // size, head, and tail (whole content up to kExactLimit)
    // Decomposition parts (per profile view): content held in memory, no
    // entry of its own; the stream they came from lists them, and its tree
    // gives the derived streams over them.
    std::shared_ptr<const Bytes> data;
    bool part = false;
    std::vector<std::size_t> parts; // the tree's stored nodes, in tree order
    const struct Decomposed* tree = nullptr;
    std::optional<Digest256> digest; // known for parts
    // Whole-file deduplication (per profile view): an identical earlier
    // stream this one shares instead of being stored.
    std::size_t shared_with = ~std::size_t{0};
    bool shared() const noexcept { return shared_with != ~std::size_t{0}; }
};

// A stream's decomposition under one profile's settings, as create would
// store it: the nodes in the order create writes them, the stream last.
struct Decomposed {
    struct Node {
        const StreamTransform* tf = nullptr; // null: stored as it is
        std::shared_ptr<const Bytes> data;   // stored nodes
        analysis::Classification c;
        std::uint64_t size = 0;
        Digest256 digest{};
        Bytes params;
        std::vector<std::size_t> inputs; // node indices
    };
    std::vector<Node> nodes;
};

class EstimateSink final : public DecompositionSink {
public:
    explicit EstimateSink(Decomposed& d) : d_(d) {}

    Result<std::uint64_t> store(const Bytes& data, const analysis::Classification& c) override {
        Decomposed::Node n;
        n.data = std::make_shared<const Bytes>(data);
        n.c = c;
        n.size = data.size();
        n.digest = Blake3::hash(data);
        d_.nodes.push_back(std::move(n));
        return d_.nodes.size() - 1;
    }

    Result<std::uint64_t> derive(const StreamTransform& tf, Bytes params, std::vector<std::uint64_t> inputs,
                                 std::uint64_t size, const Digest256& digest) override {
        Decomposed::Node n;
        n.tf = &tf;
        n.size = size;
        n.digest = digest;
        n.params = std::move(params);
        n.inputs.assign(inputs.begin(), inputs.end());
        d_.nodes.push_back(std::move(n));
        return d_.nodes.size() - 1;
    }

private:
    Decomposed& d_;
};

// Decompositions per stream, keyed by decomposition_key.
using Decompositions = std::map<std::size_t, std::map<std::string, std::shared_ptr<const Decomposed>>>;

// Classifies one stream from its head and computes its duplicate key.
Result<fs::FileStamp> inspect(Stream& s) {
    PACKER_TRY_ASSIGN(fs::InputFile f, fs::InputFile::open(s.source));
    PACKER_TRY_ASSIGN(const fs::FileStamp st, f.stamp());
    s.size = st.size;
    Bytes head(static_cast<std::size_t>(s.size <= kExactLimit ? s.size : kEdge));
    PACKER_TRY_ASSIGN(const std::size_t got, f.read_at(0, MutableByteSpan(head)));
    head.resize(got);
    s.c = analysis::classify(head, s.size, s.name);
    if (s.c.text_content && head.size() < s.size) {
        // As much as create sees of it, for the Base64 in it.
        Bytes more(static_cast<std::size_t>(std::min<std::uint64_t>(s.size, analysis::kBase64HeadBytes)));
        PACKER_TRY_ASSIGN(const std::size_t n, f.read_at(0, MutableByteSpan(more)));
        s.c = analysis::classify(ByteSpan(more).first(n), s.size, s.name);
    }
    Blake3 h;
    h.update(ByteSpan(reinterpret_cast<const std::uint8_t*>(&s.size), sizeof s.size));
    h.update(head);
    if (s.size > kExactLimit) {
        Bytes tail(static_cast<std::size_t>(kEdge));
        PACKER_TRY_ASSIGN(const std::size_t t, f.read_at(s.size - kEdge, MutableByteSpan(tail)));
        h.update(ByteSpan(tail).first(t));
    }
    s.key = h.finalize();
    return st;
}

struct Lane {
    BlockHint hint;
    std::vector<std::size_t> members;  // streams in archive order
    std::vector<std::uint64_t> starts; // lane offset of each member
    std::uint64_t bytes = 0;
    double heuristic = 0;         // sum of classification ratio x size
    std::uint64_t block_base = 0; // first block id in the index model
    std::uint64_t block = 0;      // raw bytes per block
};

struct Sample {
    std::string lane;
    std::uint64_t offset = 0, length = 0;
    bool real_size = false; // as large as the lane's real blocks
};

struct SampleResult {
    bool ok = false;
    std::uint64_t raw = 0, stored = 0, on_disk = 0;
    double seconds = 0;              // measured optimizer time for the sample block
    double decode_seconds = 0;       // modeled
    std::uint64_t decode_memory = 0; // at the real block size
    std::string method;
    BlockDecision decision;
    std::optional<archive::BlockDesc> block_desc;
    std::uint64_t runs = 0; // chunk descriptors referencing repeats removed from the sample
};

// Reads lane bytes [off, off+len) from the member files; `starts` receives
// the offsets in the result where each stream (or the first one's rest) begins.
Result<Bytes> read_range(const Lane& L, const std::vector<Stream>& streams, std::uint64_t off,
                         std::uint64_t len, BlockHint& hint, std::vector<std::uint64_t>& starts,
                         const std::stop_token& stop) {
    Bytes out;
    out.reserve(static_cast<std::size_t>(len));
    std::size_t i =
        static_cast<std::size_t>(std::upper_bound(L.starts.begin(), L.starts.end(), off) - L.starts.begin()) -
        1;
    while (len && i < L.members.size()) {
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        starts.push_back(out.size());
        const Stream& s = streams[L.members[i]];
        const std::uint64_t within = off - L.starts[i];
        const std::uint64_t take = std::min(len, s.size - within);
        if (s.data) {
            out.insert(out.end(), s.data->begin() + static_cast<std::ptrdiff_t>(within),
                       s.data->begin() + static_cast<std::ptrdiff_t>(within + take));
            hint.add(s.c, take);
            off += take;
            len -= take;
            ++i;
            continue;
        }
        PACKER_TRY_ASSIGN(fs::InputFile f, fs::InputFile::open(s.source));
        const std::size_t at = out.size();
        out.resize(at + take);
        std::uint64_t done = 0;
        while (done < take) {
            PACKER_TRY_ASSIGN(const std::size_t got,
                              f.read_at(within + done, MutableByteSpan(out).subspan(at + done, take - done)));
            if (got == 0)
                break; // the file shrank since it was inspected
            done += got;
        }
        out.resize(at + done);
        hint.add(s.c, done);
        off += take;
        len -= take;
        ++i;
    }
    return out;
}

struct Timed {
    OptimizedBlock block;
    double seconds = 0;
};

// Modeled optimizer work for a block of `size` bytes with the same content as
// the sample the decision was made on (the candidates' modeled seconds are
// for the sample's size). It follows the optimizer's stages: every sampled
// candidate is tried on a slice of at most 1 MiB (the whole block when it
// is that small, and then the trial is also the full result); the
// `max_full` best are compressed in full; the chosen one is decoded once.
double modeled_work(const BlockDecision& d, std::uint64_t size, std::uint32_t max_full) {
    if (d.raw_size == 0)
        return 0;
    constexpr std::uint64_t kSlice = 1u << 20;
    const double f = static_cast<double>(size) / static_cast<double>(d.raw_size);
    std::vector<std::pair<double, double>> sampled; // score, modeled encode seconds
    double full_only = 0, decode = 0;
    for (const auto& c : d.candidates) {
        if (c.sample_in)
            sampled.emplace_back(c.score, c.encode_seconds);
        else if (c.measured)
            full_only += c.encode_seconds;
        if (c.stage == "selected")
            decode = c.decode_seconds;
    }
    double w = (full_only + decode) * f;
    if (size <= kSlice) {
        for (const auto& [score, enc] : sampled)
            w += enc * f;
        return w;
    }
    std::sort(sampled.begin(), sampled.end());
    const double slice = static_cast<double>(kSlice) / static_cast<double>(d.raw_size);
    for (std::size_t i = 0; i < sampled.size(); ++i)
        w += sampled[i].second * (slice + (i < max_full ? f : 0.0));
    return w;
}

SampleResult summarize(Timed& t, std::uint64_t real_block) {
    SampleResult r;
    r.ok = true;
    const BlockDecision& d = t.block.decision;
    r.raw = d.raw_size;
    r.stored = d.stored_cost;
    r.on_disk = archive::kBlockHeaderSize + t.block.block.payload.size();
    archive::BlockDesc bd;
    bd.stored_size = t.block.block.payload.size();
    bd.raw_size = t.block.block.raw_size;
    bd.decode_memory = t.block.block.decode_memory;
    bd.stages = t.block.block.stages;
    r.block_desc = std::move(bd);
    r.seconds = t.seconds;
    const auto& reg = Registry::instance();
    for (const auto& st : t.block.block.stages) {
        const MethodEntry* e = reg.find(st.method.id);
        if (!e || !e->block)
            continue;
        auto params = parse_params(e->info, st.params, st.method.version);
        if (!params)
            continue;
        const SpeedModel sp = modeled_speed(e->info.key, *params);
        r.decode_seconds += static_cast<double>(d.raw_size) / 1e6 / sp.decode_mbps;
        r.decode_memory = std::max(r.decode_memory, e->block->decode_memory(*params, real_block));
    }
    r.method = chosen_text(d);
    r.decision = d;
    return r;
}

// Splitmix64: stand-in digests for the index model (real digests are
// incompressible, and the index record is compressed).
struct Filler {
    std::uint64_t x = 0x9e3779b97f4a7c15ull;
    Digest256 next() {
        Digest256 d{};
        for (std::size_t i = 0; i < d.size(); i += 8) {
            std::uint64_t z = (x += 0x9e3779b97f4a7c15ull);
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
            z ^= z >> 31;
            for (std::size_t k = 0; k < 8; ++k)
                d[i + k] = static_cast<std::uint8_t>(z >> (8 * k));
        }
        return d;
    }
};

// Archive bytes besides the blocks: header, trailer, and both index copies,
// from an index built like create builds it (entries with their captured
// metadata, streams, chunks split at the lanes' block boundaries, and the
// block descriptors of exact lanes so they are compressed inside the index
// record rather than counted uncompressed by block_overhead()). Block
// descriptors for sampled (non-exact) lanes stay in each block's stored cost.
// `extra_chunks`: chunk descriptors added by chunk deduplication (repeat
// runs and the new-bytes chunks that follow them, two per run).
struct Overhead {
    std::uint64_t bytes = 0;
    // A repeat run splits the stream holding it and the stream it repeats
    // into several chunks; where such a stream is a file's, the file's digest
    // is no longer implied and is stored (D-0063). Which streams the runs
    // fall in is not modeled: up to two implied digests per run, in every
    // index copy.
    std::uint64_t split_digests = 0;
};

Overhead fixed_overhead(const fs::ScanResult& scan, const std::vector<Stream>& streams,
                        const std::map<std::string, Lane>& lanes,
                        std::span<const archive::BlockDesc> exact_blocks, std::uint64_t block_size,
                        std::uint64_t extra_chunks, const config::Profile& p, bool shares_streams) {
    archive::Index x;
    x.writer = writer_text(config::same_as_builtin(p));
    x.optional_features = p.verification.redundant_index ? archive::optional_feature::redundant_index : 0;
    struct Where {
        std::uint64_t offset = 0, block_base = 0, block = 0;
    };
    std::map<std::size_t, Where> where;
    for (const auto& [key, L] : lanes)
        for (std::size_t j = 0; j < L.members.size(); ++j)
            where[L.members[j]] = {L.starts[j], L.block_base, L.block};
    Filler fill;
    // A stream held in one chunk has the chunk's digest (the compressed index
    // stores it twice), and every empty stream has the same digest.
    const Digest256 empty = fill.next();
    std::vector<Digest256> digest(streams.size());
    std::vector<std::uint64_t> file_stream(scan.entries.size(), ~0ull);
    std::vector<std::vector<std::pair<std::size_t, std::uint64_t>>> alt(
        scan.entries.size()); // stream idx, id
    std::vector<std::size_t> link_of(scan.entries.size(), ~std::size_t{0});
    std::vector<std::uint64_t> id_of(streams.size(),
                                     ~0ull); // index stream id of each stored or shared stream
    // Stored-stream descriptor with chunks split at the lane's block boundaries.
    auto stored = [&](std::size_t i) {
        const Stream& s = streams[i];
        if (s.shared()) {
            digest[i] = digest[s.shared_with];
            return id_of[s.shared_with];
        }
        archive::StreamDesc sd;
        sd.size = s.size;
        digest[i] = s.digest ? *s.digest : s.size ? fill.next() : empty;
        if (auto it = where.find(i); it != where.end() && s.size) {
            const std::uint64_t first = x.chunks.size();
            const std::uint64_t block = it->second.block;
            std::uint64_t pos = it->second.offset, left = s.size;
            while (left) {
                const std::uint64_t in = pos % block;
                const std::uint64_t take = std::min(left, block - in);
                x.chunks.push_back({it->second.block_base + pos / block, in, take, fill.next()});
                pos += take;
                left -= take;
            }
            sd.chunks.push_back({first, x.chunks.size() - first});
            if (x.chunks.size() - first == 1)
                x.chunks.back().digest = digest[i];
        }
        x.streams.push_back(std::move(sd));
        id_of[i] = x.streams.size() - 1;
        return id_of[i];
    };
    using DerivedKey =
        std::tuple<std::uint64_t, Digest256, std::uint16_t, std::uint16_t, Bytes, std::vector<std::uint64_t>>;
    std::map<DerivedKey, std::uint64_t> derived_first;
    for (std::size_t i = 0; i < streams.size(); ++i) {
        const Stream& s = streams[i];
        if (!s.readable || s.part)
            continue;
        if (s.hardlink) {
            link_of[s.entry] = s.link_first;
            continue;
        }
        std::uint64_t id = 0;
        if (!s.tree) {
            id = stored(i);
        } else {
            std::vector<std::uint64_t> ids(s.tree->nodes.size());
            std::size_t leaf = 0;
            for (std::size_t k = 0; k < s.tree->nodes.size(); ++k) {
                const auto& n = s.tree->nodes[k];
                if (!n.tf) {
                    ids[k] = stored(s.parts[leaf++]);
                    continue;
                }
                archive::StreamDesc d;
                d.kind = archive::StreamKind::derived;
                d.size = n.size;
                d.method = {n.tf->info().id, n.tf->info().version};
                d.params = n.params;
                for (const std::size_t in : n.inputs)
                    d.inputs.push_back(ids[in]);
                d.digest = n.digest;
                if (shares_streams && k + 1 < s.tree->nodes.size()) {
                    const auto [dit, ins] = derived_first.try_emplace(
                        DerivedKey{d.size, d.digest, d.method.id, d.method.version, d.params, d.inputs},
                        x.streams.size());
                    if (!ins) {
                        ids[k] = dit->second;
                        continue;
                    }
                }
                ids[k] = x.streams.size();
                x.streams.push_back(std::move(d));
            }
            id = ids.back();
            digest[i] = x.streams[id].digest;
            id_of[i] = id;
        }
        if (s.alt)
            alt[s.entry].emplace_back(i, id);
        else
            file_stream[s.entry] = id;
    }
    std::vector<std::size_t> file_index(scan.entries.size(), ~std::size_t{0});
    for (std::size_t i = 0; i < streams.size(); ++i)
        if (!streams[i].alt)
            file_index[streams[i].entry] = i;
    for (std::size_t i = 0; i < scan.entries.size(); ++i) {
        archive::Entry e = scan.entries[i].entry;
        if (e.type == EntryType::file) {
            if (link_of[i] != ~std::size_t{0}) {
                e.type = EntryType::hardlink;
                e.hardlink_target = link_of[i];
                e.size = 0;
            } else if (file_stream[i] == ~0ull) {
                continue; // unreadable: skipped by create
            } else {
                e.stream = file_stream[i];
                e.digest = digest[file_index[i]];
            }
        }
        for (const auto& [si, id] : alt[i])
            e.meta.alt_streams.push_back(
                {streams[si].path.substr(streams[si].path.rfind(':') + 1), streams[si].size, id, digest[si]});
        x.entries.push_back(std::move(e));
    }
    for (std::uint64_t k = 0; k < extra_chunks; ++k)
        x.chunks.push_back({0, block_size / 2, block_size / 8, fill.next()});
    std::uint64_t data_offset = archive::kHeaderSize;
    x.blocks.reserve(exact_blocks.size());
    for (archive::BlockDesc bd : exact_blocks) {
        bd.offset = data_offset;
        const Digest256 cs = fill.next();
        std::uint64_t checksum = 0;
        for (std::size_t k = 0; k < 8; ++k)
            checksum |= static_cast<std::uint64_t>(cs[k]) << (8 * k);
        bd.payload_checksum = checksum;
        data_offset += archive::kBlockHeaderSize + bd.stored_size;
        x.blocks.push_back(std::move(bd));
    }
    archive::finalize_index_metadata(x);
    std::uint64_t index = 0;
    if (auto rec = archive::encode_index_record(x, 0))
        index = rec->size();
    else
        index = archive::kIndexHeaderSize + archive::encode_index_body(x).size();
    std::uint64_t implied = 0;
    for (const auto& e : x.entries)
        if (const Digest256* d = e.type == EntryType::file ? archive::stream_digest(x, e.stream) : nullptr;
            d && *d == e.digest)
            ++implied;
    const std::uint64_t copies = p.verification.redundant_index ? 2 : 1;
    return {archive::kHeaderSize + archive::kTrailerSize + copies * index,
            copies * sizeof(Digest256) * std::min(extra_chunks, implied)};
}

// Input cost measured during analysis: opening and inspecting one stream.
struct IoModel {
    double per_stream_seconds = 0;
};

Result<Estimate> estimate_profile(const config::Profile& p, const fs::ScanResult& scan,
                                  const std::vector<Stream>& inputs, const Decompositions& transformed,
                                  const AnalyzeOptions& o, const IoModel& io, Progress& pr,
                                  std::vector<std::string>& issues, const std::stop_token& stop) {
    Estimate est;
    est.profile = p.name;
    const OptimizerConfig cfg = make_optimizer_config(p, true, Clock::now());
    est.objective =
        std::string(config::objective_name(p.optimization.objective)) + ": " + objective_formula(cfg);
    for (const auto& c : cfg.candidates)
        est.codecs.emplace_back(c.method->info.key);
    const unsigned threads = effective_threads(p, o.threads);
    const std::uint64_t bs =
        p.solid.enabled ? std::uint64_t{p.solid.block_mib} << 20 : std::uint64_t{1} << 20;

    // Whole-file deduplication: a stream identical to an earlier one (same
    // duplicate key: exact up to 128 KiB, size, head, and tail beyond) shares
    // it and is neither decomposed nor stored again.
    DedupSettings dedup = dedup_settings(p);
    dedup.codec_reach = codec_reach(cfg, bs);
    std::vector<Stream> streams = inputs;
    std::size_t shared_streams = 0;
    std::uint64_t shared_bytes = 0;
    // Match create's solid-block ingestion order so deduplication, shared
    // dictionaries, and block boundaries line up with create_archive().
    std::vector<std::size_t> input_order;
    input_order.reserve(inputs.size());
    if (p.solid.enabled) {
        std::vector<std::size_t> file_idxs;
        std::vector<std::string> file_paths;
        std::vector<std::uint64_t> file_sizes;
        std::map<std::size_t, std::vector<std::size_t>> entry_alts;
        std::vector<char> placed(inputs.size(), 0);
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            if (inputs[i].alt) {
                entry_alts[inputs[i].entry].push_back(i);
            } else if (!inputs[i].hardlink) {
                file_idxs.push_back(i);
                file_paths.push_back(unicode::to_display_utf8(inputs[i].path));
                file_sizes.push_back(inputs[i].size);
            }
        }
        if (file_idxs.size() >= 2) {
            const std::uint64_t solid_bytes =
                p.solid.enabled ? static_cast<std::uint64_t>(p.solid.block_mib) * (1024ull * 1024ull) : 0ull;
            const auto perm = order_lane_entries(file_paths, file_sizes, solid_bytes);
            std::vector<std::size_t> ordered;
            ordered.reserve(file_idxs.size());
            for (const std::size_t k : perm)
                ordered.push_back(file_idxs[k]);
            file_idxs = std::move(ordered);
        }
        for (const std::size_t idx : file_idxs) {
            input_order.push_back(idx);
            placed[idx] = 1;
            if (const auto it = entry_alts.find(inputs[idx].entry); it != entry_alts.end()) {
                for (const std::size_t a : it->second) {
                    input_order.push_back(a);
                    placed[a] = 1;
                }
            }
        }
        for (std::size_t i = 0; i < inputs.size(); ++i)
            if (!placed[i])
                input_order.push_back(i);
    } else {
        for (std::size_t i = 0; i < inputs.size(); ++i)
            input_order.push_back(i);
    }

    if (dedup.shares_streams()) {
        std::map<std::tuple<std::uint64_t, Digest256, std::string>, std::size_t> first;
        for (const std::size_t i : input_order) {
            const Stream& s = inputs[i];
            if (!s.readable || s.hardlink)
                continue;
            const std::string lane =
                dedup.scope == DedupScope::group ? route_for(p, s.c, s.path).lane : std::string();
            const auto [it, inserted] = first.try_emplace({s.size, s.key, lane}, i);
            if (inserted)
                continue;
            streams[i].shared_with = it->second;
            ++shared_streams;
            shared_bytes += s.size;
        }
    }

    // Streams this profile decomposes are replaced by their stored parts, as
    // create stores them.
    std::size_t transformed_streams = 0, unmeasured = 0;
    std::uint64_t transformed_bytes = 0;
    for (const std::size_t i : input_order) {
        const Stream& s = inputs[i];
        if (!s.readable || s.hardlink || s.size == 0 || streams[i].shared())
            continue;
        if (!stream_transform_for(p, s.c, s.path, s.size))
            continue;
        const auto it = transformed.find(i);
        const auto jt =
            it == transformed.end() ? decltype(it->second.end()){} : it->second.find(decomposition_key(p));
        if (it == transformed.end() || jt == it->second.end()) {
            ++unmeasured;
            continue;
        }
        const Decomposed& d = *jt->second;
        if (d.nodes.size() < 2)
            continue; // nothing applied
        ++transformed_streams;
        transformed_bytes += s.size;
        streams[i].tree = &d;
        for (const auto& n : d.nodes) {
            if (n.tf)
                continue;
            Stream ps;
            ps.path = s.path;
            ps.name = s.name;
            ps.entry = s.entry;
            ps.size = n.size;
            ps.data = n.data;
            ps.part = true;
            ps.c = n.c;
            ps.digest = n.digest;
            streams[i].parts.push_back(streams.size());
            streams.push_back(std::move(ps));
        }
    }

    // Archive order: a transformed stream's parts take its place.
    std::vector<std::size_t> order;
    for (const std::size_t i : input_order) {
        order.push_back(i);
        order.insert(order.end(), streams[i].parts.begin(), streams[i].parts.end());
    }
    // Identical parts (by digest) are shared as well.
    if (dedup.shares_streams()) {
        std::map<std::tuple<std::uint64_t, Digest256, std::string>, std::size_t> first;
        for (const std::size_t i : order) {
            Stream& s = streams[i];
            if (!s.part || !s.digest)
                continue;
            const std::string lane =
                dedup.scope == DedupScope::group ? route_for(p, s.c, s.path).lane : std::string();
            const auto [it, inserted] = first.try_emplace({s.size, *s.digest, lane}, i);
            if (inserted)
                continue;
            s.shared_with = it->second;
            ++shared_streams;
            shared_bytes += s.size;
        }
    }
    std::map<std::string, Lane> lanes;
    std::uint64_t lane_bytes = 0;
    for (const std::size_t i : order) {
        const Stream& s = streams[i];
        if (!s.readable || s.hardlink || s.size == 0)
            continue;
        if (!s.part)
            est.input_bytes += s.size;
        if (!s.parts.empty() || s.shared())
            continue;
        lane_bytes += s.size;
        BlockHint h = route_for(p, s.c, s.path);
        auto [it, inserted] = lanes.try_emplace(h.key());
        Lane& L = it->second;
        if (inserted) {
            L.block = h.block_size(bs);
            L.hint = std::move(h);
        }
        L.members.push_back(i);
        L.starts.push_back(L.bytes);
        L.bytes += s.size;
        L.heuristic += s.c.estimated_ratio * static_cast<double>(s.size);
    }

    // Sample plan: each lane gets a share of the budget by its bytes. A lane
    // that fits is compressed block by block exactly as create would form
    // its blocks; otherwise real blocks (or, when the share is smaller than
    // one block, smaller blocks) are taken at evenly spaced positions.
    std::vector<Sample> plan;
    std::uint64_t blocks_total = 0;
    for (auto& [key, L] : lanes) {
        const std::uint64_t block = L.block;
        const std::uint64_t nb = (L.bytes + block - 1) / block;
        L.block_base = blocks_total;
        blocks_total += nb;
        if (o.sample_budget == 0)
            continue;
        std::uint64_t share =
            static_cast<std::uint64_t>(static_cast<double>(o.sample_budget) * static_cast<double>(L.bytes) /
                                       static_cast<double>(est.input_bytes));
        share = std::max(share, std::min(L.bytes, kMinShare));
        if (share >= L.bytes) {
            for (std::uint64_t b = 0; b < nb; ++b)
                plan.push_back({key, b * block, std::min(block, L.bytes - b * block), true});
        } else if (share >= block) {
            const std::uint64_t k = std::min({share / block, nb - 1, kMaxSamplesPerLane});
            for (std::uint64_t j = 0; j < k; ++j) {
                const std::uint64_t b = (2 * j + 1) * nb / (2 * k);
                plan.push_back({key, b * block, std::min(block, L.bytes - b * block), true});
            }
        } else {
            // Several smaller samples: the spread between them is what bounds the range.
            const std::uint64_t sb =
                std::min(block, std::max(std::min(block, kMinSampleBlock), share / kSubBlockSamples));
            const std::uint64_t k = std::clamp<std::uint64_t>(share / sb, 1, kMaxSamplesPerLane);
            for (std::uint64_t j = 0; j < k; ++j) {
                const std::uint64_t center = (2 * j + 1) * L.bytes / (2 * k);
                const std::uint64_t off = std::min(center > sb / 2 ? center - sb / 2 : 0, L.bytes - sb);
                plan.push_back({key, off, sb, sb == block});
            }
        }
    }
    // Samples in archive order (by their first stream), so chunk
    // deduplication keeps the first copy of repeated content where create
    // does.
    {
        std::vector<std::size_t> rank(streams.size(), 0);
        for (std::size_t k = 0; k < order.size(); ++k)
            rank[order[k]] = k;
        auto first = [&](const Sample& s) {
            const Lane& L = lanes.at(s.lane);
            const auto i =
                std::upper_bound(L.starts.begin(), L.starts.end(), s.offset) - L.starts.begin() - 1;
            return rank[L.members[static_cast<std::size_t>(i)]];
        };
        std::stable_sort(plan.begin(), plan.end(),
                         [&](const Sample& a, const Sample& b) { return first(a) < first(b); });
    }
    for (const auto& s : plan)
        pr.total_bytes += s.length;

    // Model per-lane shared dictionaries on multi-block lanes (L-020).
    struct LaneDict {
        std::shared_ptr<const Bytes> content;
        std::uint64_t cost = 0;
        std::uint64_t first_block = 1;
    };
    std::map<std::string, LaneDict> lane_dicts;
    if (cfg.dictionaries) {
        for (const auto& [key, L] : lanes) {
            const std::uint64_t block = L.block;
            if (L.bytes <= block || !dictionary_lane(cfg, L.hint))
                continue;
            const bool has_later = std::any_of(plan.begin(), plan.end(), [&](const Sample& s) {
                return s.lane == key && s.offset >= block;
            });
            if (!has_later)
                continue;
            const std::uint64_t train_len =
                std::min<std::uint64_t>({L.bytes, block, training_budget(cfg.dictionary_size)});
            BlockHint th = L.hint;
            std::vector<std::uint64_t> starts;
            auto tbytes = read_range(L, streams, 0, train_len, th, starts, stop);
            if (!tbytes || tbytes->size() < 4096)
                continue;
            std::vector<std::size_t> lens(tbytes->size() / 4096, 4096);
            lens.back() += tbytes->size() % 4096;
            auto dict = train_dictionary(*tbytes, lens, cfg.dictionary_size, cfg.dictionary_effort,
                                         analysis::holds_text(L.hint.lane));
            if (!dict) {
                if (dict.error().code == ErrorCode::out_of_memory)
                    return std::unexpected(dict.error());
                continue;
            }
            if (dict->empty())
                continue;
            const std::uint64_t probe_len =
                std::min<std::uint64_t>(L.bytes - block, std::min<std::uint64_t>(block, 2u << 20));
            BlockHint ph = L.hint;
            starts.clear();
            auto pbytes = read_range(L, streams, block, probe_len, ph, starts, stop);
            if (!pbytes || pbytes->empty())
                continue;
            const std::uint64_t dcost = dictionary_cost(*dict, cfg, ph);
            const std::uint64_t gain = dictionary_gain(*pbytes, *dict, cfg, ph);
            const std::uint64_t nb = (L.bytes + block - 1) / block;
            const std::uint64_t tests = std::min<std::uint64_t>(nb - 1, 8);
            if (gain == 0 || gain * tests < dcost)
                continue;
            const std::uint64_t wait_blocks = gain >= dcost ? 0 : (dcost - 1) / gain;
            lane_dicts[key] = {std::make_shared<const Bytes>(std::move(*dict)), dcost, 1 + wait_blocks};
        }
    }

    // Run the optimizer on the samples, `threads` at a time, as create runs blocks.
    std::vector<SampleResult> results(plan.size());
    std::vector<std::uint64_t> sample_runs(plan.size(), 0);
    std::map<std::string, DigestSet> earlier_chunks; // chunk digests of earlier samples, per scope
    double read_seconds = 0;
    std::uint64_t read_bytes = 0;
    for (std::size_t next = 0; next < plan.size();) {
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const std::size_t n = std::min<std::size_t>(threads, plan.size() - next);
        std::vector<std::pair<std::size_t, TaskHandle<Result<Timed>>>> batch;
        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t idx = next + k;
            const Sample& s = plan[idx];
            const Lane& L = lanes.at(s.lane);
            BlockHint hint = L.hint;
            if (const auto dit = lane_dicts.find(s.lane);
                dit != lane_dicts.end() && s.offset / L.block >= dit->second.first_block)
                hint.dictionary = BlockHint::Dictionary{0, dit->second.content, false};
            const auto r0 = Clock::now();
            std::vector<std::uint64_t> starts;
            auto bytes = read_range(L, streams, s.offset, s.length, hint, starts, stop);
            read_seconds += std::chrono::duration<double>(Clock::now() - r0).count();
            if (bytes)
                read_bytes += bytes->size();
            if (!bytes) {
                if (bytes.error().code == ErrorCode::cancelled)
                    return std::unexpected(bytes.error());
                issues.push_back(std::format("profile {}: sample of lane {} at {} not read: {}", p.name,
                                             s.lane, s.offset, bytes.error().message));
                continue;
            }
            // Chunk deduplication as create forms the block, against the
            // samples before it in the same scope (content outside the samples
            // is not seen).
            std::uint64_t runs = 0;
            if (dedup.chunked()) {
                DigestSet& earlier =
                    earlier_chunks[dedup.scope == DedupScope::group ? s.lane : std::string()];
                BlockDedup kept = dedup_block(*bytes, starts, dedup, codec_lane(L.hint), earlier);
                runs = kept.runs;
                *bytes = std::move(kept.kept);
            }
            sample_runs[idx] = runs;
            batch.emplace_back(
                idx,
                // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                spawn_task([raw = std::move(*bytes), hint = std::move(hint), &cfg, stop]() -> Result<Timed> {
                    const auto t0 = Clock::now();
                    PACKER_TRY_ASSIGN(OptimizedBlock b, optimize_block(raw, hint, cfg, stop));
                    return Timed{std::move(b), std::chrono::duration<double>(Clock::now() - t0).count()};
                }));
        }
        for (auto& [idx, f] : batch) {
            auto r = f.get();
            if (!r) {
                if (r.error().code == ErrorCode::cancelled)
                    return std::unexpected(r.error());
                issues.push_back(std::format("profile {}: sample of lane {} failed: {}", p.name,
                                             plan[idx].lane, r.error().message));
                continue;
            }
            const Lane& L = lanes.at(plan[idx].lane);
            results[idx] = summarize(*r, std::min(L.block, L.bytes));
            results[idx].decision.block = idx;
            results[idx].raw = plan[idx].length; // lane bytes covered, before deduplication
            results[idx].runs = sample_runs[idx];
            pr.done_bytes += plan[idx].length;
        }
        next += n;
    }

    // Extrapolate per lane.
    double cpu_seconds = 0, low = 0, expected = 0, high = 0;
    double longest_block = 0; // modeled time of the slowest single block (the critical path)
    bool all_exact = true, all_measured = true, sub_block = false;
    std::size_t min_samples = ~std::size_t{0};
    std::map<std::string, std::uint64_t> methods;
    double dedup_runs = 0; // extrapolated repeat runs
    std::vector<archive::BlockDesc> exact_blocks;
    for (const auto& [key, L] : lanes) {
        LaneEstimate le;
        le.lane = key;
        le.bytes = L.bytes;
        const double Lb = static_cast<double>(L.bytes);
        const std::uint64_t block = L.block;
        const std::uint64_t nb = (L.bytes + block - 1) / block;
        // A lane can never cost more than storing it (plus block overheads).
        const double max_ratio = 1.0 + static_cast<double>(archive::kBlockHeaderSize + 96) /
                                           static_cast<double>(std::min(block, L.bytes));
        std::vector<const SampleResult*> rs;
        bool real = true;
        for (std::size_t i = 0; i < plan.size(); ++i)
            if (plan[i].lane == key && results[i].ok) {
                rs.push_back(&results[i]);
                real = real && plan[i].real_size;
                le.sample_block = std::max(le.sample_block, plan[i].length);
            }
        if (rs.empty()) {
            all_exact = all_measured = false;
            min_samples = 0;
            le.ratio = std::min(1.0, L.heuristic / Lb);
            le.ratio_low = 0.5 * le.ratio;
            le.ratio_high = std::min(max_ratio, 1.5 * le.ratio);
            // Modeled: the slowest enabled codec compressed in full max_full times.
            double enc = 4000, dec = 8000;
            for (const auto& c : cfg.candidates) {
                const SpeedModel sp = modeled_speed(c.method->info.key, c.params);
                if (sp.encode_mbps < enc) {
                    enc = sp.encode_mbps;
                    dec = sp.decode_mbps;
                }
            }
            cpu_seconds += Lb / 1e6 / enc * cfg.max_full;
            longest_block = std::max(longest_block, static_cast<double>(std::min(block, L.bytes)) / 1e6 /
                                                        enc * cfg.max_full);
            est.extract_seconds += Lb / 1e6 / dec;
        } else {
            std::uint64_t n = 0, s = 0, runs = 0;
            double decode = 0;
            for (const auto* r : rs) {
                n += r->raw;
                s += r->stored;
                runs += r->runs;
                decode += r->decode_seconds;
                methods[r->method] += r->raw;
                est.max_decode_memory = std::max(est.max_decode_memory, r->decode_memory);
                est.sample_decisions.push_back(r->decision);
            }
            dedup_runs += static_cast<double>(runs) * Lb / static_cast<double>(n);
            le.measured = true;
            le.samples = rs.size();
            le.sampled_bytes = n;
            est.sampled_bytes += n;
            min_samples = std::min(min_samples, rs.size());
            le.exact = real && n == L.bytes;
            const double R = static_cast<double>(s) / static_cast<double>(n);
            le.ratio = R;
            if (le.exact) {
                le.ratio_low = le.ratio_high = R;
            } else {
                all_exact = false;
                const double coverage = static_cast<double>(n) / Lb;
                const double fpc = std::sqrt(std::max(0.0, 1.0 - coverage));
                double half = 0;
                if (rs.size() >= 2) {
                    double var = 0;
                    for (const auto* r : rs) {
                        const double d = static_cast<double>(r->stored) / static_cast<double>(r->raw) - R;
                        var += d * d;
                    }
                    var /= static_cast<double>(rs.size() - 1);
                    half = std::max(2.0 * std::sqrt(var / static_cast<double>(rs.size())) * fpc, 0.02 * R);
                } else {
                    half = std::max(0.25 * fpc, 0.02) * R;
                }
                le.ratio_low = std::max(0.0, R - half);
                le.ratio_high = std::min(max_ratio, R + half);
                if (!real) {
                    sub_block = true;
                    le.ratio_low *= 0.9; // real blocks are larger and find longer-range redundancy
                }
            }
            // Each sample's measured time, scaled to a real block by the modeled
            // work of the optimizer's stages at both sizes; averaged over samples.
            auto block_seconds = [&](std::uint64_t size) {
                double sum = 0;
                for (const auto* r : rs) {
                    const double base = modeled_work(r->decision, r->raw, cfg.max_full);
                    sum += base > 0 ? r->seconds * modeled_work(r->decision, size, cfg.max_full) / base
                                    : r->seconds * static_cast<double>(size) / static_cast<double>(r->raw);
                }
                return sum / static_cast<double>(rs.size());
            };
            cpu_seconds += static_cast<double>(nb - 1) * block_seconds(block) +
                           block_seconds(L.bytes - (nb - 1) * block);
            longest_block = std::max(longest_block, block_seconds(std::min(block, L.bytes)));
            est.extract_seconds += decode / static_cast<double>(n) * Lb;
        }
        if (le.exact) {
            std::uint64_t s = 0;
            for (const auto* r : rs) {
                if (r->block_desc) {
                    s += r->on_disk;
                    exact_blocks.push_back(*r->block_desc);
                } else {
                    s += r->stored;
                }
            }
            if (const auto dit = lane_dicts.find(key); dit != lane_dicts.end())
                s += dit->second.cost;
            low += static_cast<double>(s);
            expected += static_cast<double>(s);
            high += static_cast<double>(s);
        } else {
            const double dcost =
                lane_dicts.contains(key) ? static_cast<double>(lane_dicts.at(key).cost) : 0.0;
            low += le.ratio_low * Lb + dcost;
            expected += le.ratio * Lb + dcost;
            high += le.ratio_high * Lb + dcost;
        }
        est.lanes.push_back(std::move(le));
    }
    for (const auto& [m, b] : methods)
        est.methods.emplace_back(m, b);

    const Overhead fixed =
        fixed_overhead(scan, streams, lanes, exact_blocks, bs,
                       2 * static_cast<std::uint64_t>(std::llround(dedup_runs)), p, dedup.shares_streams());
    const double index_slack = 0.05 * static_cast<double>(fixed.bytes); // the index record is compressed
    est.size_low =
        static_cast<std::uint64_t>(std::max(0.0, low + static_cast<double>(fixed.bytes) - index_slack));
    est.size_expected =
        static_cast<std::uint64_t>(std::llround(expected)) + fixed.bytes + fixed.split_digests / 2;
    est.size_high = static_cast<std::uint64_t>(
        std::ceil(high + static_cast<double>(fixed.bytes + fixed.split_digests) + index_slack));

    const double coverage =
        lane_bytes ? static_cast<double>(est.sampled_bytes) / static_cast<double>(lane_bytes) : 1.0;
    if (est.input_bytes == 0) {
        est.confidence = "high";
        est.basis = "no file content: the archive holds only metadata (index modeled from the same entries)";
    } else if (all_exact) {
        est.confidence = "high";
        est.basis =
            std::format("every block compressed by the optimizer ({} in {} blocks): exact payloads; index "
                        "modeled from the same entries",
                        size_text(est.sampled_bytes), blocks_total);
    } else {
        if (all_measured && !sub_block && coverage >= 0.5)
            est.confidence = "high";
        else if (all_measured && (coverage >= 0.05 || min_samples >= 4))
            est.confidence = "medium";
        else
            est.confidence = "low";
        std::size_t samples = 0;
        for (const auto& l : est.lanes)
            samples += l.samples;
        est.basis = std::format(
            "{} of {} compressed by the optimizer ({:.1f}%) in {} sample blocks across {} lanes, "
            "extrapolated per lane; range = ratio +/- 2 standard errors (finite-population "
            "corrected, at least 2%)",
            size_text(est.sampled_bytes), size_text(lane_bytes), 100.0 * coverage, samples, est.lanes.size());
        if (sub_block)
            est.basis +=
                std::format("; widened 10% downward where sample blocks are smaller than the {} solid blocks",
                            size_text(bs));
        if (!all_measured)
            est.basis += "; lanes without samples use format heuristics (-50%/+50%)";
    }
    if (p.optimization.time_budget_seconds || p.optimization.candidate_deadline_ms)
        est.basis +=
            "; assumes every candidate is evaluated (a time budget or candidate deadline can reduce this)";
    if (transformed_streams)
        est.basis += std::format(
            "; {} stream{} ({}) estimated after their stream transform, from its measured output",
            transformed_streams, transformed_streams == 1 ? "" : "s", size_text(transformed_bytes));
    if (unmeasured)
        est.basis += std::format("; {} transform candidate{} beyond the sample budget estimated without the "
                                 "transform (an upper estimate)",
                                 unmeasured, unmeasured == 1 ? "" : "s");
    if (shared_streams)
        est.basis +=
            std::format("; {} duplicate stream{} ({}) stored once (whole-file deduplication; streams over "
                        "128 KiB matched by size, head, and tail)",
                        shared_streams, shared_streams == 1 ? "" : "s", size_text(shared_bytes));
    if (dedup.chunked())
        est.basis +=
            "; repeated chunks removed within each sample block and against earlier samples, as create "
            "stores them (repeats of content outside the samples are not estimated: an upper estimate)";

    // Time: measured on the samples, extrapolated per lane, run on as many
    // blocks at once as create would (threads, memory budget, block count).
    const std::uint64_t budget =
        p.resources.max_memory_mib ? p.resources.max_memory_mib << 20 : std::uint64_t{2} << 30;
    const std::uint64_t dedup_budget = dedup.chunked() ? budget / 16 : 0;
    const std::uint64_t similar_budget = dedup.similarity ? budget / 8 : 0;
    const std::uint64_t block_budget =
        budget > dedup_budget + similar_budget ? budget - dedup_budget - similar_budget : 0;
    const std::uint64_t open_cap = std::max<std::uint64_t>(bs * 2, 256ull << 20);
    const std::uint64_t open_budget = std::max<std::uint64_t>(bs, std::min(block_budget / 3, open_cap));
    const std::uint64_t inflight_budget = block_budget > open_budget ? block_budget - open_budget : 0;
    std::uint64_t open = 0, largest = 0, per_block_mem = bs * 3;
    for (const auto& [key, L] : lanes) {
        const std::uint64_t lb = std::min(L.block, L.bytes);
        open += lb;
        largest = std::max(largest, lb);
        if (lb > 0)
            per_block_mem = std::max(per_block_mem, estimate_block_encode_memory(cfg, L.hint, lb));
    }
    const std::uint64_t max_inflight =
        std::max<std::uint64_t>(1, std::min<std::uint64_t>(threads, inflight_budget / per_block_mem));
    const std::uint64_t parallel = std::max<std::uint64_t>(1, std::min(max_inflight, blocks_total));
    // Reading and hashing the input is sequential and overlaps compression.
    const double read_rate =
        read_seconds > 0 && read_bytes >= (1u << 20) ? static_cast<double>(read_bytes) / read_seconds : 500e6;
    std::size_t opened = 0;
    for (const auto& s : streams)
        opened += s.readable ? 1 : 0;
    const double input_seconds = static_cast<double>(opened) * io.per_stream_seconds +
                                 static_cast<double>(est.input_bytes) / read_rate;
    est.compress_seconds =
        std::max({input_seconds, cpu_seconds / static_cast<double>(parallel), longest_block});
    if (p.verification.post_write_archive_verification)
        est.compress_seconds += est.extract_seconds + static_cast<double>(est.size_expected) / read_rate;
    est.time_basis = std::format(
        "compression measured on the samples on this machine and extrapolated, {} block(s) at a time and at "
        "least "
        "the slowest block or the input reading (per-file cost and read speed measured during analysis){}{}; "
        "extraction modeled from the chosen methods' single-threaded decode speed (storage "
        "speed not included)",
        parallel,
        p.verification.post_write_archive_verification ? ", plus post-write verification (modeled)" : "",
        sub_block
            ? std::format("; samples are smaller than the {} blocks: their times are scaled by the static "
                          "throughput model, and codecs with large windows can run slower on full blocks",
                          size_text(bs))
            : "");

    // Memory (modeled as create allocates): open lane blocks, dedup/similarity
    // tables, in-flight blocks with encoder working sets, and the index.
    open = std::min(open, open_budget);
    const std::uint64_t inflight = std::min(max_inflight, std::max<std::uint64_t>(1, blocks_total));
    const std::uint64_t largest_block_mem = std::max(largest * (2 + cfg.max_full) + est.max_decode_memory,
                                                     largest ? per_block_mem : std::uint64_t{0});
    est.peak_memory = open + dedup_budget + similar_budget + inflight * largest_block_mem +
                      static_cast<std::uint64_t>(scan.entries.size()) * 256;
    est.temp_storage = est.size_high;

    if (p.optimization.target_archive_ratio && est.input_bytes) {
        const double t = *p.optimization.target_archive_ratio;
        const double in = static_cast<double>(est.input_bytes);
        const double lo = static_cast<double>(est.size_low) / in,
                     hi = static_cast<double>(est.size_high) / in;
        std::string f;
        if (hi <= t)
            f = std::format("likely: the estimated ratio range {:.3f}-{:.3f} is within the target {:.3f}", lo,
                            hi, t);
        else if (lo > t)
            f = std::format("unlikely by current evidence: even the low estimate (ratio {:.3f}) is above the "
                            "target {:.3f}",
                            lo, t);
        else
            f = std::format(
                "uncertain: the target {:.3f} lies inside the estimated ratio range {:.3f}-{:.3f}", t, lo,
                hi);
        if (!p.optimization.target_is_best_effort)
            f += "; create fails rather than write a larger archive";
        est.target = std::move(f);
    }
    return est;
}

} // namespace

Result<AnalysisReport> analyze_inputs(const AnalyzeOptions& o, Progress& pr, const std::stop_token& stop) {
    if (o.inputs.empty())
        return make_error(ErrorCode::invalid_argument, "no inputs given");
    if (o.profiles.empty())
        return make_error(ErrorCode::invalid_argument, "no profile given");
    for (const auto& p : o.profiles) {
        const auto issues = config::validate_profile(p);
        if (config::has_errors(issues))
            return make_error(ErrorCode::invalid_argument,
                              "profile '" + p.name + "' is invalid:\n" + config::format_issues(issues));
    }
    AnalysisReport rep;
    pr.reset(JobPhase::scanning);
    // The inputs are scanned once, with the first profile's exclusion rules.
    fs::ScanOptions scan_options = o.scan;
    scan_options.exclude_rule = exclusion_rule(o.profiles.front());
    auto scanned = fs::scan(o.inputs, scan_options, stop, [&](std::uint64_t n, std::uint64_t bytes) {
        pr.total_items = n;
        pr.total_bytes = bytes;
    });
    if (!scanned)
        return std::unexpected(scanned.error());
    const fs::ScanResult scan = std::move(*scanned);
    for (const auto& i : scan.issues)
        rep.issues.push_back(i.path + ": " + i.message);
    rep.excluded = scan.excluded;
    rep.files = scan.files;
    rep.directories = scan.directories;
    // Stage times for the monitor, without time paused.
    double mark = 0;
    auto stage = [&](std::string_view name) {
        const double now = pr.elapsed_seconds();
        pr.add_stage_time(name, now - mark);
        mark = now;
    };
    stage("scan");

    // Streams in the order create reads them: each entry's content, then its alternate streams.
    std::vector<std::string> rel(scan.entries.size());
    std::vector<Stream> streams;
    for (std::size_t i = 0; i < scan.entries.size(); ++i) {
        const fs::ScanEntry& se = scan.entries[i];
        const archive::Entry& e = se.entry;
        rel[i] = e.parent ? rel[static_cast<std::size_t>(e.parent - 1)] + "/" + e.name : e.name;
        if (e.type == EntryType::file) {
            Stream s;
            s.source = se.source;
            s.path = rel[i];
            s.name = e.name;
            s.size = e.size;
            s.entry = i;
            streams.push_back(std::move(s));
        }
        for (const auto& a : se.alt_streams) {
            Stream s;
#if defined(_WIN32)
            s.source = se.source.native() + L":" + unicode::wtf8_to_wide(a.name);
#else
            s.source = se.source;
#endif
            s.path = rel[i] + ":" + a.name;
            s.name = e.name + ":" + a.name;
            s.size = a.size;
            s.entry = i;
            s.alt = true;
            streams.push_back(std::move(s));
        }
    }

    pr.phase = JobPhase::analyzing;
    pr.total_items = streams.size();
    pr.total_bytes = 0;
    pr.done_bytes = 0;
    std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, std::size_t> link_first;
    const double inspect_start = pr.elapsed_seconds(); // without time paused
    for (auto& s : streams) {
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        pr.set_item(unicode::to_display_utf8(s.path));
        auto st = inspect(s);
        ++pr.done_items;
        if (!st) {
            s.readable = false;
            rep.issues.push_back(unicode::to_display_utf8(s.path) + ": " + st.error().message +
                                 " (not analyzed; create would skip it)");
            ++pr.warnings;
            continue;
        }
        if (!s.alt && st->link_count > 1) {
            const auto key = std::make_tuple(st->volume, st->file_id_lo, st->file_id_hi);
            if (auto it = link_first.find(key); it != link_first.end()) {
                s.hardlink = true;
                s.link_first = it->second;
                ++rep.hardlinks;
            } else {
                link_first.emplace(key, s.entry);
            }
        }
    }

    IoModel io;
    if (!streams.empty())
        io.per_stream_seconds = (pr.elapsed_seconds() - inspect_start) / static_cast<double>(streams.size());
    stage("identify");

    // Records, format summaries, size distribution, potential duplicates.
    struct Agg {
        FormatSummary f;
        double weighted_entropy = 0, weight = 0;
        std::set<std::string> transforms;
        std::map<std::string, std::uint64_t> compressibility; // by bytes (files count at least 1)
    };
    std::map<std::string, Agg> formats;
    static constexpr std::pair<std::uint64_t, std::string_view> kBuckets[] = {
        {1, "empty"},
        {1u << 10, "1 B - 1 KiB"},
        {64u << 10, "1 KiB - 64 KiB"},
        {1u << 20, "64 KiB - 1 MiB"},
        {16u << 20, "1 MiB - 16 MiB"},
        {256u << 20, "16 MiB - 256 MiB"},
        {4ull << 30, "256 MiB - 4 GiB"},
        {~0ull, "4 GiB and above"}};
    for (const auto& [limit, label] : kBuckets)
        rep.size_distribution.push_back({std::string(label), 0, 0});
    std::map<std::pair<std::uint64_t, Digest256>, std::vector<std::size_t>> by_key;
    for (std::size_t i = 0; i < streams.size(); ++i) {
        const Stream& s = streams[i];
        if (!s.readable)
            continue;
        rep.records.push_back({unicode::to_display_utf8(s.path), s.size, s.c});
        if (s.hardlink)
            continue;
        rep.bytes += s.size;
        Agg& a = formats[s.c.format];
        if (a.f.files == 0) {
            a.f.format = s.c.format;
            a.f.description = s.c.description;
            a.f.category = std::string(analysis::category_name(s.c.category));
        }
        ++a.f.files;
        a.f.bytes += s.size;
        a.weighted_entropy += s.c.entropy * static_cast<double>(s.c.inspected_bytes);
        a.weight += static_cast<double>(s.c.inspected_bytes);
        for (const auto& t : s.c.recommended_transforms)
            a.transforms.insert(t);
        a.compressibility[std::string(analysis::compressibility_name(s.c.compressibility))] +=
            std::max<std::uint64_t>(1, s.size);
        for (std::size_t b = 0; b < std::size(kBuckets); ++b)
            if (s.size < kBuckets[b].first || b + 1 == std::size(kBuckets)) {
                ++rep.size_distribution[b].files;
                rep.size_distribution[b].bytes += s.size;
                break;
            }
        if (s.size)
            by_key[{s.size, s.key}].push_back(i);
    }
    for (auto& [key, a] : formats) {
        a.f.entropy = a.weight > 0 ? a.weighted_entropy / a.weight : 0;
        a.f.compressibility =
            std::max_element(a.compressibility.begin(), a.compressibility.end(),
                             [](const auto& x, const auto& y) { return x.second < y.second; })
                ->first;
        for (const auto& t : a.transforms)
            a.f.transforms.push_back(t + " (" + analysis::transform_status(t) + ")");
        rep.formats.push_back(std::move(a.f));
    }
    std::sort(rep.formats.begin(), rep.formats.end(), [](const FormatSummary& a, const FormatSummary& b) {
        return a.bytes != b.bytes ? a.bytes > b.bytes : a.format < b.format;
    });
    for (const auto& [key, members] : by_key) {
        if (members.size() < 2)
            continue;
        DuplicateGroup g;
        g.size = key.first;
        g.exact = key.first <= kExactLimit;
        for (const auto i : members)
            g.paths.push_back(unicode::to_display_utf8(streams[i].path));
        rep.duplicate_bytes += (members.size() - 1) * key.first;
        rep.duplicates.push_back(std::move(g));
    }
    std::sort(rep.duplicates.begin(), rep.duplicates.end(),
              [](const DuplicateGroup& a, const DuplicateGroup& b) {
                  const std::uint64_t wa = (a.paths.size() - 1) * a.size, wb = (b.paths.size() - 1) * b.size;
                  return wa != wb ? wa > wb : a.paths < b.paths;
              });

    // Candidate streams are decomposed as create would, once per distinct
    // decomposition setting among the profiles, while the inputs they read
    // fit the sample budget.
    Decompositions transformed;
    std::uint64_t transform_read = 0;
    for (std::size_t i = 0; i < streams.size(); ++i) {
        const Stream& s = streams[i];
        if (!s.readable || s.hardlink || s.size == 0)
            continue;
        std::vector<const config::Profile*> users;
        for (const auto& p : o.profiles)
            if (stream_transform_for(p, s.c, s.path, s.size))
                users.push_back(&p);
        if (users.empty() || transform_read + s.size > o.sample_budget)
            continue;
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        transform_read += s.size;
        PACKER_TRY_ASSIGN(fs::InputFile f, fs::InputFile::open(s.source));
        Bytes whole(static_cast<std::size_t>(s.size));
        std::uint64_t done = 0;
        while (done < s.size) {
            PACKER_TRY_ASSIGN(const std::size_t got, f.read_at(done, MutableByteSpan(whole).subspan(
                                                                         static_cast<std::size_t>(done))));
            if (got == 0)
                break;
            done += got;
        }
        if (done != s.size)
            continue; // changed since it was inspected
        auto& per = transformed[i];
        for (const config::Profile* p : users) {
            std::string key = decomposition_key(*p);
            if (per.contains(key))
                continue;
            auto d = std::make_shared<Decomposed>();
            EstimateSink sink(*d);
            std::vector<TransformRecord> records;
            const OptimizerConfig guard = make_optimizer_config(*p, true, Clock::now());
            Decomposer dec(sink, records, *p, s.path, std::nullopt, stop, s.size,
                           effective_threads(*p, o.threads),
                           p->optimization.transform_guard ? &guard : nullptr);
            auto r = dec.put(whole, s.c, nullptr, 0, {});
            if (!r) {
                if (r.error().code == ErrorCode::cancelled)
                    return std::unexpected(r.error());
                rep.issues.push_back(std::format("{}: decomposition failed: {}",
                                                 unicode::to_display_utf8(s.path), r.error().message));
                continue;
            }
            per.emplace(std::move(key), std::move(d));
        }
    }

    stage("summarize and decompose");
    pr.total_bytes = 0;
    pr.done_bytes = 0;
    for (const auto& p : o.profiles) {
        PACKER_TRY_ASSIGN(Estimate e,
                          estimate_profile(p, scan, streams, transformed, o, io, pr, rep.issues, stop));
        rep.estimates.push_back(std::move(e));
    }
    stage("estimate profiles");
    rep.seconds = pr.elapsed_seconds();
    pr.phase = JobPhase::finished;
    return rep;
}

} // namespace packer::engine
