#include "engine/optimizer.hpp"

#include "analysis/identify.hpp"
#include "archive/format.hpp"
#include "core/async.hpp"
#include "core/oom_inject.hpp"
#include "core/system_info.hpp"
#include "core/work_meter.hpp"
#include "engine/policy.hpp"
#include "engine/progress.hpp"
#include "filesystem/scan.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <future>
#include <limits>
#include <new>
#include <span>

namespace packer::engine {

using namespace archive;
using Clock = std::chrono::steady_clock;

bool is_slow_decode_codec(std::string_view key, const ParamValues& params) noexcept {
    if (key == "bsc" || key == "ppmd")
        return true;
    if (key == "zpaq")
        return !params.empty() && params[0] >= 3;
    if (key == "kanzi")
        return !params.empty() && params[0] >= 7;
    return false;
}

bool slow_decode_block_worth_splitting(const BlockHint& hint) noexcept {
    if (hint.formats.empty())
        return true;
    std::uint64_t total = 0;
    std::uint64_t max_fmt = 0;
    for (const auto& [fmt, bytes] : hint.formats) {
        (void)fmt;
        if (bytes > max_fmt)
            max_fmt = bytes;
        if (total > std::numeric_limits<std::uint64_t>::max() - bytes)
            total = std::numeric_limits<std::uint64_t>::max();
        else
            total += bytes;
    }
    if (total == 0)
        return true;
    const std::uint64_t thresh = (total / 10000ull) * kSlowDecodeSplitDominantFormatBps +
                                 ((total % 10000ull) * kSlowDecodeSplitDominantFormatBps) / 10000ull;
    return max_fmt < thresh;
}

SpeedModel modeled_speed(std::string_view k, const ParamValues& p) {
    const std::int64_t lv = p.empty() ? 0 : p[0];
    if (k == "store")
        return {4000, 8000};
    if (k == "bit-shuffle")
        return {400, 400};
    if (k == "delta" || k == "xor-delta" || k == "int-delta" || k == "delta-of-delta" ||
        k == "byte-shuffle" || k == "endian-swap" || k == "rle" || k.starts_with("bcj-"))
        return {1500, 1500};
    if (k == "lz4")
        return lv >= 3 ? SpeedModel{40, 3500} : SpeedModel{550, 3500};
    if (k == "snappy")
        return {450, 1500};
    if (k == "zstd") {
        if (lv < 0)
            return {600, 1800};
        if (lv <= 3)
            return {320, 1100};
        if (lv <= 9)
            return {90, 1100};
        if (lv <= 15)
            return {30, 1100};
        if (lv <= 19)
            return {7, 1000};
        return {3, 900};
    }
    if (k == "deflate")
        return lv <= 6 ? SpeedModel{110, 650} : lv <= 9 ? SpeedModel{35, 650} : SpeedModel{9, 650};
    if (k == "deflate64")
        return lv <= 3 ? SpeedModel{130, 380} : lv <= 6 ? SpeedModel{45, 380} : SpeedModel{15, 380};
    if (k == "zopfli")
        return {0.35 * 15.0 / static_cast<double>(std::max<std::int64_t>(1, lv)), 650};
    if (k == "lzfse")
        return {35, 400};
    if (k == "brotli")
        return lv <= 4 ? SpeedModel{120, 400} : lv <= 9 ? SpeedModel{18, 420} : SpeedModel{1, 400};
    if (k == "lzma2" || k == "lzma")
        return lv <= 3 ? SpeedModel{18, 90} : lv <= 6 ? SpeedModel{3.5, 100} : SpeedModel{2.5, 100};
    if (k == "bzip2")
        return {15, 45};
    if (k == "bsc")
        return {22, 28};
    if (k == "ppmd")
        return {9, 8};
    if (k == "kanzi") {
        if (lv == 0)
            return {2000, 4000};
        if (lv <= 2)
            return {250, 600};
        if (lv <= 4)
            return {40, 260};
        if (lv == 5)
            return {18, 90};
        if (lv == 6)
            return {12, 30};
        if (lv == 7)
            return {4.5, 12};
        if (lv == 8)
            return {1.4, 2.5};
        return {0.9, 1.5};
    }
    if (k == "zpaq") {
        if (lv <= 2)
            return {1.5, 25};
        if (lv == 3)
            return {0.5, 6};
        if (lv == 4)
            return {0.25, 0.25};
        return {0.07, 0.07};
    }
    return {50, 200};
}

double typical_size_factor(std::string_view k, const ParamValues& p) {
    const std::int64_t lv = p.empty() ? 0 : p[0];
    if (k == "store")
        return 3.0;
    if (k == "lz4")
        return lv >= 3 ? 1.25 : 1.45;
    if (k == "snappy")
        return 1.5;
    if (k == "deflate")
        return 1.12;
    if (k == "deflate64" || k == "lzfse")
        return 1.10;
    if (k == "zopfli")
        return 1.07;
    if (k == "zstd")
        return lv <= 3 ? 1.08 : lv <= 9 ? 1.0 : lv <= 19 ? 0.93 : 0.9;
    if (k == "brotli")
        return lv <= 4 ? 1.05 : lv <= 9 ? 0.95 : 0.88;
    if (k == "lzma2" || k == "lzma")
        return lv <= 3 ? 0.92 : 0.86;
    if (k == "bzip2")
        return 0.92;
    if (k == "bsc" || k == "ppmd")
        return 0.8;
    if (k == "kanzi")
        return lv == 0   ? 3.0
               : lv <= 2 ? 1.25
               : lv <= 4 ? 1.05
               : lv <= 6 ? 0.85
               : lv == 7 ? 0.79
               : lv == 8 ? 0.74
                         : 0.72;
    if (k == "zpaq")
        return lv <= 2 ? 1.0 : lv == 3 ? 0.9 : 0.74;
    return 1.0;
}

namespace {

std::uint64_t varint_len(std::uint64_t v) {
    std::uint64_t n = 1;
    while (v >= 0x80) {
        v >>= 7;
        ++n;
    }
    return n;
}

std::string size_text(std::uint64_t b) {
    if (b >= (1ull << 30))
        return std::format("{:.1f} GiB", static_cast<double>(b) / (1ull << 30));
    if (b >= (1ull << 20))
        return std::format("{:.1f} MiB", static_cast<double>(b) / (1ull << 20));
    if (b >= 1024)
        return std::format("{:.1f} KiB", static_cast<double>(b) / 1024);
    return std::format("{} B", b);
}

std::string describe_method(const MethodInfo& info, const ParamValues& p) {
    std::string s(info.key);
    std::string args;
    const std::uint16_t version = version_for(info, p);
    for (std::size_t i = 0; i < info.params.size() && i < p.size(); ++i) {
        if (!info.params[i].stored || info.params[i].since > version)
            continue;
        if (!args.empty())
            args += ",";
        args += std::format("{}={}", info.params[i].key, settled(info.params[i], p[i]));
    }
    return args.empty() ? s : s + "(" + args + ")";
}

Stage stage_for(const MethodInfo& info, const ParamValues& p, std::uint64_t raw_size) {
    Stage st;
    st.method = {info.id, version_for(info, p)};
    st.params = serialize_params(info, p);
    st.input_size = raw_size;
    return st;
}

// Content-group preference: shared with analysis::Classification::candidate_codecs.
std::span<const std::string_view> preference(std::string_view lane) {
    return analysis::codec_preference(lane);
}

bool is_level_key(std::string_view k) {
    return k == "level" || k == "quality" || k == "preset" || k == "order";
}

bool size_leaning(const OptimizerConfig& c) {
    using O = config::Objective;
    if (c.objective == O::minimize_size)
        return true;
    if (c.objective == O::custom)
        return c.weights.size >=
               c.weights.compression_speed + c.weights.decompression_speed + c.weights.memory;
    return false;
}

double cost(const OptimizerConfig& c, double payload, double enc_s, double dec_s, double mem) {
    using O = config::Objective;
    switch (c.objective) {
    case O::minimize_size:
        return payload + dec_s * 1e-3;
    case O::minimize_memory:
        return std::ceil(mem / (1 << 20)) * 1e15 + payload;
    case O::balanced:
        return payload / 10e6 + 0.5 * enc_s + dec_s;
    case O::maximize_speed:
        return payload / 500e6 + enc_s + 0.2 * dec_s;
    case O::fast_extraction:
        return payload / 100e6 + 0.05 * enc_s + dec_s;
    case O::constrained_size:
        return enc_s + dec_s;
    case O::custom: {
        const auto& w = c.weights;
        const double sum = std::max(
            1.0, static_cast<double>(w.size + w.compression_speed + w.decompression_speed + w.memory));
        return (w.size * payload / 10e6 + w.compression_speed * enc_s + w.decompression_speed * dec_s +
                w.memory * mem / static_cast<double>(64u << 20)) /
               sum;
    }
    }
    return payload;
}

struct Trial {
    const MethodEntry* method = nullptr; // the codec
    ParamValues params;
    ParamValues asked;                   // the same with what the content decided left to it again
    std::string setting;                 // what it decided (D-0117)
    const MethodEntry* filter = nullptr; // optional block filter before the codec (stage 6)
    ParamValues filter_params;
    CandidateResult r;
    double estimated_payload = 0;
    std::optional<EncodedBlock> full;
    bool dict = false; // the codec reads the lane dictionary (codec-only trials)
    bool oom_failed = false;
    std::string oom_message;
    bool non_oom_failed = false;
    std::string non_oom_message;
    double sample_took = 0; // processor time, for the display alone
};

// The kind of work that packing with this trial's configuration is (WorkMeter).
std::string kind_of(const Trial& t) {
    std::string s = t.filter ? std::string(t.filter->info.key) + "+" : std::string();
    s += t.method->info.key;
    if (!t.params.empty())
        s += ":" + std::to_string(t.params[0]);
    return s;
}

std::vector<StageSpec> stage_specs(const Trial& t) {
    std::vector<StageSpec> v;
    if (t.filter)
        v.push_back({t.filter->block, t.filter_params});
    v.push_back({t.method->block, t.params});
    return v;
}

// A block filter worth trying before the best codec, and why.
struct FilterChoice {
    const MethodEntry* method = nullptr;
    ParamValues params;
    std::string why;
};

// Stage 6 candidates, at most three:
// - branch converters for the machine code identification found, when it
//   makes up at least a quarter of the block;
// - numeric filters whose output on a slice of the sample has at least 0.3
//   bits/byte less order-0 entropy (byte shuffle: mean entropy of its byte
//   planes), for lanes that are neither text nor already compressed or when
//   identification recommends "delta" (PCM audio, bitmaps, arrays);
// - RLE when at least half the bytes repeat their predecessor (tried only
//   before context-model and BWT codecs; LZ matches cover runs already).
std::vector<FilterChoice> pick_filters(const Bytes& sample, const BlockHint& hint, const OptimizerConfig& cfg,
                                       std::vector<SkippedCandidate>* skipped = nullptr,
                                       const std::function<const std::string&()>& cap_fn = {}) {
    std::vector<FilterChoice> out;
    auto record_probe_oom = [&](std::string_view key, const std::string& msg) {
        if (!skipped)
            return;
        const std::string cand = std::format("filter probe ({})", key);
        for (const auto& s : *skipped)
            if (s.kind == "estimate" && s.candidate == cand)
                return;
        const std::string cap =
            cap_fn ? cap_fn() : sysinfo::format_memory_cap(cfg.max_memory, cfg.max_task_memory);
        skipped->push_back({"estimate",
                            cand,
                            cap,
                            std::format("skipped {} (out of memory, memory cap {}): {}", cand, cap, msg),
                            std::nullopt,
                            {}});
    };
    auto try_filter_encode = [&](const BlockMethod* m, ByteSpan in, const ParamValues& p,
                                 std::string_view key) -> Result<Bytes> {
        if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::filter_probe, key, in.size()))
            return make_error(ErrorCode::out_of_memory, std::string(key) + ": out of memory");
        try {
            return m->encode(in, p, {});
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, std::string(key) + ": out of memory");
        }
    };
    auto enabled = [&](std::string_view key) -> const OptimizerConfig::Candidate* {
        for (const auto& f : cfg.filters)
            if (f.method->info.key == key)
                return &f;
        return nullptr;
    };
    std::uint64_t total = 0;
    for (const auto& [k, n] : hint.formats)
        total += n;
    std::vector<std::pair<std::uint64_t, std::string>> machine;
    for (const auto& [k, n] : hint.filters)
        if (k.starts_with("bcj-") && enabled(k) && n * 4 >= total)
            machine.emplace_back(n, k);
    std::sort(machine.begin(), machine.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    for (std::size_t i = 0; i < machine.size() && out.size() < 2; ++i) {
        const auto* f = enabled(machine[i].second);
        out.push_back(
            {f->method, f->params,
             std::format("identification found {:.0f}% of the block is {} machine code",
                         total ? 100.0 * static_cast<double>(machine[i].first) / static_cast<double>(total)
                               : 0.0,
                         machine[i].second.substr(4))});
    }

    const ByteSpan slice = ByteSpan(sample).first(std::min<std::size_t>(sample.size(), 256u << 10));
    if (slice.size() < 4096)
        return out;
    const bool recommended = hint.filters.contains("delta");
    if (recommended ||
        (!analysis::holds_text(hint.lane) && hint.lane != "compressed" && hint.lane != "pixels")) {
        const double h0 = analysis::entropy(slice);
        struct Scored {
            double gain;
            FilterChoice c;
        };
        std::vector<Scored> scored;
        auto consider = [&](std::string_view key, std::initializer_list<std::int64_t> widths) {
            const auto* f = enabled(key);
            if (!f)
                return;
            std::optional<Scored> best;
            for (const std::int64_t w : widths) {
                ParamValues p = f->params;
                p[0] = w;
                if (!f->method->block->check_params(p))
                    continue;
                auto enc = try_filter_encode(f->method->block, slice, p, key);
                if (!enc) {
                    if (enc.error().code == ErrorCode::out_of_memory)
                        record_probe_oom(key, enc.error().message);
                    continue;
                }
                double h = 0;
                if (key == "byte-shuffle") {
                    const std::size_t plane = enc->size() / static_cast<std::size_t>(w);
                    for (std::int64_t k = 0; k < w; ++k)
                        h += analysis::entropy(
                            ByteSpan(*enc).subspan(static_cast<std::size_t>(k) * plane, plane));
                    h /= static_cast<double>(w);
                } else if (key == "bit-shuffle") {
                    const std::size_t planes = 8u * static_cast<std::size_t>(w);
                    const std::size_t groups = enc->size() / planes;
                    if (groups < 64)
                        continue;
                    for (std::size_t k = 0; k < planes; ++k)
                        h += analysis::entropy(ByteSpan(*enc).subspan(k * groups, groups));
                    h /= static_cast<double>(planes);
                } else {
                    h = analysis::entropy(*enc);
                }
                if (!best || h0 - h > best->gain)
                    best =
                        Scored{h0 - h,
                               {f->method, p,
                                std::format("{:.2f} bits/byte of order-0 entropy instead of {:.2f}", h, h0)}};
            }
            if (best && best->gain >= 0.3)
                scored.push_back(std::move(*best));
        };
        consider("delta", {1, 2, 3, 4, 8});
        consider("xor-delta", {4, 8, 16});
        consider("int-delta", {2, 4, 8});
        consider("delta-of-delta", {1, 2, 4, 8});
        consider("byte-shuffle", {2, 4, 8});
        consider("bit-shuffle", {1, 2, 4, 8});
        if (const auto* es = enabled("endian-swap")) {
            // Propose endian-swap when big-endian byte-swapping improves
            // integer-delta entropy over unswapped little-endian ordering.
            if (const auto* id = Registry::instance().find("int-delta"); id && id->block) {
                std::optional<Scored> best;
                for (const std::int64_t w : {std::int64_t{2}, std::int64_t{4}}) {
                    ParamValues ep = es->params;
                    ep[0] = w;
                    ParamValues ip{w};
                    auto raw_d = try_filter_encode(id->block, slice, ip, "int-delta");
                    if (!raw_d) {
                        if (raw_d.error().code == ErrorCode::out_of_memory)
                            record_probe_oom("int-delta", raw_d.error().message);
                        continue;
                    }
                    auto swapped = try_filter_encode(es->method->block, slice, ep, "endian-swap");
                    if (!swapped) {
                        if (swapped.error().code == ErrorCode::out_of_memory)
                            record_probe_oom("endian-swap", swapped.error().message);
                        continue;
                    }
                    auto swap_d = try_filter_encode(id->block, *swapped, ip, "int-delta");
                    if (!swap_d) {
                        if (swap_d.error().code == ErrorCode::out_of_memory)
                            record_probe_oom("int-delta", swap_d.error().message);
                        continue;
                    }
                    const double hr = analysis::entropy(*raw_d), hs = analysis::entropy(*swap_d);
                    if (hr - hs >= 0.3 && (!best || hr - hs > best->gain))
                        best =
                            Scored{hr - hs,
                                   {es->method, ep,
                                    std::format("big-endian {}-byte words ({:.2f} vs {:.2f} delta entropy)",
                                                w, hs, hr)}};
                }
                if (best)
                    scored.push_back(std::move(*best));
            }
        }
        std::stable_sort(scored.begin(), scored.end(),
                         [](const Scored& a, const Scored& b) { return a.gain > b.gain; });
        for (std::size_t i = 0; i < scored.size() && i < 2 && out.size() < 3; ++i)
            out.push_back(std::move(scored[i].c));
    }
    if (const auto* f = enabled("rle"); f && out.size() < 3) {
        std::size_t repeats = 0;
        for (std::size_t i = 1; i < slice.size(); ++i)
            repeats += slice[i] == slice[i - 1];
        if (repeats * 2 >= slice.size())
            out.push_back(
                {f->method, f->params,
                 std::format("{:.0f}% of the bytes repeat their predecessor",
                             100.0 * static_cast<double>(repeats) / static_cast<double>(slice.size()))});
    }
    return out;
}

