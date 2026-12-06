// Deduplication chunking (Section 12, D-0034); see dedup.hpp.
#include "engine/dedup.hpp"

#include "analysis/identify.hpp"
#include "engine/optimizer.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <optional>
#include <unordered_map>

namespace packer::engine {
namespace {

// Gear table for the rolling fingerprint: fixed pseudo-random values
// (SplitMix64 from a constant seed), so boundaries are reproducible.
constexpr std::array<std::uint64_t, 256> make_gear() {
    std::array<std::uint64_t, 256> g{};
    std::uint64_t x = 0x5061636b65724344ull;
    for (auto& v : g) {
        std::uint64_t z = (x += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        v = z ^ (z >> 31);
    }
    return g;
}
constexpr auto kGear = make_gear();

// The fingerprint's top bits depend on the last 64 bytes; a cut needs the
// masked top bits to be zero.
constexpr std::uint64_t top_bits(unsigned n) noexcept {
    return n == 0 ? 0 : (n >= 64 ? ~0ull : (~0ull << (64 - n)));
}

// Index of the first byte after which the fingerprint's masked bits are
// zero, or n.
std::size_t find_cut(const std::uint8_t* p, std::size_t n, std::uint64_t& fp, std::uint64_t mask) noexcept {
    std::uint64_t f = fp;
    for (std::size_t k = 0; k < n; ++k) {
        f = (f << 1) + kGear[p[k]];
        if ((f & mask) == 0)
            return k;
    }
    fp = f;
    return n;
}

} // namespace

DedupSettings dedup_settings(const config::Profile& p) {
    DedupSettings s;
    const auto& d = p.deduplication;
    s.enabled = d.enabled;
    s.chunking = d.chunking == "fixed"        ? Chunking::fixed
                 : d.chunking == "whole-file" ? Chunking::whole_file
                                              : Chunking::fastcdc;
    s.scope = d.scope == "group"  ? DedupScope::group
              : d.scope == "file" ? DedupScope::file
                                  : DedupScope::archive;
    s.similarity = d.similarity_detection && s.scope != DedupScope::file;
    s.threshold = d.similarity_threshold;
    s.max_delta_depth = d.max_delta_depth;
    const std::uint32_t avg = d.average_chunk_kib << 10;
    if (s.chunking == Chunking::fixed)
        s.sizes = {avg, avg, avg};
    else
        s.sizes = {avg / 4, avg, avg * 4};
    return s;
}

std::string_view chunking_name(Chunking c) noexcept {
    switch (c) {
    case Chunking::whole_file:
        return "whole-file";
    case Chunking::fixed:
        return "fixed";
    case Chunking::fastcdc:
        return "fastcdc";
    }
    return "?";
}

std::string_view scope_name(DedupScope s) noexcept {
    switch (s) {
    case DedupScope::archive:
        return "archive";
    case DedupScope::group:
        return "group";
    case DedupScope::file:
        return "file";
    }
    return "?";
}

Chunker::Chunker(Chunking kind, ChunkSizes sizes) : kind_(kind), s_(sizes) {
    // Normalized chunking (FastCDC): a harder condition before the average
    // size and an easier one after it narrow the size distribution.
    const unsigned bits = static_cast<unsigned>(std::bit_width(std::max<std::uint32_t>(s_.avg, 2)) - 1);
    mask_small_ = top_bits(std::min(bits + 2, 63u));
    mask_large_ = top_bits(bits > 2 ? bits - 2 : 1);
}

Chunker::Scan Chunker::scan(ByteSpan data) noexcept {
    if (kind_ != Chunking::fastcdc) {
        const std::uint64_t need = s_.avg - pos_;
        if (data.size() >= need) {
            pos_ = 0;
            return {static_cast<std::size_t>(need), true};
        }
        pos_ += data.size();
        return {data.size(), false};
    }
    std::size_t i = 0;
    if (pos_ < s_.min) {
        const std::size_t skip =
            static_cast<std::size_t>(std::min<std::uint64_t>(s_.min - pos_, data.size()));
        i = skip;
        pos_ += skip;
        if (pos_ < s_.min)
            return {i, false};
    }
    // A byte that leaves the chunk shorter than the average is tested with
    // the harder condition, later ones with the easier one, and the byte at
    // the maximum always ends the chunk; one loop per condition keeps the
    // per-byte work to the fingerprint and one test.
    std::uint64_t fp = fp_;
    const std::size_t n = data.size();
    for (const auto& [last, mask] :
         {std::pair<std::uint64_t, std::uint64_t>{std::min(s_.avg, s_.max) - 1, mask_small_},
          std::pair<std::uint64_t, std::uint64_t>{s_.max - 1, mask_large_}}) {
        if (pos_ >= last)
            continue;
        const std::size_t len = static_cast<std::size_t>(std::min<std::uint64_t>(last - pos_, n - i));
        const std::size_t k = find_cut(data.data() + i, len, fp, mask);
        if (k < len) {
            pos_ = 0;
            fp_ = 0;
            return {i + k + 1, true};
        }
        i += len;
        pos_ += len;
    }
    if (i < n) { // the byte at the maximum
        pos_ = 0;
        fp_ = 0;
        return {i + 1, true};
    }
    fp_ = fp;
    return {data.size(), false};
}

std::uint64_t codec_reach(const OptimizerConfig& cfg, std::uint64_t block_size, bool longest) {
    std::optional<std::uint64_t> reach;
    auto take = [&](const BlockMethod& m, ParamValues params) {
        if (cfg.max_dictionary) {
            auto q = m.limit_dictionary(params, block_size, cfg.max_dictionary);
            if (!q)
                return; // the optimizer filters it out
            params = std::move(*q);
        }
        const std::uint64_t r = m.dictionary_size(params, block_size);
        reach = longest ? std::max(reach.value_or(r), r) : std::min(reach.value_or(r), r);
    };
    for (const auto& c : cfg.candidates)
        take(*c.method->block, c.params);
    for (const auto& [key, params] : cfg.rule_codecs)
        if (const MethodEntry* e = Registry::instance().find(key); e && e->block && e->info.id != 0)
            take(*e->block, params);
    return reach.value_or(0);
}

bool codec_lane(const BlockHint& h) noexcept {
    return !h.force_store && h.lane != "compressed";
}

bool codec_reaches(const DedupSettings& s, std::uint64_t distance, bool codec_lane, ByteSpan chunk) {
    return s.codec_reach != 0 && codec_lane && distance <= s.codec_reach &&
           analysis::entropy(chunk) < kIncompressibleEntropy;
}

BlockDedup dedup_block(ByteSpan data, std::span<const std::uint64_t> starts, const DedupSettings& s,
                       bool codec_lane, DigestSet& earlier) {
    BlockDedup out;
    const bool cross = s.scope != DedupScope::file; // repeats of earlier blocks count
    out.kept.reserve(data.size());
    std::unordered_map<Digest256, std::uint64_t, DigestHash> seen; // digest -> offset in `kept`
    Chunker ch(s.chunking, s.sizes);
    for (std::size_t k = 0; k < starts.size(); ++k) {
        const std::size_t end = k + 1 < starts.size() ? static_cast<std::size_t>(starts[k + 1]) : data.size();
        if (s.scope == DedupScope::file)
            seen.clear();
        ch.reset();
        std::optional<std::uint64_t> run_end; // just past the in-block copy of the last repeat
        bool earlier_run = false;             // the last chunk repeated an earlier block
        std::size_t at = static_cast<std::size_t>(starts[k]);
        while (at < end) {
            std::size_t cut = at;
            for (;;) {
                const auto r = ch.scan(data.subspan(cut, end - cut));
                cut += r.consumed;
                if (r.cut || cut == end)
                    break;
            }
            const ByteSpan c = data.subspan(at, cut - at);
            at = cut;
            const Digest256 d = Blake3::hash(c);
            const auto it = seen.find(d);
            if (it != seen.end() && !codec_reaches(s, out.kept.size() - it->second, codec_lane, c)) {
                if (run_end != it->second)
                    ++out.runs;
                run_end = it->second + c.size();
                earlier_run = false;
                continue;
            }
            if (it == seen.end() && cross && earlier.contains(d)) {
                if (!earlier_run)
                    ++out.runs; // consecutive repeats are assumed to be one run
                earlier_run = true;
                run_end.reset();
                continue;
            }
            run_end.reset();
            earlier_run = false;
            if (it == seen.end())
                seen.emplace(d, out.kept.size());
            out.kept.insert(out.kept.end(), c.begin(), c.end());
        }
    }
    if (cross)
        for (const auto& [d, at] : seen)
            earlier.insert(d);
    return out;
}

Sketch similarity_sketch(ByteSpan data) {
    constexpr std::size_t kWindow = 32;
    constexpr std::uint64_t kMask = top_bits(8); // about one anchor per 256 bytes
    Sketch s;
    s.reserve(4 * kSketchSize);
    auto add = [&](std::uint64_t f) {
        if (s.size() == kSketchSize && f >= s.back())
            return;
        const auto it = std::lower_bound(s.begin(), s.end(), f);
        if (it != s.end() && *it == f)
            return;
        if (s.size() == kSketchSize)
            s.pop_back();
        s.insert(std::lower_bound(s.begin(), s.end(), f), f);
    };
    std::uint64_t fp = 0;
    for (std::size_t i = 0; i < data.size(); ++i) {
        fp = (fp << 1) + kGear[data[i]];
        if ((fp & kMask) == 0 && i + 1 >= kWindow)
            add(xxh3_64(data.subspan(i + 1 - kWindow, kWindow)));
    }
    return s;
}

std::uint32_t resemblance(const Sketch& a, const Sketch& b) {
    std::size_t i = 0, j = 0, taken = 0, both = 0;
    while (taken < kSketchSize && (i < a.size() || j < b.size())) {
        if (j == b.size() || (i < a.size() && a[i] < b[j])) {
            ++i;
        } else if (i == a.size() || b[j] < a[i]) {
            ++j;
        } else {
            ++i, ++j, ++both;
        }
        ++taken;
    }
    return taken ? static_cast<std::uint32_t>(100 * both / taken) : 0;
}

std::vector<std::size_t> chunk_boundaries(ByteSpan data, Chunking kind, ChunkSizes sizes) {
    std::vector<std::size_t> out;
    Chunker c(kind, sizes);
    std::size_t at = 0;
    while (at < data.size()) {
        const auto s = c.scan(data.subspan(at));
        at += s.consumed;
        if (s.cut || at == data.size())
            out.push_back(at);
    }
    return out;
}

} // namespace packer::engine