Bytes make_sample(const Bytes& raw) {
    constexpr std::size_t kSlice = 256u << 10, kSlices = 4;
    if (raw.size() <= kSlice * kSlices)
        return raw;
    Bytes s;
    s.reserve(kSlice * kSlices);
    for (std::size_t i = 0; i < kSlices; ++i) {
        const std::size_t off = (raw.size() - kSlice) * i / (kSlices - 1);
        s.insert(s.end(), raw.begin() + static_cast<std::ptrdiff_t>(off),
                 raw.begin() + static_cast<std::ptrdiff_t>(off + kSlice));
    }
    return s;
}

Status verify_encoded(ByteSpan raw, const EncodedBlock& eb, const BlockContext& ctx) {
    BlockDesc d;
    d.raw_size = eb.raw_size;
    d.stages = eb.stages;
    d.decode_memory = eb.decode_memory;
    d.dependencies.assign(ctx.dependencies.size(), 0);
    Bytes check;
    try {
        check.resize(raw.size());
        PACKER_TRY_STATUS(decode_block(eb.payload, d, check, ctx));
    } catch (const std::bad_alloc&) {
        return make_error(ErrorCode::out_of_memory, "verification buffer: out of memory");
    }
    if (!std::equal(check.begin(), check.end(), raw.begin(), raw.end()))
        return make_error(ErrorCode::verification_failed, "decoded block differs from the input");
    return {};
}

std::string summarize_formats(const std::map<std::string, std::uint64_t>& f) {
    std::vector<std::pair<std::uint64_t, std::string>> v;
    std::uint64_t total = 0;
    for (const auto& [k, n] : f) {
        v.emplace_back(n, k);
        total += n;
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    std::string s;
    for (std::size_t i = 0; i < v.size() && i < 3; ++i) {
        if (!s.empty())
            s += ", ";
        s += std::format("{} {:.0f}%", v[i].second,
                         total ? 100.0 * static_cast<double>(v[i].first) / static_cast<double>(total) : 0.0);
    }
    if (v.size() > 3)
        s += std::format(", {} more", v.size() - 3);
    return s;
}

} // namespace

void BlockHint::add(const analysis::Classification& c, std::uint64_t bytes) {
    formats[c.format] += bytes;
    contents[content_of(c)] += bytes;
    for (const auto& t : c.recommended_transforms)
        if (const auto* e = Registry::instance().find(t); e && e->block && e->info.kind == MethodKind::filter)
            filters[t] += bytes;
}

std::uint64_t block_overhead(const std::vector<Stage>& stages, std::uint64_t raw_size, std::uint64_t payload,
                             std::uint64_t decode_memory, std::span<const std::uint64_t> dependencies,
                             bool redundant_index) {
    std::uint64_t desc = 5 + varint_len(payload) + varint_len(raw_size) + varint_len(decode_memory) + 8 +
                         varint_len(stages.size()) + varint_len(dependencies.size());
    for (const auto dep : dependencies)
        desc += varint_len(dep);
    for (const auto& st : stages)
        desc += varint_len(st.method.id) + varint_len(st.method.version) + varint_len(st.params.size()) +
                st.params.size() + varint_len(st.input_size);
    return kBlockHeaderSize + (redundant_index ? 2 : 1) * desc;
}

std::string describe_stages(const std::vector<Stage>& stages) {
    std::string s;
    const auto& reg = Registry::instance();
    for (const auto& st : stages) {
        if (!s.empty())
            s += " + ";
        const auto* e = reg.find(st.method.id);
        if (!e) {
            s += std::to_string(st.method.id);
            continue;
        }
        if (auto p = parse_params(e->info, st.params, st.method.version); p && e->block)
            s += describe_method(e->info, *p);
        else
            s += std::string(e->info.key);
    }
    return s;
}

std::string chosen_text(const BlockDecision& d) {
    return d.setting.empty() ? d.chosen : d.chosen + " [" + d.setting + "]";
}

BlockHint route_for(const config::Profile& p, const analysis::Classification& c, std::string_view path) {
    const Policy pol = resolve_policy(p, {path, &c});
    BlockHint h;
    const std::string group = pol.solid_group(p);
    if (const std::string m = pol.forced_method(p); !m.empty() && pol.method) {
        const auto& r = p.format_rules[*pol.method];
        h.lane = (group.empty() ? "" : "solid " + group + ", ") +
                 std::format("rule {} ({} -> {})", *pol.method + 1, r.pattern, r.action);
        h.rule = r.pattern;
        if (m == "store")
            h.force_store = true;
        else
            h.force_codec = m.substr(6);
        return h;
    }
    h.lane = !group.empty()          ? "solid " + group
             : p.solid.group_by_type ? std::string(analysis::content_group(c))
                                     : "all";
    if (c.bulk)
        h.max_block = kBulkBlock;
    return h;
}

std::uint64_t decomposition_budget(const config::Profile& p, std::uint64_t item_size) {
    const std::uint64_t total = p.resources.max_expanded_mib << 20;
    const std::uint64_t by_ratio = item_size > total ? total : item_size * p.resources.max_expansion_ratio;
    return std::min(by_ratio, total > item_size ? total - item_size : 0);
}

std::vector<const StreamTransform*> stream_transform_candidates(const config::Profile& p,
                                                                const analysis::Classification& c,
                                                                std::string_view path, std::uint64_t size) {
    std::vector<const StreamTransform*> out;
    if (size < kMinTransformInput || size > kMaxTransformInput || p.resources.max_nesting_depth == 0)
        return out;
    if (const auto d = resolve_policy(p, {path, &c}).depth_limit(p); d && *d == 0)
        return out;
    const auto& reg = Registry::instance();
    for (const auto& rec : c.recommended_transforms) {
        const std::string_view key = analysis::transform_method(rec);
        const MethodEntry* e = reg.find(key);
        if (e && e->transform && e->availability == Availability::available &&
            config::method_enabled(p, key) && std::find(out.begin(), out.end(), e->transform) == out.end())
            out.push_back(e->transform);
    }
    return out;
}

const StreamTransform* stream_transform_for(const config::Profile& p, const analysis::Classification& c,
                                            std::string_view path, std::uint64_t size) {
    const auto all = stream_transform_candidates(p, c, path, size);
    return all.empty() ? nullptr : all.front();
}

OptimizerConfig make_optimizer_config(const config::Profile& p, bool deterministic, Clock::time_point start) {
    OptimizerConfig c;
    const auto& reg = Registry::instance();
    for (const auto& e : reg.methods())
        if (e.block && e.info.kind == MethodKind::codec && e.info.key != "store" &&
            e.availability == Availability::available && config::method_enabled(p, e.info.key))
            c.candidates.push_back({&e, config::effective_params(p, e.info.key)});
    for (const auto& e : reg.methods())
        if (e.block && e.info.kind == MethodKind::filter && e.availability == Availability::available &&
            config::method_enabled(p, e.info.key))
            c.filters.push_back({&e, config::effective_params(p, e.info.key)});
    for (const auto& r : p.format_rules)
        if (r.action.starts_with("codec:")) {
            const std::string key = r.action.substr(6);
            c.rule_codecs[key] = config::effective_params(p, key);
        }
    // Maximum has no codec that reads a base, and zstd writes its delta blocks
    // (D-0113). A codec that was chosen alone stays alone.
    if (p.deduplication.similarity_detection && c.candidates.size() > 1 &&
        std::ranges::none_of(c.candidates, [](const auto& k) { return k.method->info.raw_dictionary; }))
        if (const MethodEntry* zstd = reg.find("zstd"); zstd && zstd->availability == Availability::available)
            c.delta_readers.push_back({zstd, config::effective_params(p, "zstd")});
    const auto& o = p.optimization;
    c.objective = o.objective;
    c.weights = o.weights;
    c.depth = o.analysis_depth;
    c.max_candidates = std::max(1u, o.max_candidates);
    c.max_full = c.depth >= 3 ? 3 : c.depth == 2 ? 2 : 1;
    c.check_settings = c.depth >= 2;
    c.concurrency = std::max(1u, o.max_concurrent_candidates);
    c.min_savings_percent = o.min_savings_percent;
    c.candidate_deadline_ms = o.candidate_deadline_ms;
    c.max_decode_memory = p.resources.max_decode_memory_mib << 20;
    c.max_dictionary = p.resources.max_dictionary_mib << 20;
    c.max_memory = p.resources.max_memory_mib ? p.resources.max_memory_mib << 20 : std::uint64_t{2} << 30;
    c.max_task_memory = p.resources.max_task_memory_mib << 20;
    c.codec_memory_budget = c.max_task_memory;
    c.target_ratio = o.target_archive_ratio;
    c.dictionaries = p.dictionaries.enabled;
    c.dictionary_size = std::uint64_t{p.dictionaries.size_kib} << 10;
    c.dictionary_effort = p.dictionaries.training_effort;
    c.redundant_index = p.verification.redundant_index;
    c.deterministic = deterministic;
    if (!deterministic && o.time_budget_seconds)
        c.soft_deadline =
            start + std::chrono::milliseconds(static_cast<std::int64_t>(o.time_budget_seconds) * 800);
    return c;
}

std::chrono::steady_clock::time_point OptimizerConfig::now() const {
    if (clock)
        return clock();
    if (progress)
        return progress->now();
    return Clock::now();
}

bool soft_deadline_passed(const OptimizerConfig& cfg) {
    if (cfg.deterministic || !cfg.soft_deadline)
        return false;
    const auto paused = cfg.progress ? cfg.progress->paused_duration() : std::chrono::nanoseconds{0};
    return cfg.now() - paused >= *cfg.soft_deadline;
}

std::string objective_formula(const OptimizerConfig& c) {
    using O = config::Objective;
    switch (c.objective) {
    case O::minimize_size:
        return "smallest stored size (ties: faster decoding)";
    case O::minimize_memory:
        return "least decoder memory, then smallest size";
    case O::balanced:
        return "size/(10 MB/s) + 0.5 x compression time + decompression time; a candidate more than 1.10 x "
               "the "
               "smallest candidate modeled at 20 MB/s or faster ranks last";
    case O::maximize_speed:
        return "size/(500 MB/s) + compression time + 0.2 x decompression time";
    case O::fast_extraction:
        return "size/(100 MB/s) + 0.05 x compression time + decompression time";
    case O::constrained_size:
        return std::format("least compression + decompression time with ratio <= {:.3f}; otherwise smallest",
                           c.target_ratio.value_or(1.0));
    case O::custom:
        return std::format(
            "weights size {} (per 10 MB/s), compression time {}, decompression time {}, memory {} (per "
            "64 MiB)",
            c.weights.size, c.weights.compression_speed, c.weights.decompression_speed, c.weights.memory);
    }
    return {};
}

std::string_view skipped_method_key(const SkippedCandidate& s) noexcept {
    if (s.kind == "candidate" || s.kind == "codec") {
        if (const std::size_t paren = s.candidate.find('('); paren != std::string::npos)
            return std::string_view(s.candidate).substr(0, paren);
    }
    return s.candidate;
}

std::uint64_t effective_memory_budget(const config::Profile& p) noexcept {
    auto min_nonzero = [](std::uint64_t a, std::uint64_t b) noexcept {
        if (a == 0)
            return b;
        if (b == 0)
            return a;
        return std::min(a, b);
    };
    const std::uint64_t cfg_mem = p.resources.max_memory_mib << 20;
    const sysinfo::MemoryLimit os = sysinfo::process_memory_limit();
    const std::uint64_t os_lim = (cfg_mem == 0 && os.bytes >= (std::uint64_t{2} << 30)) ? 0 : os.bytes;
    if (cfg_mem == 0 && os_lim == 0)
        return 0;
    const std::uint64_t cfg_usable =
        cfg_mem ? (cfg_mem > (64ull << 20) ? cfg_mem - (32ull << 20) : cfg_mem / 2) : 0;
    std::uint64_t os_usable = 0;
    if (os_lim != 0) {
        if (os.from_cgroup) {
            os_usable = os_lim > (96ull << 20) ? (os_lim / 8) * 5 : os_lim / 2;
        } else {
#if defined(_WIN32)
            constexpr std::uint64_t kOsOverhead = 32ull << 20;
#else
            // POSIX RLIMIT_AS covers the binary image, shared libraries, thread stacks,
            // and virtual-memory fragmentation.
            constexpr std::uint64_t kOsOverhead = 80ull << 20;
#endif
            os_usable = os_lim > kOsOverhead * 2 ? os_lim - kOsOverhead : os_lim / 2;
        }
    }
    return min_nonzero(cfg_usable, os_usable);
}

namespace {

void clamp_small_block_params(std::string_view key, ParamValues& params, std::uint64_t raw_size) {
    if (key == "zstd" && params.size() >= 2 && params[1] >= 18 && raw_size <= (256u << 10)) {
        params[1] = 0;
    } else if (key == "brotli" && params.size() >= 2 && params[1] > 22) {
        const std::int64_t fit =
            raw_size <= (1ull << 22) ? 22 : static_cast<std::int64_t>(std::bit_width(raw_size - 1));
        if (fit < params[1])
            params[1] = fit;
    } else if (key == "ppmd" && params.size() >= 2 && params[1] > 16 && raw_size <= (4u << 20)) {
        params[1] = 16;
    }
}

// The levels that stage 5 tries besides `v`, ascending.
std::vector<std::int64_t> explored_levels(const OptimizerConfig& cfg, const ParamSpec& spec, std::int64_t v) {
    std::vector<std::int64_t> values;
    if (size_leaning(cfg)) {
        values.push_back(v + (spec.max - v + 1) / 2);
        if (cfg.depth >= 3)
            values.push_back(spec.max);
    } else {
        values.push_back(spec.min + (v - spec.min) / 2);
    }
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    std::erase_if(values, [&](std::int64_t nv) { return nv == v || nv < spec.min || nv > spec.max; });
    return values;
}

// Blocks of pixels above this size get one LZMA2 encoder (D-0102).
constexpr std::size_t kPixelsOneEncoder = std::size_t{16} << 20;

// Above this size zstd's own matcher does not look back far enough for what a
// block was grown for.
constexpr std::uint64_t kLongMatches = 48ull << 20;

// The profile's candidates for a block. On the pixels of pictures Brotli takes
// ten times as long as the other codecs together, for less than 1% (D-0102), and
// 7-Zip's encoder with `extreme` twice as long as without, for 2% (D-0113).
std::vector<OptimizerConfig::Candidate> lane_candidates(const OptimizerConfig& cfg, const BlockHint& hint) {
    auto out = cfg.candidates;
    if (hint.grown != 0 && out.size() > 1)
        std::erase_if(out, [](const auto& c) { return c.method->info.key == "lz4"; });
    if (hint.grown > kLongMatches)
        for (auto& c : out)
            if (c.method->info.key == "zstd")
                c.params[*param_index(c.method->info, "long")] = 1;
    if (hint.dictionary && hint.dictionary->delta)
        out.insert(out.end(), cfg.delta_readers.begin(), cfg.delta_readers.end());
    if (hint.lane == "pixels" && out.size() > 1) {
        std::erase_if(out, [](const auto& c) { return c.method && c.method->info.key == "brotli"; });
        for (auto& c : out)
            if (c.method && c.method->info.key == "lzma2" &&
                c.params[*param_index(c.method->info, "encoder")] == 1)
                c.params[*param_index(c.method->info, "extreme")] = 0;
    }
    return out;
}

} // namespace

std::uint64_t estimate_block_encode_memory(const OptimizerConfig& cfg, const BlockHint& hint,
                                           std::uint64_t raw_size) {
    if (hint.force_store || raw_size == 0)
        return raw_size * 2;
    const auto& reg = Registry::instance();
    std::vector<OptimizerConfig::Candidate> cands;
    if (!hint.force_codec.empty()) {
        const MethodEntry* e = reg.find(hint.force_codec);
        if (auto it = cfg.rule_codecs.find(hint.force_codec); e && e->block && it != cfg.rule_codecs.end())
            cands.push_back({e, it->second});
    } else {
        cands = lane_candidates(cfg, hint);
    }
    std::uint64_t worst = raw_size * 2;
    bool any_admitted = false;
    bool has_fallback = false;
    std::uint64_t lightest_fallback = 0;
    for (const auto& c : cands) {
        if (!c.method || !c.method->block)
            continue;
        const BlockMethod& m = *c.method->block;
        ParamValues params = c.params;
        clamp_small_block_params(c.method->info.key, params, raw_size);
        if (cfg.max_dictionary) {
            auto q = m.limit_dictionary(params, raw_size, cfg.max_dictionary);
            if (!q)
                continue;
            params = std::move(*q);
        }
        if (!m.check_params(params))
            continue;
        if (cfg.codec_memory_budget != 0) {
            auto fitted = m.fit_memory(params, raw_size, cfg.codec_memory_budget);
            if (!fitted) {
                if (cands.size() > 1) {
                    if (!cfg.max_decode_memory ||
                        m.decode_memory(params, raw_size) <= cfg.max_decode_memory) {
                        const std::uint64_t fb = m.encode_memory(params, raw_size);
                        if (!has_fallback || fb < lightest_fallback) {
                            has_fallback = true;
                            lightest_fallback = fb;
                        }
                    }
                    continue;
                }
            } else {
                params = std::move(*fitted);
            }
        }
        if (cfg.max_decode_memory && m.decode_memory(params, raw_size) > cfg.max_decode_memory)
            continue;
        any_admitted = true;
        std::uint64_t enc = m.encode_memory(params, raw_size);
        if (hint.dictionary && c.method->info.raw_dictionary) {
            const std::uint64_t dep_size = hint.dictionary->content->size();
            ParamValues wp = params;
            if (hint.dictionary->delta || c.method->info.key == "brotli") {
                ParamValues q = m.reach_dependency(params, raw_size, dep_size);
                if (!cfg.max_dictionary || m.dictionary_size(q, raw_size + dep_size) <= cfg.max_dictionary)
                    if (!cfg.max_decode_memory ||
                        m.decode_memory(q, raw_size) + dep_size <= cfg.max_decode_memory)
                        wp = std::move(q);
            }
            if (!cfg.max_decode_memory || m.decode_memory(wp, raw_size) + dep_size <= cfg.max_decode_memory)
                enc = std::max(enc, m.encode_memory(wp, raw_size) + dep_size);
        }
        worst = std::max(worst, enc);
    }
    if (!any_admitted && has_fallback)
        worst = std::max(worst, lightest_fallback);
    return worst;
}

namespace {

// The memory that one block's encoders may use; 0 when nothing limits it.
std::uint64_t block_memory(const OptimizerConfig& cfg, std::uint64_t memory_budget) noexcept {
    std::uint64_t least = 0;
    for (const std::uint64_t limit : {cfg.codec_memory_budget, cfg.max_task_memory, memory_budget})
        if (limit != 0 && (least == 0 || limit < least))
            least = limit;
    return least;
}

// How many slices of a block can be packed at once, and the memory of each.
struct SlicePlan {
    std::size_t count = 0;
    std::size_t at_once = 1;
    std::uint64_t memory = 0;
};
SlicePlan plan_slices(const OptimizerConfig& slice_cfg, const BlockHint& slice_hint, std::uint64_t raw_size,
                      std::uint64_t cap, unsigned threads, std::uint64_t effective_mem) {
    SlicePlan p;
    p.count = static_cast<std::size_t>((raw_size + cap - 1) / cap);
    p.at_once = std::min<std::size_t>(std::max(1u, threads), p.count);
    if (effective_mem == 0)
        return p;
    const std::uint64_t avail = effective_mem > raw_size * 2 ? effective_mem - raw_size * 2 : 0;
    if (p.at_once > 1) {
        const std::uint64_t worst_slice = estimate_block_encode_memory(slice_cfg, slice_hint, cap) + cap;
        p.at_once = std::min(p.at_once, static_cast<std::size_t>(std::max<std::uint64_t>(
                                            1, avail / std::max<std::uint64_t>(1, worst_slice))));
    }
    p.memory = avail / p.at_once;
    return p;
}

// Packs slice `si` of a block that is cut every `cap` bytes. Always with one thread, so that slices are
// byte-identical across caller thread counts and compilers.
Result<OptimizedBlock> optimize_slice(const Bytes& raw, const BlockHint& hint, const OptimizerConfig& cfg,
                                      const std::stop_token& stop, std::uint64_t cap, std::size_t si,
                                      std::uint64_t memory) {
    const std::uint64_t off = static_cast<std::uint64_t>(si) * cap;
    const std::uint64_t sl = std::min(cap, raw.size() - off);
    Bytes slice_bytes;
    try {
        slice_bytes.assign(raw.begin() + static_cast<std::ptrdiff_t>(off),
                           raw.begin() + static_cast<std::ptrdiff_t>(off + sl));
    } catch (const std::bad_alloc&) {
        return make_error(ErrorCode::out_of_memory, "slice copy: out of memory");
    }
    return optimize_block(slice_bytes, hint, cfg, stop, /*threads=*/1u, memory);
}

// Makes the slices the blocks of `out`, and names the method of the first that is not stored raw.
void take_slices(OptimizedBlock& out, std::vector<Result<OptimizedBlock>>& slices) {
    out.block = std::move(slices[0]->block);
    out.extra_blocks.clear();
    out.extra_blocks.reserve(slices.size() - 1);
    for (std::size_t si = 1; si < slices.size(); ++si)
        out.extra_blocks.push_back(std::move(slices[si]->block));
    const auto first = std::ranges::find_if(slices, [](const auto& s) { return !s->stored_raw; });
    const BlockDecision& named = (first == slices.end() ? slices.front() : *first)->decision;
    out.decision.chosen = std::format("{} ({} blocks)", named.chosen, slices.size());
    out.decision.setting = named.setting;
}

// The configuration that packed an old block.
struct Recorded {
    OptimizerConfig::Candidate codec;
    FilterChoice filter; // no method: none
};

// Which of the configurations that the profile's search would try wrote these stages. What the archive says
// is not trusted: it chooses among the enabled codecs, their levels, and the enabled filters, and every limit
// of the search still applies to the choice.
std::optional<Recorded> recorded_method(const OldBlock& b, const OptimizerConfig& cfg,
                                        const BlockHint& hint) {
    if (b.reads_dependency || b.stages.empty() || b.stages.size() > 2)
        return std::nullopt;
    auto read = [](const Stage& st) -> std::pair<const MethodEntry*, ParamValues> {
        const MethodEntry* e = Registry::instance().find(st.method.id);
        if (!e || !e->block || e->info.version < st.method.version)
            return {nullptr, {}};
        auto p = parse_params(e->info, st.params, st.method.version);
        if (!p || !e->block->check_params(*p))
            return {nullptr, {}};
        return {e, std::move(*p)};
    };
    Recorded r;
    if (b.stages.size() == 2) {
        auto filter = read(b.stages.front());
        const MethodEntry* f = filter.first;
        if (!f || std::none_of(cfg.filters.begin(), cfg.filters.end(),
                               [f](const auto& c) { return c.method->info.id == f->info.id; }))
            return std::nullopt;
        r.filter = {f, std::move(filter.second), "it packed the old block"};
    }
    const auto [e, p] = read(b.stages.back());
    if (!e || e->info.kind != MethodKind::codec)
        return std::nullopt;
    const bool leveled = !e->info.params.empty() && is_level_key(e->info.params[0].key);
    for (const auto& c : lane_candidates(cfg, hint)) {
        if (c.method->info.id != e->info.id)
            continue;
        std::vector<ParamValues> tried{c.params};
        if (cfg.depth >= 2) {
            if (leveled)
                for (const std::int64_t v : explored_levels(cfg, e->info.params[0], c.params[0])) {
                    tried.push_back(c.params);
                    tried.back()[0] = v;
                }
            for (auto& q : e->block->alternatives(c.params))
                tried.push_back(std::move(q));
        }
        // Windows and dictionaries were fitted to the old block, so the closest one of its level is it.
        std::size_t most = 0;
        for (auto& q : tried) {
            if (leveled && q[0] != p[0])
                continue;
            std::size_t same = 1;
            for (std::size_t i = 0; i < q.size() && i < p.size(); ++i)
                same += e->info.params[i].stored && settled(e->info.params[i], q[i]) == p[i];
            if (same > most) {
                most = same;
                r.codec = {e, std::move(q)};
            }
        }
        if (most != 0)
            return r;
    }
    return std::nullopt;
}

Result<OptimizedBlock> search_block(const Bytes& raw, const BlockHint& hint, const OptimizerConfig& cfg,
                                    std::stop_token stop, unsigned threads, std::uint64_t memory_budget,
                                    const Recorded* recorded);

} // namespace

Result<std::optional<OptimizedBlock>> pack_as_before(const Bytes& raw, const BlockHint& hint,
                                                     const OptimizerConfig& cfg, const std::stop_token& stop,
                                                     unsigned threads, std::uint64_t memory_budget) {
    if (hint.origins.empty() || raw.size() < cfg.min_recorded || hint.dictionary || hint.force_store ||
        !hint.force_codec.empty())
        return std::nullopt;
    const std::uint64_t cap = hint.allow_split ? cfg.slow_decode_block_cap : 0;
    std::uint64_t known = 0;
    double before = 0;
    std::map<std::string, std::pair<std::uint64_t, const OldBlock*>>
        methods; // bytes, and their largest block
    bool cut = false, over_cap = false;
    for (const auto& o : hint.origins) {
        const OldBlock& b = *o.block;
        if (b.raw_size == 0)
            continue;
        known += o.length;
        before += static_cast<double>(o.length) * static_cast<double>(b.stored_size) /
                  static_cast<double>(b.raw_size);
        auto& [bytes, largest] = methods[describe_stages(b.stages)];
        bytes += o.length;
        if (!largest || b.raw_size > largest->raw_size)
            largest = &b;
        cut = cut || b.raw_size == cap;
        over_cap = over_cap || b.raw_size > cap;
    }
    if (known == 0 || known < raw.size() / 2)
        return std::nullopt;
    // New bytes count at the ratio of the others. The sizes come from the archive, so there is a most.
    const double expected = std::min(before * static_cast<double>(raw.size()) / static_cast<double>(known),
                                     static_cast<double>(raw.size()));
    const auto allowed =
        static_cast<std::uint64_t>(expected * (1.0 + static_cast<double>(kRecordedMaxWorseBps) / 10000.0)) +
        64;
    auto as_before = [&](OptimizedBlock& r, std::uint64_t payload) {
        r.decision.reason += std::format("; the method of the old block, {} against {} at its ratio",
                                         size_text(payload), size_text(static_cast<std::uint64_t>(expected)));
    };

    if (cap != 0 && raw.size() > cap && cut && !over_cap) {
        // The search cut the old block, so its slices are packed at once, each with its own method.
        OptimizerConfig slice_cfg = cfg;
        slice_cfg.slow_decode_block_cap = 0;
        BlockHint slice_hint = hint;
        slice_hint.allow_split = false;
        slice_hint.origins.clear();
        slice_hint.is_slice = true;
        const SlicePlan plan =
            plan_slices(slice_cfg, slice_hint, raw.size(), cap, threads, block_memory(cfg, memory_budget));
        std::vector<BlockHint> hints(plan.count, slice_hint);
        for (const auto& o : hint.origins)
            for (std::uint64_t at = o.offset; at < o.offset + o.length;) {
                const std::uint64_t si = at / cap;
                const std::uint64_t end = std::min(o.offset + o.length, (si + 1) * cap);
                hints[static_cast<std::size_t>(si)].origins.push_back({at - si * cap, end - at, o.block});
                at = end;
            }
        std::vector<Result<OptimizedBlock>> slices;
        slices.reserve(plan.count);
        for (std::size_t pos = 0; pos < plan.count; pos += plan.at_once) {
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const std::size_t batch = std::min(plan.at_once, plan.count - pos);
            std::vector<TaskHandle<Result<OptimizedBlock>>> fs;
            fs.reserve(batch - 1);
            for (std::size_t k = 1; k < batch; ++k)
                fs.push_back(spawn_task([&, si = pos + k] {
                    return optimize_slice(raw, hints[si], slice_cfg, stop, cap, si, plan.memory);
                }));
            slices.push_back(optimize_slice(raw, hints[pos], slice_cfg, stop, cap, pos, plan.memory));
            for (auto& f : fs)
                slices.push_back(f.get());
        }
        std::uint64_t payload = 0, cost = 0;
        for (const auto& s : slices) {
            if (!s) {
                if (s.error().code == ErrorCode::cancelled)
                    return std::unexpected(s.error());
                return std::nullopt;
            }
            payload += s->block.payload.size();
            cost += s->decision.stored_cost;
        }
        if (payload > allowed)
            return std::nullopt;
        OptimizedBlock out;
        out.decision.raw_size = raw.size();
        out.decision.lane = hint.lane;
        out.decision.content = summarize_formats(hint.formats);
        out.decision.entropy = slices[0]->decision.entropy;
        out.decision.stored_cost = cost;
        out.decision.candidates = std::move(slices[0]->decision.candidates);
        out.decision.reason =
            std::format("cut into {} blocks of up to {} as before", slices.size(), size_text(cap));
        for (auto& s : slices)
            for (auto& sk : s->skipped_candidates)
                out.skipped_candidates.push_back(std::move(sk));
        take_slices(out, slices);
        as_before(out, payload);
        return out;
    }

    const auto most = std::max_element(methods.begin(), methods.end(), [](const auto& a, const auto& b) {
        return a.second.first < b.second.first;
    });
    if (most->second.first < known / 2)
        return std::nullopt;
    const OldBlock& old = *most->second.second;
    const auto recorded = recorded_method(old, cfg, hint);
    if (!recorded)
        return std::nullopt;
    // A block that has grown beyond the size at which slow codecs are cut: the search decides whether to.
    if (cap != 0 && raw.size() > cap && old.raw_size <= cap &&
        is_slow_decode_codec(recorded->codec.method->info.key, recorded->codec.params))
        return std::nullopt;
    OptimizerConfig one = cfg;
    one.candidates = {recorded->codec};
    one.filters.clear();
    one.depth = 0;
    one.max_candidates = 1;
    one.max_full = 1;
    BlockHint as_one = hint;
    as_one.origins.clear();
    as_one.allow_split = false;
    auto r = search_block(raw, as_one, one, stop, threads, memory_budget, &*recorded);
    if (!r) {
        if (r.error().code == ErrorCode::cancelled)
            return std::unexpected(r.error());
        return std::nullopt;
    }
    if (r->stored_raw || r->block.payload.size() > allowed)
        return std::nullopt;
    as_before(*r, r->block.payload.size());
    return std::move(*r);
}

Result<OptimizedBlock> optimize_block(const Bytes& raw, const BlockHint& hint, const OptimizerConfig& cfg,
                                      std::stop_token stop, unsigned threads, std::uint64_t memory_budget) {
    PACKER_TRY_ASSIGN(std::optional<OptimizedBlock> known,
                      pack_as_before(raw, hint, cfg, stop, threads, memory_budget));
    if (known)
        return std::move(*known);
    return search_block(raw, hint, cfg, std::move(stop), threads, memory_budget, nullptr);
}

namespace {

// Finds the method for a block. With `recorded`, that configuration is the only one tried.
Result<OptimizedBlock> search_block(const Bytes& raw, const BlockHint& hint, const OptimizerConfig& cfg,
                                    std::stop_token stop, unsigned threads, std::uint64_t memory_budget,
                                    const Recorded* recorded) {
    const std::uint64_t fit_budget = cfg.codec_memory_budget;
    const std::uint64_t effective_mem = block_memory(cfg, memory_budget);
    const auto t0 = cfg.now();
    OptimizedBlock out;
    BlockDecision& d = out.decision;
    d.raw_size = raw.size();
    d.lane = hint.lane;
    d.content = summarize_formats(hint.formats);
    BlockContext ctx;
    ctx.stop = stop;
    ctx.second_thread = cfg.second_thread;
    // Trials that read the lane dictionary get it as the block's only
    // dependency; its stream id is part of the block descriptor.
    BlockContext dict_ctx = ctx;
    const ByteSpan dict_bytes = hint.dictionary ? ByteSpan(*hint.dictionary->content) : ByteSpan();
    const std::uint64_t dict_stream = hint.dictionary ? hint.dictionary->stream : 0;
    if (hint.dictionary)
        dict_ctx.dependencies = std::span(&dict_bytes, 1);
    auto ctx_for = [&](const Trial& t) -> const BlockContext& { return t.dict ? dict_ctx : ctx; };
    auto deps_of = [&](const Trial& t) {
        return t.dict ? std::span<const std::uint64_t>(&dict_stream, 1) : std::span<const std::uint64_t>();
    };
    const auto& reg = Registry::instance();
    const double mb = static_cast<double>(raw.size()) / 1e6;
    std::vector<Trial> trials;
    std::vector<CandidateResult> filtered;
    std::vector<SkippedCandidate> extra_skips;
    std::string cached_cap;
    auto cap_text = [&]() -> const std::string& {
        if (cached_cap.empty())
            cached_cap = sysinfo::format_memory_cap(cfg.max_memory, cfg.max_task_memory);
        return cached_cap;
    };
    bool user_chosen_codec = !hint.force_codec.empty();
    const Content content = most_of(hint.contents);

    auto record = [&] {
        for (auto& s : extra_skips)
            out.skipped_candidates.push_back(std::move(s));
        extra_skips.clear();
        for (auto& f : filtered)
            d.candidates.push_back(std::move(f));
        for (auto& t : trials) {
            if (t.oom_failed) {
                const std::string& cap = cap_text();
                if (t.r.note.find("memory cap") == std::string::npos)
                    t.r.note += (t.r.note.empty() ? "" : "; ") +
                                std::format("skipped (out of memory, memory cap {})", cap);
                if (user_chosen_codec && out.stored_raw) {
                    out.skipped_candidates.push_back(
                        {"codec",
                         t.r.method,
                         cap,
                         std::format("{} ran out of memory (memory cap {}); stored block uncompressed: {}",
                                     t.r.method, cap, t.oom_message),
                         std::nullopt,
                         {}});
                } else {
                    out.skipped_candidates.push_back(
                        {"candidate",
                         t.r.method,
                         cap,
                         std::format("skipped {} (out of memory, memory cap {}): {}", t.r.method, cap,
                                     t.oom_message),
                         std::nullopt,
                         {}});
                }
            } else if (t.non_oom_failed && out.fallback_note.empty()) {
                out.fallback_note = t.r.method + " failed: " + t.non_oom_message;
            }
            d.candidates.push_back(std::move(t.r));
        }
        filtered.clear();
        trials.clear();
    };
    auto store = [&](std::string reason) -> Result<OptimizedBlock> {
        const BlockMethod* sm = reg.block_method(0);
        const std::uint64_t sm_mem = sm->decode_memory({}, raw.size());
        if (cfg.max_decode_memory && sm_mem > cfg.max_decode_memory)
            return make_error(ErrorCode::limit_exceeded,
                              std::format("block ({}) exceeds resources.max_decode_memory_mib ({} MiB) even "
                                          "when stored raw; raise resources.max_decode_memory_mib or lower "
                                          "solid.block_mib",
                                          size_text(sm_mem), cfg.max_decode_memory >> 20));
        const StageSpec s{sm, {}};
        PACKER_TRY_ASSIGN(EncodedBlock eb, encode_block(raw, std::span(&s, 1), ctx));
        PACKER_TRY_STATUS(verify_encoded(raw, eb, ctx));
        out.stored_raw = true;
        record();
        d.chosen = describe_stages(eb.stages);
        d.stored_cost = eb.payload.size() + block_overhead(eb.stages, raw.size(), eb.payload.size(),
                                                           eb.decode_memory, {}, cfg.redundant_index);
        if (reason.empty())
            reason = !out.skipped_candidates.empty() ? out.skipped_candidates.front().reason
                     : !out.fallback_note.empty()    ? out.fallback_note
                                                     : std::string("no candidate could be compressed");
        d.reason = std::move(reason);
        out.block = std::move(eb);
        return std::move(out);
    };
    auto deadline_passed = [&] {
        if (cfg.deterministic)
            return false;
        if (soft_deadline_passed(cfg))
            return true;
        const auto now = cfg.now();
        return cfg.candidate_deadline_ms != 0 &&
               now - t0 >= std::chrono::milliseconds(cfg.candidate_deadline_ms);
    };
    auto estimate = [&](Trial& t) {
        std::vector<Stage> stages;
        if (t.filter)
            stages.push_back(stage_for(t.filter->info, t.filter_params, raw.size()));
        stages.push_back(stage_for(t.method->info, t.params, raw.size()));
        const std::uint64_t est_payload = static_cast<std::uint64_t>(t.estimated_payload);
        t.r.stored_cost = est_payload + block_overhead(stages, raw.size(), est_payload, t.r.decode_memory,
                                                       deps_of(t), cfg.redundant_index);
        t.r.score = cost(cfg, static_cast<double>(t.r.stored_cost), t.r.encode_seconds, t.r.decode_seconds,
                         static_cast<double>(t.r.decode_memory));
    };
    // Balanced size guard (D-0074): the reference candidates are those
    // modeled at 20 MB/s or faster; a candidate stored more than 10% larger
    // than the smallest reference candidate ranks after every other one.
    const bool size_guard = cfg.objective == config::Objective::balanced;
    auto is_reference = [&](const Trial& t) { return t.r.encode_seconds * 20.0 <= mb; };
    auto reference_cost = [&]() -> std::optional<std::uint64_t> {
        std::optional<std::uint64_t> s;
        for (const auto& t : trials)
            if (t.r.stage != "failed" && is_reference(t) && (!s || t.r.stored_cost < *s))
                s = t.r.stored_cost;
        return s;
    };
    auto over_guard = [&](const Trial& t) {
        if (!size_guard)
            return false;
        const auto s = reference_cost();
        return s && static_cast<double>(t.r.stored_cost) > 1.10 * static_cast<double>(*s);
    };
    // Rank: lower is better. constrained_size prefers candidates meeting the target.
    auto rank = [&](const Trial& t) {
        if (cfg.objective == config::Objective::constrained_size) {
            const bool meets =
                t.estimated_payload <= cfg.target_ratio.value_or(1.0) * static_cast<double>(raw.size());
            return std::pair<int, double>{meets ? 0 : 1, meets ? t.r.score : t.estimated_payload};
        }
        return std::pair<int, double>{over_guard(t) ? 1 : 0, t.r.score};
    };
    // What the display is told of this block (WorkMeter); nothing here reads it back for a decision. The
    // times are those of one thread.
    WorkMeter* const meter = hint.meter;
    WorkMeter* const teller = hint.is_slice && !hint.after_slice ? nullptr : meter;
    auto tell = [&](WorkTime step, WorkTime after) {
        teller->run(hint.task, step, after + hint.after_slice.value_or(WorkTime()));
    };
    double sample_share = 1; // of the block
    auto sample_time = [&](const Trial& t) {
        return meter->expect("pack " + kind_of(t), t.r.encode_seconds * sample_share);
    };
    // Of the whole block, going by the sample. The match finders of LZMA get slower as the dictionary fills.
    auto time_by_sample = [&](const Trial& t) {
        const std::string_view codec = t.method->info.key;
        return (t.sample_took > 0 ? t.sample_took : sample_time(t)) / sample_share *
               (codec == "lzma" || codec == "lzma2" ? 1.7 : 1.0);
    };
    auto full_time = [&](const Trial& t) { return meter->expect("whole-" + kind_of(t), time_by_sample(t)); };
    auto check_time = [&](const Trial& t) {
        return meter->expect("decode " + kind_of(t), t.r.decode_seconds);
    };
    // The samples that are still to be packed once the trials that run now are through.
    std::vector<std::size_t> to_sample; // trials
    bool to_explore = false;            // variants of the best one (stage 5)
    std::size_t to_filter = 0;          // filters before the best one (stage 6)
    double samples_time = 0;            // of the samples up to those
    auto time_of_samples = [&]() -> WorkTime {
        double sum = 0;
        for (const std::size_t i : to_sample)
            sum += sample_time(trials[i]);
        const Trial* best = nullptr;
        for (const Trial& t : trials)
            if (t.r.stage != "failed" && (!best || rank(t) < rank(*best)))
                best = &t;
        if (best) {
            const MethodInfo& info = best->method->info;
            std::size_t n = to_filter;
            if (to_explore) {
                n += best->method->block->alternatives(best->params).size();
                if (!info.params.empty() && is_level_key(info.params[0].key))
                    n += explored_levels(cfg, info.params[0], best->params[0]).size();
            }
            sum += static_cast<double>(n) * sample_time(*best);
        }
        return {sum / static_cast<double>(std::max(1u, cfg.concurrency)), sum};
    };
    // The trial that should win once `whole` are packed whole. In a whole block a codec with a large window
    // gains 4% to 7% on the slow decoders against the samples (`sources`, `docs-office`).
    auto foreseen_winner = [&](std::span<const std::size_t> whole) -> const Trial& {
        auto size = [&](std::size_t i) {
            const Trial& t = trials[i];
            return t.estimated_payload *
                   (t.full || is_slow_decode_codec(t.method->info.key, t.params) ? 1.0 : 0.95);
        };
        return trials[*std::min_element(whole.begin(), whole.end(),
                                        [&](std::size_t a, std::size_t b) { return size(a) < size(b); })];
    };
    // Whether the block should be cut once the search is over, and how many slices that makes.
    auto expected_slices = [&](const Trial& t) -> std::uint64_t {
        const std::uint64_t cap = cfg.slow_decode_block_cap;
        if (!hint.allow_split || cap == 0 || raw.size() <= cap || t.dict ||
            !is_slow_decode_codec(t.method->info.key, t.params) || !slow_decode_block_worth_splitting(hint))
            return 0;
        return (raw.size() + cap - 1) / cap;
    };
    // What packing the trials `whole` takes, that many at once.
    auto time_of_whole = [&](std::span<const std::size_t> whole, std::size_t at_once) -> WorkTime {
        double sum = 0, longest = 0;
        for (const std::size_t i : whole) {
            const double s = trials[i].full ? 0 : full_time(trials[i]);
            sum += s;
            longest = std::max(longest, s);
        }
        return {std::max(longest, sum / static_cast<double>(std::max<std::size_t>(1, at_once))), sum};
    };
    // What one of `n` slices takes: each looks at samples as large as those of the block, and packs its part
    // with as many trials. A block that is cut holds several formats, so for a quarter of the slices the
    // slowest codec is expected to be among these.
    auto time_of_slice = [&](const Trial& best, std::span<const std::size_t> whole,
                             std::uint64_t n) -> WorkTime {
        double sum = check_time(best), slowest = 0;
        for (const std::size_t i : whole)
            sum += full_time(trials[i]);
        for (const Trial& t : trials)
            if (t.sample_took > 0)
                slowest = std::max(slowest, full_time(t));
        sum += slowest / 4;
        const double samples = samples_time + time_of_samples().threads;
        return WorkTime(samples / static_cast<double>(std::max(1u, cfg.concurrency)), samples) +
               WorkTime(sum / static_cast<double>(n));
    };
    // What there is to do from the check of the best trial on. Tells the meter too how long the check of the
    // written archive should take for this block.
    auto time_from_check = [&](const Trial& best, std::span<const std::size_t> whole) -> WorkTime {
        const double check = check_time(best);
        const std::uint64_t n = expected_slices(best);
        if (!hint.is_slice)
            teller->set_later(hint.task, check, check / static_cast<double>(std::max<std::uint64_t>(1, n)));
        if (n == 0)
            return check;
        const std::uint64_t at_once = std::min<std::uint64_t>(n, std::max(1u, threads));
        const std::uint64_t rounds = (n + at_once - 1) / at_once;
        const WorkTime slice = time_of_slice(best, whole, n);
        return WorkTime(check) +
               WorkTime(slice.clock * static_cast<double>(rounds), slice.threads * static_cast<double>(n));
    };
    // The same with packing the best trials whole, before it is known which these are.
    auto time_after_samples = [&]() -> WorkTime {
        std::vector<std::size_t> best;
        for (std::size_t i = 0; i < trials.size(); ++i)
            if (trials[i].r.stage != "failed")
                best.push_back(i);
        if (best.empty())
            return 0;
        std::stable_sort(best.begin(), best.end(),
                         [&](std::size_t a, std::size_t b) { return rank(trials[a]) < rank(trials[b]); });
        best.resize(std::min<std::size_t>(best.size(), std::max(1u, cfg.max_full)));
        return time_of_whole(best, std::min<std::size_t>(best.size(), threads)) +
               time_from_check(foreseen_winner(best), best);
    };
    // Admits a candidate configuration, optionally behind a block filter,
    // through the hard limits (stage 3).
    auto admit = [&](const MethodEntry* e, ParamValues params, std::string note,
                     const FilterChoice* filter = nullptr,
                     bool allow_over_budget = false) -> std::optional<Trial> {
        const BlockMethod& m = *e->block;
        clamp_small_block_params(e->info.key, params, raw.size());
        CandidateResult r;
        const std::string prefix =
            filter ? describe_method(filter->method->info, filter->params) + " + " : "";
        r.method = prefix + describe_method(e->info, params);
        r.stage = "filtered";
        // The blocks of one document that inflates a lot are read one at a
        // time, so what decoding them needs decides how much memory
        // extraction takes (D-0094).
        std::uint64_t max_dictionary = cfg.max_dictionary, max_decode = cfg.max_decode_memory;
        if (hint.max_block && !user_chosen_codec) {
            max_dictionary = std::min(max_dictionary ? max_dictionary : UINT64_MAX, hint.max_block);
            max_decode = std::min(max_decode ? max_decode : UINT64_MAX, 4 * hint.max_block);
        }
        if (max_dictionary) {
            const std::uint64_t before = m.dictionary_size(params, raw.size());
            auto q = m.limit_dictionary(params, raw.size(), max_dictionary);
            if (!q) {
                r.note = std::format("dictionary {} exceeds the {} limit", size_text(before),
                                     size_text(max_dictionary));
                filtered.push_back(std::move(r));
                return std::nullopt;
            }
            if (*q != params) {
                params = std::move(*q);
                note += (note.empty() ? "" : "; ") +
                        std::format("dictionary limited from {} to {}", size_text(before),
                                    size_text(m.dictionary_size(params, raw.size())));
                r.method = prefix + describe_method(e->info, params);
            }
        }
        if (auto s = m.check_params(params); !s) {
            r.note = s.error().message;
            filtered.push_back(std::move(r));
            return std::nullopt;
        }
        if (filter)
            if (auto s = filter->method->block->check_params(filter->params); !s) {
                r.note = s.error().message;
                filtered.push_back(std::move(r));
                return std::nullopt;
            }
        if (fit_budget != 0) {
            const std::uint64_t reserve = filter ? raw.size() : 0;
            const std::uint64_t cand_budget = fit_budget > reserve ? fit_budget - reserve : 0;
            auto fitted = m.fit_memory(params, raw.size(), cand_budget);
            if (fitted) {
                if (*fitted != params) {
                    params = std::move(*fitted);
                    note += (note.empty() ? "" : "; ") +
                            std::format("fitted to {} memory budget", size_text(cand_budget));
                    r.method = prefix + describe_method(e->info, params);
                }
            } else if (!user_chosen_codec && !allow_over_budget) {
                r.note = std::format("estimated encoder memory {} exceeds the {} memory budget",
                                     size_text(m.encode_memory(params, raw.size())), size_text(cand_budget));
                filtered.push_back(std::move(r));
                return std::nullopt;
            }
        }
        ParamValues asked = params;
        const std::string setting = settle_by_content(
            m, params, filter ? behind(content, filter->method->info, filter->params) : content);
        if (!setting.empty()) {
            note += (note.empty() ? "" : "; ") + setting;
            r.method = prefix + describe_method(e->info, params);
        }
        r.decode_memory = m.decode_memory(params, raw.size());
        if (filter)
            r.decode_memory =
                std::max(r.decode_memory, filter->method->block->decode_memory(filter->params, raw.size()));
        if (max_decode && r.decode_memory > max_decode) {
            r.note = std::format("decoder memory {} exceeds the {} limit", size_text(r.decode_memory),
                                 size_text(max_decode));
            filtered.push_back(std::move(r));
            return std::nullopt;
        }
        const SpeedModel sp = modeled_speed(e->info.key, params);
        r.encode_seconds = mb / sp.encode_mbps;
        r.decode_seconds = mb / sp.decode_mbps;
        if (filter) {
            const SpeedModel fs = modeled_speed(filter->method->info.key, filter->params);
            r.encode_seconds += mb / fs.encode_mbps;
            r.decode_seconds += mb / fs.decode_mbps;
        }
        r.stage = "modeled";
        r.note = std::move(note);
        Trial t;
        t.method = e;
        t.params = std::move(params);
        t.asked = std::move(asked);
        t.setting = setting;
        if (filter) {
            t.filter = filter->method;
            t.filter_params = filter->params;
        }
        t.r = std::move(r);
        // Heuristic size until measured: zstd-like ratio of 1/3 scaled per codec.
        double factor = typical_size_factor(e->info.key, t.params);
        const bool context_model = e->info.key == "ppmd" || e->info.key == "bsc" ||
                                   (e->info.key == "kanzi" && !t.params.empty() && t.params[0] >= 6);
        if (context_model && analysis::holds_text(hint.lane))
            factor *= 0.9;
        if (context_model && hint.lane == "executable")
            factor *= 1.15;
        t.estimated_payload = static_cast<double>(raw.size()) / 3.0 * factor;
        estimate(t);
        return t;
    };
    // The same codec configuration reading the lane dictionary or the delta
    // base; the decoder holds the dependency besides its own memory.
    const bool delta = hint.dictionary && hint.dictionary->delta;
    auto with_dictionary = [&](Trial t) -> std::optional<Trial> {
        if (cfg.max_decode_memory && t.r.decode_memory + dict_bytes.size() > cfg.max_decode_memory)
            return std::nullopt;
        const BlockMethod& m = *t.method->block;
        if (fit_budget != 0 && m.encode_memory(t.params, raw.size()) + dict_bytes.size() > fit_budget)
            return std::nullopt;
        t.dict = true;
        std::string note;
        if (delta || t.method->info.key == "brotli") {
            ParamValues q = m.reach_dependency(t.params, raw.size(), dict_bytes.size());
            if (q != t.params &&
                (!cfg.max_dictionary ||
                 m.dictionary_size(q, raw.size() + dict_bytes.size()) <= cfg.max_dictionary) &&
                (!fit_budget || m.encode_memory(q, raw.size()) + dict_bytes.size() <= fit_budget)) {
                const std::uint64_t mem = m.decode_memory(q, raw.size());
                if (!cfg.max_decode_memory || mem + dict_bytes.size() <= cfg.max_decode_memory) {
                    for (std::size_t i = 0; i < q.size(); ++i)
                        if (q[i] != t.params[i])
                            t.asked[i] = q[i];
                    t.params = std::move(q);
                    t.r.decode_memory = mem;
                    t.r.method = describe_method(t.method->info, t.params);
                    if (delta)
                        note = "; window widened to reach it";
                }
            }
        }
        t.r.method += delta ? " + delta base" : " + dictionary";
        t.r.note += (t.r.note.empty() ? "" : "; ") +
                    std::format("reads the {} (stream {}, {}){}", delta ? "delta base" : "lane dictionary",
                                dict_stream, size_text(dict_bytes.size()), note);
        estimate(t);
        return t;
    };

    if (hint.force_store)
        return store("format rule '" + hint.rule + "' selects store");

    // Stage 3: candidate filtering.
    std::vector<OptimizerConfig::Candidate> base;
    if (!hint.force_codec.empty()) {
        const MethodEntry* e = reg.find(hint.force_codec);
        if (auto it = cfg.rule_codecs.find(hint.force_codec); e && e->block && it != cfg.rule_codecs.end())
            base.push_back({e, it->second});
    } else {
        base = lane_candidates(cfg, hint);
        const auto pref = preference(hint.lane);
        auto pos = [&](const OptimizerConfig::Candidate& c) {
            return std::find(pref.begin(), pref.end(), c.method->info.key) - pref.begin();
        };
        std::stable_sort(base.begin(), base.end(),
                         [&](const auto& a, const auto& b) { return pos(a) < pos(b); });
    }
    user_chosen_codec = !hint.force_codec.empty() || (base.size() == 1 && !recorded);
    for (const auto& c : base)
        if (auto t = admit(c.method, c.params, {},
                           recorded && recorded->filter.method ? &recorded->filter : nullptr))
            trials.push_back(std::move(*t));
    if (trials.empty() && !base.empty() && fit_budget != 0 && !user_chosen_codec && !recorded) {
        const OptimizerConfig::Candidate* lightest = nullptr;
        ParamValues lightest_params;
        std::uint64_t lightest_mem = std::numeric_limits<std::uint64_t>::max();
        for (const auto& c : base) {
            if (!c.method || !c.method->block)
                continue;
            const BlockMethod& m = *c.method->block;
            ParamValues params = c.params;
            clamp_small_block_params(c.method->info.key, params, raw.size());
            if (cfg.max_dictionary) {
                auto q = m.limit_dictionary(params, raw.size(), cfg.max_dictionary);
                if (!q)
                    continue;
                params = std::move(*q);
            }
            if (!m.check_params(params))
                continue;
            if (cfg.max_decode_memory && m.decode_memory(params, raw.size()) > cfg.max_decode_memory)
                continue;
            const std::uint64_t est = m.encode_memory(params, raw.size());
            if (!lightest || est < lightest_mem) {
                lightest = &c;
                lightest_params = std::move(params);
                lightest_mem = est;
            }
        }
        if (lightest)
            if (auto t = admit(lightest->method, std::move(lightest_params), "lightest fallback candidate",
                               nullptr, /*allow_over_budget=*/true))
                trials.push_back(std::move(*t));
    }
    // A delta block tries every admitted codec that can read its base, kept
    // below or not (the base is why the block exists).
    std::vector<Trial> readers;
    if (delta)
        for (const auto& t : trials)
            if (t.method->info.raw_dictionary)
                readers.push_back(t);
    // Keep the max_candidates most promising by modeled cost for the
    // objective (lane preference breaks ties; the sort is stable).
    std::stable_sort(trials.begin(), trials.end(),
                     [&](const Trial& a, const Trial& b) { return rank(a) < rank(b); });
    while (trials.size() > cfg.max_candidates) {
        trials.back().r.stage = "filtered";
        trials.back().r.note = "beyond optimization.max_candidates (lower modeled score)";
        filtered.push_back(std::move(trials.back().r));
        trials.pop_back();
    }
    if (trials.empty())
        return store(base.empty() ? "no codec enabled"
                                  : "every enabled codec was excluded by a resource limit");
    // Each kept codec that reads a raw dictionary is also tried with the
    // lane's (D-0035); filters never read dependencies, so codec-only.
    if (delta) {
        for (auto& t : readers)
            if (auto v = with_dictionary(std::move(t)))
                trials.push_back(std::move(*v));
    } else if (hint.dictionary) {
        for (std::size_t i = 0, n = trials.size(); i < n; ++i)
            if (!trials[i].filter && trials[i].method->info.raw_dictionary)
                if (auto v = with_dictionary(trials[i]))
                    trials.push_back(std::move(*v));
    }

    // Stage 2: compressibility estimation.
    const Bytes sample = make_sample(raw);
    const bool whole = sample.size() == raw.size();
    if (!raw.empty())
        sample_share = static_cast<double>(sample.size()) / static_cast<double>(raw.size());
    d.entropy = analysis::entropy(sample);
    if (hint.force_codec.empty() && (hint.lane == "compressed" || d.entropy >= kIncompressibleEntropy)) {
        const MethodEntry* probe = reg.find("lz4");
        const ByteSpan bytes = ByteSpan(sample).first(std::min<std::size_t>(sample.size(), 64u << 10));
        if (probe && probe->block) {
            Result<Bytes> pr = make_error(ErrorCode::internal, "probe not run");
            if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::lz4_probe, "lz4",
                                                     bytes.size())) {
                pr = make_error(ErrorCode::out_of_memory, "lz4: out of memory");
            } else {
                try {
                    pr = probe->block->encode(bytes, default_params(probe->info), ctx);
                } catch (const std::bad_alloc&) {
                    pr = make_error(ErrorCode::out_of_memory, "lz4: out of memory");
                }
            }
            if (!pr && pr.error().code == ErrorCode::out_of_memory) {
                const std::string& cap = cap_text();
                extra_skips.push_back(
                    {"estimate",
                     "lz4 compressibility probe",
                     cap,
                     std::format("skipped lz4 compressibility probe (out of memory, memory cap {}): {}", cap,
                                 pr.error().message),
                     std::nullopt,
                     {}});
            } else if (pr && pr->size() * 100 > bytes.size() * 99) {
                return store(std::format(
                    "incompressible: entropy {:.2f} bits/byte, fast probe saved {:.1f}%", d.entropy,
                    100.0 * (1.0 - static_cast<double>(pr->size()) / static_cast<double>(bytes.size()))));
            }
        }
    }

    // Stage 6 candidates are chosen from the sample before sampling starts:
    // trying a filter needs the codec's own sample size to compare with.
    std::vector<FilterChoice> filter_choices;
    if (hint.force_codec.empty() && cfg.depth >= 1)
        filter_choices = pick_filters(sample, hint, cfg, &extra_skips, cap_text);

    // Runs trials, `concurrency` at a time; once a deadline passes no new
    // ones start (stage 4 and 5 are low-priority experiments).
    auto run = [&](std::vector<std::size_t> todo, auto&& fn, std::string_view left_out = "not sampled") {
        std::size_t conc = std::max<std::uint32_t>(1u, cfg.concurrency);
        if (effective_mem && conc > 1 && !todo.empty()) {
            std::uint64_t worst = sample.size() * 2;
            for (const std::size_t idx : todo) {
                const Trial& tr = trials[idx];
                worst = std::max(worst, tr.method->block->encode_memory(tr.params, sample.size()));
            }
            const std::uint64_t fixed = raw.size() + sample.size();
            const std::uint64_t avail = effective_mem > fixed ? effective_mem - fixed : 0;
            const std::size_t fit = static_cast<std::size_t>(
                std::max<std::uint64_t>(1, avail / std::max<std::uint64_t>(1, worst)));
            conc = std::min(conc, fit);
        }
        for (std::size_t i = 0; i < todo.size();) {
            if (stop.stop_requested())
                return;
            if (i > 0 && deadline_passed()) {
                for (; i < todo.size(); ++i)
                    trials[todo[i]].r.note +=
                        std::format("{}{}: deadline", trials[todo[i]].r.note.empty() ? "" : "; ", left_out);
                return;
            }
            const std::size_t n = std::min(conc, todo.size() - i);
            if (teller) {
                WorkTime now, then;
                for (std::size_t k = i; k < todo.size(); ++k) {
                    const double s = sample_time(trials[todo[k]]);
                    if (k < i + n)
                        now = {std::max(now.clock, s), now.threads + s};
                    else
                        then += {s / static_cast<double>(conc), s};
                    samples_time += i == 0 ? s : 0;
                }
                tell(now, then + time_of_samples() + time_after_samples());
            }
            if (n == 1) {
                fn(trials[todo[i]]);
            } else {
                std::vector<TaskHandle<void>> fs;
                fs.reserve(n - 1);
                for (std::size_t k = 1; k < n; ++k)
                    fs.push_back(spawn_task([&fn, &t = trials[todo[i + k]]] { fn(t); }));
                fn(trials[todo[i]]);
                for (auto& f : fs)
                    f.get();
            }
            i += n;
        }
    };
    auto take_sample = [&](Trial& t, EncodedBlock enc) {
        t.r.sample_out = enc.payload.size();
        t.estimated_payload = static_cast<double>(t.r.sample_out) / static_cast<double>(sample.size()) *
                              static_cast<double>(raw.size());
        if (whole)
            t.full = std::move(enc); // the sample is the block: reuse it
        estimate(t);
    };
    auto sample_one = [&](Trial& t) {
        const double began = sysinfo::thread_cpu_seconds();
        auto enc = encode_block(sample, stage_specs(t), ctx_for(t));
        t.sample_took = sysinfo::thread_cpu_seconds() - began;
        if (meter && enc)
            meter->measured(hint.task, "pack " + kind_of(t), t.r.encode_seconds * sample_share,
                            t.sample_took);
        if (!enc) {
            if (enc.error().code == ErrorCode::out_of_memory) {
                t.oom_failed = true;
                t.oom_message = enc.error().message;
            } else {
                t.non_oom_failed = true;
                t.non_oom_message = enc.error().message;
            }
            t.r.stage = "failed";
            t.r.note += (t.r.note.empty() ? "" : "; ") + enc.error().message;
            return;
        }
        t.r.sample_in = sample.size();
        t.r.stage = "sampled";
        take_sample(t, std::move(*enc));
    };
    // The general setting is used when it makes the sample no larger than the one for the content.
    auto check_setting = [&](Trial& t) {
        const ParamValues special = std::exchange(t.params, t.asked);
        auto general = encode_block(sample, stage_specs(t), ctx_for(t));
        if (!general || general->payload.size() > t.r.sample_out) {
            t.params = special;
            return;
        }
        t.r.note += std::format("; its sample is {} bytes, {} without that setting", t.r.sample_out,
                                general->payload.size());
        t.r.method = (t.filter ? describe_method(t.filter->info, t.filter_params) + " + " : "") +
                     describe_method(t.method->info, t.params) +
                     (t.dict ? delta ? " + delta base" : " + dictionary" : "");
        t.setting.clear();
        take_sample(t, std::move(*general));
    };

    // Stage 4: representative sampling.
    // With one candidate, sampling only serves parameter exploration
    // (depth >= 2) and block filters.
    const bool want_sampling =
        cfg.depth >= 1 && (trials.size() > 1 || cfg.depth >= 2 || !filter_choices.empty());
    const bool sampling = want_sampling && !deadline_passed();
    if (want_sampling && !sampling)
        for (auto& t : trials)
            t.r.note += (t.r.note.empty() ? "" : "; ") + std::string("not sampled: deadline");
    if (sampling) {
        to_explore = cfg.depth >= 2 && hint.force_codec.empty();
        to_filter = filter_choices.size();
        std::vector<std::size_t> todo(trials.size());
        for (std::size_t i = 0; i < todo.size(); ++i)
            todo[i] = i;
        if (cfg.objective == config::Objective::constrained_size) {
            run(todo, sample_one);
        } else {
            // A trial's modeled cost with no payload at all (its modeled
            // times and memory under the objective) is a floor under any
            // score it can reach. Once sampled trials hold a score at or
            // below which no floor of a remaining trial falls - the best
            // exact score when the sample is the whole block, otherwise the
            // max_full-th best estimate, so the trial could not become a
            // stage 7 contender - that trial cannot be selected and is not
            // sampled (D-0046). The most promising trials by modeled score
            // are sampled first to set the bar, then the rest by floor. Under
            // the size guard every reference candidate is sampled first as
            // well, and only sampled candidates within the guard set the bar.
            auto floor_of = [&](const Trial& t) {
                return cost(cfg, 0.0, t.r.encode_seconds, t.r.decode_seconds,
                            static_cast<double>(t.r.decode_memory));
            };
            const std::size_t k = whole ? 1 : cfg.max_full;
            std::stable_sort(todo.begin(), todo.end(),
                             [&](std::size_t a, std::size_t b) { return rank(trials[a]) < rank(trials[b]); });
            std::vector<char> early(trials.size(), 0);
            for (std::size_t i = 0; i < todo.size(); ++i)
                early[todo[i]] = i < k || (size_guard && is_reference(trials[todo[i]]));
            std::stable_partition(todo.begin(), todo.end(), [&](std::size_t i) { return early[i] != 0; });
            const std::size_t first = static_cast<std::size_t>(std::count(early.begin(), early.end(), 1));
            std::stable_sort(
                todo.begin() + static_cast<std::ptrdiff_t>(first), todo.end(),
                [&](std::size_t a, std::size_t b) { return floor_of(trials[a]) < floor_of(trials[b]); });
            auto bar = [&]() -> std::optional<double> {
                std::vector<double> s;
                for (const auto& t : trials)
                    if (t.r.stage == "sampled" && !over_guard(t))
                        s.push_back(t.r.score);
                if (s.size() < k)
                    return std::nullopt;
                std::nth_element(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(k - 1), s.end());
                return s[k - 1];
            };
            std::vector<std::size_t> pruned;
            to_sample.assign(todo.begin() + static_cast<std::ptrdiff_t>(first), todo.end());
            run({todo.begin(), todo.begin() + static_cast<std::ptrdiff_t>(first)}, sample_one);
            for (std::size_t i = first; i < todo.size() && !stop.stop_requested();) {
                if (deadline_passed()) {
                    for (; i < todo.size(); ++i)
                        trials[todo[i]].r.note += (trials[todo[i]].r.note.empty() ? "" : "; ") +
                                                  std::string("not sampled: deadline");
                    break;
                }
                const auto b = bar();
                std::vector<std::size_t> batch;
                for (; i < todo.size() && batch.size() < cfg.concurrency; ++i) {
                    Trial& t = trials[todo[i]];
                    if (const double f = floor_of(t); b && f > *b) {
                        t.r.note += std::format(
                            "{}cannot be selected under {}: its modeled time alone scores {:.4g}, "
                            "a sampled candidate {:.4g}",
                            t.r.note.empty() ? "" : "; ", config::objective_name(cfg.objective), f, *b);
                        pruned.push_back(todo[i]);
                        continue;
                    }
                    batch.push_back(todo[i]);
                }
                to_sample.clear();
                for (std::size_t later = i; later < todo.size(); ++later)
                    if (!b || floor_of(trials[todo[later]]) <= *b)
                        to_sample.push_back(todo[later]);
                run(batch, sample_one);
            }
            to_sample.clear();
            std::sort(pruned.rbegin(), pruned.rend());
            for (const std::size_t i : pruned) {
                trials[i].r.stage = "filtered";
                filtered.push_back(std::move(trials[i].r));
                trials.erase(trials.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
    }
    auto usable = [](const Trial& t) { return t.r.stage != "failed"; };
    auto best_index = [&](auto&& pred) {
        std::optional<std::size_t> b;
        for (std::size_t i = 0; i < trials.size(); ++i)
            if (usable(trials[i]) && pred(trials[i]) && (!b || rank(trials[i]) < rank(trials[*b])))
                b = i;
        return b;
    };

    // Stage 5: parameter exploration around the best sampled candidate.
    to_explore = false;
    if (sampling && cfg.depth >= 2 && hint.force_codec.empty() && !deadline_passed()) {
        if (auto b = best_index([](const Trial& t) { return t.r.stage == "sampled"; })) {
            const MethodEntry* e = trials[*b].method;
            const ParamValues base_params = trials[*b].asked;
            const std::string base_desc = trials[*b].r.method;
            if (!e->info.params.empty() && is_level_key(e->info.params[0].key)) {
                std::vector<std::size_t> added;
                for (const auto nv : explored_levels(cfg, e->info.params[0], base_params[0])) {
                    ParamValues q = base_params;
                    q[0] = nv;
                    if (auto t = admit(e, q, "explored variant of " + base_desc)) {
                        if (trials[*b].dict)
                            t = with_dictionary(std::move(*t));
                        if (!t)
                            continue;
                        trials.push_back(std::move(*t));
                        added.push_back(trials.size() - 1);
                    }
                }
                run(added, sample_one);
                if (stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
            }
            // The same stream format written another way (D-0066). On large blocks of
            // pixels 7-Zip's encoder takes four times as long for 4% of them (D-0102).
            std::vector<std::size_t> added;
            const bool too_slow = hint.lane == "pixels" && raw.size() > kPixelsOneEncoder;
            for (ParamValues q :
                 too_slow ? std::vector<ParamValues>{} : e->block->alternatives(base_params)) {
                if (auto t = admit(e, std::move(q), "alternative to " + base_desc)) {
                    if (trials[*b].dict)
                        t = with_dictionary(std::move(*t));
                    if (!t)
                        continue;
                    trials.push_back(std::move(*t));
                    added.push_back(trials.size() - 1);
                }
            }
            run(added, sample_one);
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
        }
    }

    // Stage 6: block filters before the best sampled codec. A chain is kept
    // only when its sample is at least 1% smaller than the codec's alone;
    // stage 7 then weighs it against the other candidates by measured cost.
    to_filter = 0;
    if (sampling && !filter_choices.empty() && !deadline_passed()) {
        if (auto b = best_index([](const Trial& t) { return t.r.stage == "sampled"; })) {
            const MethodEntry* e = trials[*b].method;
            const ParamValues base_params = trials[*b].asked;
            const std::string base_desc = trials[*b].r.method;
            const std::uint64_t base_out = trials[*b].r.sample_out;
            const std::string_view family = e->info.key;
            const bool context_codec = family == "bzip2" || family == "bsc" || family == "ppmd";
            std::vector<std::size_t> added;
            for (const auto& f : filter_choices) {
                if (f.method->info.key == "rle" && !context_codec)
                    continue;
                if (auto t = admit(e, base_params, "block filter: " + f.why, &f)) {
                    trials.push_back(std::move(*t));
                    added.push_back(trials.size() - 1);
                }
            }
            run(added, sample_one);
            if (stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            for (const std::size_t idx : added) {
                Trial& t = trials[idx];
                if (t.r.stage == "sampled" && t.r.sample_out * 100 <= base_out * 99)
                    continue;
                if (t.oom_failed) {
                    const std::string& cap = cap_text();
                    t.r.note += (t.r.note.empty() ? "" : "; ") +
                                std::format("skipped (out of memory, memory cap {})", cap);
                    extra_skips.push_back({"candidate",
                                           t.r.method,
                                           cap,
                                           std::format("skipped {} (out of memory, memory cap {}): {}",
                                                       t.r.method, cap, t.oom_message),
                                           std::nullopt,
                                           {}});
                } else if (t.non_oom_failed && out.fallback_note.empty()) {
                    out.fallback_note = t.r.method + " failed: " + t.non_oom_message;
                }
            }
            for (auto it = added.rbegin(); it != added.rend(); ++it) {
                Trial& t = trials[*it];
                if (t.r.stage == "sampled" && t.r.sample_out * 100 <= base_out * 99)
                    continue;
                if (t.r.stage == "sampled")
                    t.r.note += std::format("; sample {} vs {} for {} alone (a filter must save at least 1%)",
                                            size_text(t.r.sample_out), size_text(base_out), base_desc);
                if (t.r.stage != "failed")
                    t.r.stage = "filtered";
                filtered.push_back(std::move(t.r));
                trials.erase(trials.begin() + static_cast<std::ptrdiff_t>(*it));
            }
        }
    }

    // Stage 7: full compression of the most promising candidates.
    std::uint32_t max_full = cfg.max_full;
    const std::uint64_t full_cap = fit_budget ? fit_budget : cfg.max_task_memory;
    if (full_cap && raw.size()) {
        // Each full result is held at once: raw + results + a decode check.
        const std::uint64_t fit = full_cap / raw.size();
        max_full = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(fit > 2 ? fit - 2 : 1, 1, max_full));
    }
    if (deadline_passed())
        max_full = 1;
    std::vector<std::size_t> order;
    for (std::size_t i = 0; i < trials.size(); ++i)
        if (usable(trials[i]))
            order.push_back(i);
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return rank(trials[a]) < rank(trials[b]); });
    std::vector<std::size_t> contenders(order.begin(),
                                        order.begin() + std::min<std::size_t>(order.size(), max_full));
    if (cfg.check_settings) {
        std::vector<std::size_t> check;
        for (const std::size_t i : contenders)
            if (trials[i].r.stage == "sampled" && !trials[i].setting.empty())
                check.push_back(i);
        run(check, check_setting, "the general setting was not tried");
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
    }
    // The top candidates, plus any whose sample was the whole block (already measured).
    for (std::size_t i = 0; i < trials.size(); ++i)
        if (trials[i].full && std::find(contenders.begin(), contenders.end(), i) == contenders.end())
            contenders.push_back(i);
    std::vector<std::size_t> need_full;
    for (const std::size_t i : contenders)
        if (!trials[i].full)
            need_full.push_back(i);
    std::size_t full_par =
        std::min<std::size_t>(std::max(1u, threads), std::max<std::size_t>(1, need_full.size()));
    const MethodInfo& store_info = reg.find("store")->info;
    const BlockMethod* store_method = reg.block_method(0);
    if (effective_mem && full_par > 1) {
        std::uint64_t worst = raw.size() * 2;
        for (const std::size_t idx : need_full) {
            const Trial& tr = trials[idx];
            worst = std::max(worst, tr.method->block->encode_memory(tr.params, raw.size()));
        }
        const std::uint64_t avail = effective_mem > raw.size() ? effective_mem - raw.size() : 0;
        const std::size_t fit =
            static_cast<std::size_t>(std::max<std::uint64_t>(1, avail / std::max<std::uint64_t>(1, worst)));
        full_par = std::min(full_par, fit);
    }
    const unsigned sub_threads = (!cfg.deterministic && need_full.size() == 1) ? std::max(1u, threads) : 1u;
    auto full_ctx_for = [&](const Trial& t) -> BlockContext {
        BlockContext bc = ctx_for(t);
        unsigned sub = sub_threads;
        if (sub > 1 && t.method->info.key == "kanzi") {
            const std::uint64_t per_job =
                t.r.decode_memory > raw.size() ? t.r.decode_memory - raw.size() : (std::uint64_t{16} << 20);
            if (effective_mem) {
                const std::uint64_t cap =
                    std::max<std::uint64_t>(1, effective_mem / std::max<std::uint64_t>(1, per_job));
                sub = static_cast<unsigned>(std::min<std::uint64_t>(sub, cap));
            }
        }
        bc.threads = static_cast<int>(std::clamp(sub, 1u, 64u));
        return bc;
    };
    for (std::size_t pos = 0; pos < need_full.size();) {
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const std::size_t batch = std::min(full_par, need_full.size() - pos);
        std::vector<Result<EncodedBlock>> encoded;
        encoded.reserve(batch);
        if (teller)
            tell(time_of_whole(std::span(need_full).subspan(pos, batch), batch),
                 time_of_whole(std::span(need_full).subspan(pos + batch), full_par) +
                     time_from_check(foreseen_winner(contenders), contenders));
        // Packs the block and measures the time for the display.
        auto pack_whole = [&raw, &hint, meter](const std::vector<StageSpec>& specs, const BlockContext& bc,
                                               const std::string& kind, double expected) {
            const auto began = Clock::now();
            const double cpu = sysinfo::thread_cpu_seconds();
            auto r = encode_block(raw, specs, bc);
            if (meter)
                meter->measured(hint.task, kind, expected,
                                bc.threads > 1 ? seconds_since(began) : sysinfo::thread_cpu_seconds() - cpu);
            return r;
        };
        auto kind = [&](const Trial& t) { return meter ? "whole-" + kind_of(t) : std::string(); };
        auto expected_time = [&](const Trial& t) { return meter ? time_by_sample(t) : 0; };
        if (batch == 1) {
            const Trial& t = trials[need_full[pos]];
            encoded.push_back(pack_whole(stage_specs(t), full_ctx_for(t), kind(t), expected_time(t)));
        } else {
            std::vector<TaskHandle<Result<EncodedBlock>>> fs;
            fs.reserve(batch - 1);
            for (std::size_t k = 1; k < batch; ++k) {
                const Trial& tk = trials[need_full[pos + k]];
                fs.push_back(spawn_task(
                    [&pack_whole, specs = stage_specs(tk), bc = full_ctx_for(tk), what = kind(tk),
                     expected = expected_time(tk)]() { return pack_whole(specs, bc, what, expected); }));
            }
            const Trial& first_trial = trials[need_full[pos]];
            encoded.push_back(pack_whole(stage_specs(first_trial), full_ctx_for(first_trial),
                                         kind(first_trial), expected_time(first_trial)));
            for (auto& f : fs)
                encoded.push_back(f.get());
        }
        for (std::size_t k = 0; k < batch; ++k) {
            Trial& t = trials[need_full[pos + k]];
            auto& enc = encoded[k];
            if (!enc) {
                if (enc.error().code == ErrorCode::cancelled)
                    return std::unexpected(enc.error());
                if (enc.error().code == ErrorCode::out_of_memory) {
                    const std::string& cap = cap_text();
                    t.oom_failed = true;
                    t.oom_message = enc.error().message;
                    t.r.stage = "failed";
                    t.r.note +=
                        (t.r.note.empty() ? "" : "; ") +
                        std::format("skipped (out of memory, memory cap {}): {}", cap, enc.error().message);
                    continue;
                }
                t.non_oom_failed = true;
                t.non_oom_message = enc.error().message;
                t.r.stage = "failed";
                t.r.note += (t.r.note.empty() ? "" : "; ") + enc.error().message;
                out.fallback_note = t.r.method + " failed: " + enc.error().message;
                continue;
            }
            t.full = std::move(*enc);
        }
        pos += batch;
    }
    for (const std::size_t i : contenders) {
        Trial& t = trials[i];
        if (!t.full)
            continue;
        // Stage 8: actual archive cost.
        t.r.payload = t.full->payload.size();
        t.r.stored_cost =
            t.r.payload + block_overhead(t.full->stages, raw.size(), t.r.payload, t.full->decode_memory,
                                         deps_of(t), cfg.redundant_index);
        t.r.measured = true;
        t.r.stage = "compressed";
        t.estimated_payload = static_cast<double>(t.r.payload);
        t.r.score = cost(cfg, static_cast<double>(t.r.stored_cost), t.r.encode_seconds, t.r.decode_seconds,
                         static_cast<double>(t.r.decode_memory));
    }

    if (const auto s = reference_cost(); size_guard && s)
        for (auto& t : trials)
            if (usable(t) && over_guard(t))
                t.r.note +=
                    std::format("{}ranked last: {} is more than 1.10 x {}, the smallest candidate modeled at "
                                "20 MB/s or faster",
                                t.r.note.empty() ? "" : "; ", size_text(t.r.stored_cost), size_text(*s));

    // Stages 9-10: verify the best measured candidate and commit to it.
    const std::size_t sampled = static_cast<std::size_t>(
        std::count_if(trials.begin(), trials.end(), [](const Trial& t) { return t.r.sample_in != 0; }));
    // Storing raw costs the block plus the store method's header and
    // descriptors; a codec must beat that whole cost (bounded worst case).
    const std::uint64_t raw_cost =
        raw.size() + block_overhead({stage_for(store_info, {}, raw.size())}, raw.size(), raw.size(),
                                    store_method->decode_memory({}, raw.size()), {}, cfg.redundant_index);
    while (true) {
        auto b = best_index([](const Trial& t) { return t.r.measured && t.full; });
        if (!b)
            return store({});
        Trial& t = trials[*b];
        if (!t.full)
            return store({});
        const std::uint64_t payload = t.r.payload;
        if (t.r.stored_cost >= raw_cost || payload * 100 > raw.size() * (100 - cfg.min_savings_percent)) {
            const double saved =
                100.0 * (1.0 - static_cast<double>(payload) / static_cast<double>(raw.size()));
            return store(
                t.r.stored_cost < raw_cost && cfg.min_savings_percent
                    ? std::format("best candidate {} saved {:.1f}%, below the required {}%", t.r.method,
                                  saved, cfg.min_savings_percent)
                    : std::format(
                          "no candidate stores the block in fewer bytes than storing it raw (best: {}, "
                          "{} vs {})",
                          t.r.method, size_text(t.r.stored_cost), size_text(raw_cost)));
        }
        if (teller)
            tell(time_from_check(t, contenders), 0);
        const double check_began = sysinfo::thread_cpu_seconds();
        const Status checked = verify_encoded(raw, *t.full, ctx_for(t));
        if (meter && checked) {
            const double took = sysinfo::thread_cpu_seconds() - check_began;
            meter->measured(hint.task, "decode " + kind_of(t), t.r.decode_seconds, took);
            if (teller && !hint.is_slice)
                teller->set_later(hint.task, took, took);
        }
        if (const Status& v = checked; !v) {
            if (v.error().code == ErrorCode::cancelled)
                return std::unexpected(v.error());
            if (v.error().code == ErrorCode::out_of_memory) {
                const std::string& cap = cap_text();
                t.oom_failed = true;
                t.oom_message = "verification: " + v.error().message;
                t.r.stage = "failed";
                t.r.note += (t.r.note.empty() ? "" : "; ") +
                            std::format("skipped (out of memory, memory cap {}): failed verification: {}",
                                        cap, v.error().message);
                t.full.reset();
                continue;
            }
            t.r.stage = "failed";
            t.r.note +=
                (t.r.note.empty() ? "" : "; ") + std::string("failed verification: ") + v.error().message;
            out.fallback_note = t.r.method + " output failed verification: " + v.error().message;
            t.full.reset();
            continue;
        }
        const std::uint64_t whole_cost = t.r.stored_cost;
        t.r.stage = "selected";
        d.chosen = describe_stages(t.full->stages);
        d.setting = t.setting;
        if (t.dict) {
            d.chosen += std::format(" + {} (stream {})", delta ? "delta base" : "dictionary", dict_stream);
            out.dependencies = {dict_stream};
        }
        d.stored_cost = whole_cost;
        const std::size_t measured = static_cast<std::size_t>(
            std::count_if(trials.begin(), trials.end(), [](const Trial& x) { return x.r.measured; }));
        d.reason = std::format(
            "{} under {}: stored {} (ratio {:.3f}); {} candidates, {} sampled, {} compressed in full",
            cfg.objective == config::Objective::minimize_size ? "smallest measured size"
                                                              : "lowest measured cost",
            config::objective_name(cfg.objective), size_text(d.stored_cost),
            static_cast<double>(payload) / static_cast<double>(raw.size()), trials.size(), sampled, measured);
        if (!hint.force_codec.empty())
            d.reason = "format rule '" + hint.rule + "' selects " + t.r.method + "; " + d.reason;

        // Post-winner per-slice split: only when a slow-to-decode codec won a
        // large non-dictionary block, re-optimize independent slices of up to
        // slow_decode_block_cap and adopt them iff total stored cost stays
        // within kSlowDecodeSplitMaxOverheadBps (0.35%) of the whole block.
        const bool try_split =
            hint.allow_split && cfg.slow_decode_block_cap != 0 && raw.size() > cfg.slow_decode_block_cap &&
            !t.dict && is_slow_decode_codec(t.method->info.key, t.params) && !deadline_passed() &&
            !stop.stop_requested() && (effective_mem == 0 || effective_mem >= raw.size() * 3);
        const bool worth_splitting = try_split && slow_decode_block_worth_splitting(hint);
        if (try_split && !worth_splitting) {
            d.reason += "; kept single block (dominant format >= 95%, split skipped)";
        } else if (worth_splitting) {
            for (std::size_t i = 0; i < trials.size(); ++i)
                if (i != *b)
                    trials[i].full.reset();
            const std::uint64_t cap = cfg.slow_decode_block_cap;
            OptimizerConfig slice_cfg = cfg;
            slice_cfg.slow_decode_block_cap = 0;
            BlockHint slice_hint = hint;
            slice_hint.allow_split = false;
            slice_hint.dictionary.reset();
            slice_hint.origins.clear();
            slice_hint.is_slice = true;
            const SlicePlan plan =
                plan_slices(slice_cfg, slice_hint, raw.size(), cap, threads, effective_mem);
            const std::size_t n_slices = plan.count;
            WorkTime slice_time = teller ? time_of_slice(t, contenders, n_slices) : WorkTime();
            const std::uint64_t headroom =
                (whole_cost / 10000ull) * kSlowDecodeSplitMaxOverheadBps +
                ((whole_cost % 10000ull) * kSlowDecodeSplitMaxOverheadBps) / 10000ull;
            const std::uint64_t max_split_cost =
                headroom <= std::numeric_limits<std::uint64_t>::max() - whole_cost
                    ? whole_cost + headroom
                    : std::numeric_limits<std::uint64_t>::max();
            std::uint64_t running_split_cost = 0;
            bool exceeded_early = false;
            std::vector<Result<OptimizedBlock>> slice_results;
            slice_results.reserve(n_slices);
            bool split_aborted = false;
            for (std::size_t s_pos = 0; s_pos < n_slices && !split_aborted;) {
                if (stop.stop_requested())
                    return make_error(ErrorCode::cancelled, "cancelled");
                const std::size_t batch = std::min(plan.at_once, n_slices - s_pos);
                const std::size_t rounds_left = (n_slices - s_pos - batch + plan.at_once - 1) / plan.at_once;
                const auto round_began = Clock::now();
                if (teller) {
                    const WorkTime after(slice_time.clock * static_cast<double>(rounds_left),
                                         slice_time.threads * static_cast<double>(n_slices - s_pos - batch));
                    tell({slice_time.clock, slice_time.threads * static_cast<double>(batch)}, after);
                    slice_hint.after_slice = batch == 1 ? std::optional(after) : std::nullopt;
                }
                auto run_slice = [&](std::size_t si) {
                    return optimize_slice(raw, slice_hint, slice_cfg, stop, cap, si, plan.memory);
                };
                if (batch == 1) {
                    slice_results.push_back(run_slice(s_pos));
                } else {
                    std::vector<TaskHandle<Result<OptimizedBlock>>> fs;
                    fs.reserve(batch - 1);
                    for (std::size_t k = 1; k < batch; ++k)
                        fs.push_back(spawn_task([&run_slice, si = s_pos + k]() { return run_slice(si); }));
                    slice_results.push_back(run_slice(s_pos));
                    for (auto& f : fs)
                        slice_results.push_back(f.get());
                }
                // Those to come take the mean of what was expected and of what the rounds so far took.
                if (const double took = seconds_since(round_began); slice_time.clock > 0) {
                    const std::size_t counted = s_pos / plan.at_once + 2;
                    const double mean =
                        slice_time.clock + (took - slice_time.clock) / static_cast<double>(counted);
                    slice_time = {mean, slice_time.threads * mean / slice_time.clock};
                }
                for (std::size_t k = 0; k < batch; ++k) {
                    const auto& sr = slice_results[s_pos + k];
                    if (!sr) {
                        if (sr.error().code == ErrorCode::cancelled)
                            return std::unexpected(sr.error());
                        split_aborted = true;
                    }
                }
                if (!split_aborted) {
                    for (std::size_t k = 0; k < batch; ++k) {
                        const std::uint64_t sc = slice_results[s_pos + k]->decision.stored_cost;
                        if (running_split_cost > std::numeric_limits<std::uint64_t>::max() - sc) {
                            exceeded_early = true;
                            split_aborted = true;
                            break;
                        }
                        running_split_cost += sc;
                        if (running_split_cost > max_split_cost && s_pos + k + 1 < n_slices) {
                            exceeded_early = true;
                            split_aborted = true;
                            break;
                        }
                    }
                }
                s_pos += batch;
            }
            if (exceeded_early) {
                d.reason += "; kept single block (split exceeded +0.35% overhead limit early)";
            } else if (!split_aborted && slice_results.size() == n_slices) {
                std::uint64_t split_stored_cost = 0;
                std::uint64_t split_raw_total = 0;
                bool overflow = false;
                for (const auto& sr : slice_results) {
                    const std::uint64_t sc = sr->decision.stored_cost;
                    if (split_stored_cost > std::numeric_limits<std::uint64_t>::max() - sc) {
                        overflow = true;
                        break;
                    }
                    split_stored_cost += sc;
                    split_raw_total += sr->block.raw_size;
                }
                if (!overflow && split_raw_total == raw.size()) {
                    const double delta_pct =
                        whole_cost
                            ? 100.0 *
                                  (static_cast<double>(split_stored_cost) - static_cast<double>(whole_cost)) /
                                  static_cast<double>(whole_cost)
                            : 0.0;
                    const bool within_limit = split_stored_cost <= whole_cost ||
                                              (whole_cost != 0 &&
                                               (split_stored_cost - whole_cost) <=
                                                   (std::numeric_limits<std::uint64_t>::max() / 10000ull) &&
                                               (split_stored_cost - whole_cost) * 10000ull <=
                                                   whole_cost * kSlowDecodeSplitMaxOverheadBps);
                    if (within_limit) {
                        take_slices(out, slice_results);
                        for (auto& sr : slice_results)
                            for (auto& sk : sr->skipped_candidates)
                                extra_skips.push_back(std::move(sk));
                        d.stored_cost = split_stored_cost;
                        d.reason += std::format(
                            "; split into {} blocks of up to {} (split {} vs whole {}, {:+.3f}%)", n_slices,
                            size_text(cap), size_text(split_stored_cost), size_text(whole_cost), delta_pct);
                        record();
                        if (!out.fallback_note.empty())
                            d.reason += "; " + out.fallback_note;
                        return out;
                    }
                    d.reason += std::format("; kept single block (split {} vs whole {}, {:+.3f}% > {:.2f}%)",
                                            size_text(split_stored_cost), size_text(whole_cost), delta_pct,
                                            static_cast<double>(kSlowDecodeSplitMaxOverheadBps) / 100.0);
                }
            }
        }
        out.block = std::move(*t.full);
        record();
        if (!out.fallback_note.empty())
            d.reason += "; " + out.fallback_note;
        return out;
    }
}

} // namespace

} // namespace packer::engine
