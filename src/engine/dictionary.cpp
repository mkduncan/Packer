#include "engine/dictionary.hpp"

#include "core/async.hpp"
#include "core/oom_inject.hpp"
#include "core/system_info.hpp"
#include "engine/optimizer.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <format>
#include <future>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <vector>
#include <zdict.h>
#include <zstd.h>
#include <zstd_errors.h>

namespace packer::engine {
namespace {

// The lane's candidate codecs that read a raw dictionary, with parameters
// limited as the optimizer limits them.
std::vector<OptimizerConfig::Candidate> dictionary_codecs(const OptimizerConfig& cfg, const BlockHint& hint,
                                                          std::uint64_t raw_size) {
    std::vector<OptimizerConfig::Candidate> base;
    if (!hint.force_codec.empty()) {
        const MethodEntry* e = Registry::instance().find(hint.force_codec);
        if (auto it = cfg.rule_codecs.find(hint.force_codec); e && e->block && it != cfg.rule_codecs.end())
            base.push_back({e, it->second});
    } else {
        base = cfg.candidates;
    }
    std::vector<OptimizerConfig::Candidate> out;
    for (auto& c : base) {
        if (!c.method->info.raw_dictionary)
            continue;
        if (cfg.max_dictionary) {
            auto q = c.method->block->limit_dictionary(c.params, raw_size, cfg.max_dictionary);
            if (!q)
                continue;
            c.params = std::move(*q);
        }
        if (!c.method->block->check_params(c.params))
            continue;
        if (cfg.codec_memory_budget != 0) {
            auto fitted = c.method->block->fit_memory(c.params, raw_size, cfg.codec_memory_budget);
            if (!fitted)
                continue;
            c.params = std::move(*fitted);
        }
        out.push_back(std::move(c));
    }
    return out;
}

// Non-dictionary candidate codecs fast enough (>= 2 MB/s) to probe alongside
// dictionary codecs so a dictionary is not stored when a non-dictionary codec
// in the profile already beats `codec + dictionary` (L-020).
std::vector<OptimizerConfig::Candidate> rival_codecs(const OptimizerConfig& cfg, const BlockHint& hint,
                                                     std::uint64_t raw_size) {
    if (!hint.force_codec.empty())
        return {};
    std::vector<OptimizerConfig::Candidate> out;
    for (auto c : cfg.candidates) {
        if (c.method->info.raw_dictionary)
            continue;
        if (cfg.max_dictionary) {
            auto q = c.method->block->limit_dictionary(c.params, raw_size, cfg.max_dictionary);
            if (!q)
                continue;
            c.params = std::move(*q);
        }
        if (!c.method->block->check_params(c.params))
            continue;
        if (cfg.codec_memory_budget != 0) {
            auto fitted = c.method->block->fit_memory(c.params, raw_size, cfg.codec_memory_budget);
            if (!fitted)
                continue;
            c.params = std::move(*fitted);
        }
        if (cfg.max_decode_memory &&
            c.method->block->decode_memory(c.params, raw_size) > cfg.max_decode_memory)
            continue;
        if (modeled_speed(c.method->info.key, c.params).encode_mbps < 2.0)
            continue;
        out.push_back(std::move(c));
    }
    return out;
}

struct EncodedSize {
    std::uint64_t size = std::numeric_limits<std::uint64_t>::max();
    std::string codec;
    std::optional<std::string> oom_message;
};

void record_estimate_skip(std::vector<SkippedCandidate>* skipped, const OptimizerConfig& cfg,
                          std::string_view kind, std::string_view key, const std::string& msg) {
    if (!skipped)
        return;
    const std::string cand = std::format("{} ({})", kind, key);
    for (const auto& s : *skipped)
        if (s.kind == "estimate" && s.candidate == cand)
            return;
    const std::string cap = sysinfo::format_memory_cap(cfg.max_memory, cfg.max_task_memory);
    skipped->push_back({"estimate",
                        cand,
                        cap,
                        std::format("skipped {} (out of memory, memory cap {}): {}", cand, cap, msg),
                        std::nullopt,
                        {}});
}

// The output size of one codec on `data`, with `dictionary` as the block's
// dependency when it is not empty (the maximum when encoding fails).
EncodedSize encoded_size(const OptimizerConfig::Candidate& c, ByteSpan data, ByteSpan dictionary) {
    EncodedSize out;
    out.codec = std::string(c.method->info.key);
    if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::estimate_encode, c.method->info.key,
                                             data.size())) {
        out.oom_message = out.codec + ": out of memory";
        return out;
    }
    BlockContext ctx;
    if (!dictionary.empty())
        ctx.dependencies = std::span(&dictionary, 1);
    try {
        auto r = c.method->block->encode(data, c.params, ctx);
        if (r)
            out.size = r->size();
        else if (r.error().code == ErrorCode::out_of_memory)
            out.oom_message = r.error().message;
    } catch (const std::bad_alloc&) {
        out.oom_message = out.codec + ": out of memory";
    }
    return out;
}

// The smallest output of `codecs` on `data`, with `dictionary` as the
// block's dependency when it is not empty.
std::uint64_t smallest(const std::vector<OptimizerConfig::Candidate>& codecs, ByteSpan data,
                       ByteSpan dictionary, const OptimizerConfig& cfg, std::string_view kind,
                       std::vector<SkippedCandidate>* skipped) {
    std::uint64_t best = std::numeric_limits<std::uint64_t>::max();
    for (const auto& c : codecs) {
        const EncodedSize es = encoded_size(c, data, dictionary);
        if (es.oom_message)
            record_estimate_skip(skipped, cfg, kind, es.codec, *es.oom_message);
        best = std::min(best, es.size);
    }
    return best;
}

} // namespace

std::uint64_t training_budget(std::uint64_t dictionary_size) noexcept {
    return std::min<std::uint64_t>(dictionary_size * 32, 8u << 20);
}

Result<Bytes> train_dictionary(ByteSpan data, std::span<const std::size_t> samples, std::uint64_t size,
                               std::uint32_t effort, bool text) {
    if (samples.empty() || data.empty() || size == 0)
        return make_error(ErrorCode::invalid_argument, "dictionary training needs samples");
    if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::dictionary_train,
                                             "dictionary_train", data.size()))
        return make_error(ErrorCode::out_of_memory,
                          "dictionary training: Allocation error : not enough memory");
    Bytes dict;
    try {
        dict.resize(static_cast<std::size_t>(size));
    } catch (const std::bad_alloc&) {
        return make_error(ErrorCode::out_of_memory, "dictionary training: out of memory");
    }
    const auto n = static_cast<unsigned>(samples.size());
    ZDICT_params_t z{};
    z.compressionLevel = 3; // only shapes the entropy tables, which are dropped
    std::size_t r = 0;
    if (effort >= 3 && text) {
        ZDICT_cover_params_t p{};
        p.k = 200;
        p.d = 8;
        p.nbThreads = 1;
        p.zParams = z;
        r = ZDICT_trainFromBuffer_cover(dict.data(), dict.size(), data.data(), samples.data(), n, p);
    } else {
        ZDICT_fastCover_params_t p{};
        p.k = 200;
        p.d = 8;
        p.f = 20;
        p.accel = effort <= 1 ? 10 : 1;
        p.nbThreads = 1;
        p.zParams = z;
        r = ZDICT_trainFromBuffer_fastCover(dict.data(), dict.size(), data.data(), samples.data(), n, p);
    }
    if (ZDICT_isError(r)) {
        const ErrorCode code = ZSTD_getErrorCode(r) == ZSTD_error_memory_allocation
                                   ? ErrorCode::out_of_memory
                                   : ErrorCode::invalid_argument;
        return make_error(code, std::string("dictionary training: ") + ZDICT_getErrorName(r));
    }
    dict.resize(r);
    const std::size_t header = ZDICT_getDictHeaderSize(dict.data(), dict.size());
    if (ZDICT_isError(header) || header >= dict.size()) {
        if (ZDICT_isError(header) && ZSTD_getErrorCode(header) == ZSTD_error_memory_allocation)
            return make_error(ErrorCode::out_of_memory,
                              std::string("dictionary training: ") + ZDICT_getErrorName(header));
        return make_error(ErrorCode::internal, "dictionary training produced no content");
    }
    try {
        return Bytes(dict.begin() + static_cast<std::ptrdiff_t>(header), dict.end());
    } catch (const std::bad_alloc&) {
        return make_error(ErrorCode::out_of_memory, "dictionary training: out of memory");
    }
}

bool dictionary_lane(const OptimizerConfig& cfg, const BlockHint& hint) {
    if (!cfg.dictionaries || cfg.depth < 1 || hint.force_store || hint.lane == "compressed" ||
        hint.lane == "executable" || hint.lane == "object" || hint.lane == "binary")
        return false;
    return !dictionary_codecs(cfg, hint, cfg.dictionary_size).empty();
}

std::uint64_t dictionary_gain(ByteSpan block, ByteSpan dictionary, const OptimizerConfig& cfg,
                              const BlockHint& hint, std::vector<SkippedCandidate>* skipped) {
    const auto codecs = dictionary_codecs(cfg, hint, block.size());
    if (codecs.empty())
        return 0;
    const auto rivals = rival_codecs(cfg, hint, block.size());
    constexpr std::size_t kStep = 1u << 20;
    const std::size_t n1 = std::min(block.size(), kStep), n2 = std::min(block.size(), 2 * kStep);
    // Every encoding is independent: they run at once (D-0046), and the
    // estimate is the same as encoding one after another.
    struct Part {
        std::vector<TaskHandle<EncodedSize>> without, with;
    };
    auto start = [&](ByteSpan part) {
        Part p;
        for (const auto& c : codecs) {
            p.without.push_back(spawn_task([&c, part] { return encoded_size(c, part, {}); }));
            p.with.push_back(
                spawn_task([&c, part, dictionary] { return encoded_size(c, part, dictionary); }));
        }
        for (const auto& r : rivals)
            p.without.push_back(spawn_task([&r, part] { return encoded_size(r, part, {}); }));
        return p;
    };
    auto gain = [&](Part& p) {
        std::uint64_t without = std::numeric_limits<std::uint64_t>::max(), with = without;
        for (auto& f : p.without) {
            const EncodedSize es = f.get();
            if (es.oom_message)
                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);
            without = std::min(without, es.size);
        }
        for (auto& f : p.with) {
            const EncodedSize es = f.get();
            if (es.oom_message)
                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);
            with = std::min(with, es.size);
        }
        return without > with && without != std::numeric_limits<std::uint64_t>::max() ? without - with : 0;
    };
    auto gain_seq = [&](ByteSpan part) {
        std::uint64_t without = std::numeric_limits<std::uint64_t>::max(), with = without;
        for (const auto& c : codecs) {
            const EncodedSize es = encoded_size(c, part, {});
            if (es.oom_message)
                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);
            without = std::min(without, es.size);
        }
        for (const auto& c : codecs) {
            const EncodedSize es = encoded_size(c, part, dictionary);
            if (es.oom_message)
                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);
            with = std::min(with, es.size);
        }
        for (const auto& r : rivals) {
            const EncodedSize es = encoded_size(r, part, {});
            if (es.oom_message)
                record_estimate_skip(skipped, cfg, "dictionary gain estimate", es.codec, *es.oom_message);
            without = std::min(without, es.size);
        }
        return without > with && without != std::numeric_limits<std::uint64_t>::max() ? without - with : 0;
    };
    if (cfg.codec_memory_budget != 0) {
        const std::uint64_t g1 = gain_seq(block.first(n1));
        if (block.size() <= kStep)
            return g1;
        const std::uint64_t g2 = gain_seq(block.first(n2));
        if (block.size() <= n2 || g2 <= g1)
            return g2;
        const double per_byte = static_cast<double>(g2 - g1) / static_cast<double>(n2 - kStep);
        return g2 + static_cast<std::uint64_t>(per_byte * static_cast<double>(block.size() - n2));
    }
    Part first = start(block.first(n1));
    std::optional<Part> second;
    if (block.size() > kStep)
        second = start(block.first(n2));
    const std::uint64_t g1 = gain(first);
    if (!second)
        return g1;
    const std::uint64_t g2 = gain(*second);
    if (block.size() <= n2 || g2 <= g1)
        return g2;
    const double per_byte = static_cast<double>(g2 - g1) / static_cast<double>(n2 - kStep);
    return g2 + static_cast<std::uint64_t>(per_byte * static_cast<double>(block.size() - n2));
}

bool delta_lane(const OptimizerConfig& cfg, const BlockHint& hint) {
    if (cfg.depth < 1 || hint.force_store || hint.lane == "compressed")
        return false;
    if (hint.force_codec.empty() && !cfg.delta_readers.empty())
        return true;
    const auto codecs = dictionary_codecs(cfg, hint, 1u << 20);
    return std::any_of(codecs.begin(), codecs.end(), [](const auto& c) {
        return c.method->info.key == "zstd" || c.method->info.key == "brotli";
    });
}

DeltaEstimate delta_estimate(ByteSpan target, ByteSpan fresh, ByteSpan base, const OptimizerConfig& cfg,
                             std::vector<SkippedCandidate>* skipped) {
    DeltaEstimate out{fresh.size(), target.size()};
    const MethodEntry* e = nullptr;
    ParamValues p;
    for (const std::string_view key : {"zstd", "brotli"}) {
        for (const auto& c : cfg.candidates)
            if (c.method && c.method->info.key == key) {
                e = c.method;
                p = c.params;
                break;
            }
        if (e)
            break;
    }
    if (!e && !cfg.delta_readers.empty()) {
        e = cfg.delta_readers.front().method;
        p = cfg.delta_readers.front().params;
    }
    if (!e) {
        e = Registry::instance().find("zstd");
        if (e && e->block)
            p = default_params(e->info);
    }
    if (!e || !e->block)
        return out;
    const BlockMethod& m = *e->block;
    if (!p.empty())
        p[0] = std::clamp<std::int64_t>(p[0], 1, e->info.key == "brotli" ? 5 : 6);
    if (cfg.max_dictionary)
        if (auto q = m.limit_dictionary(p, target.size(), cfg.max_dictionary))
            p = std::move(*q);
    if (cfg.codec_memory_budget != 0) {
        if (auto q = m.fit_memory(p, target.size(), cfg.codec_memory_budget))
            p = std::move(*q);
        else
            return out;
    }
    // Compressed size of `data` after `prefix` (none when empty).
    auto size_after = [&](ByteSpan data, ByteSpan prefix) -> std::uint64_t {
        BlockContext ctx;
        ParamValues q = p;
        if (!prefix.empty()) {
            ctx.dependencies = std::span(&prefix, 1);
            q = m.reach_dependency(p, data.size(), prefix.size());
            if ((cfg.max_dictionary &&
                 m.dictionary_size(q, data.size() + prefix.size()) > cfg.max_dictionary) ||
                (cfg.codec_memory_budget &&
                 m.encode_memory(q, data.size()) + prefix.size() > cfg.codec_memory_budget))
                q = p;
        }
        try {
            Result<Bytes> r =
                ::packer::testing::should_inject_oom(::packer::testing::OomPoint::delta_estimate, e->info.key,
                                                     data.size())
                    ? make_error(ErrorCode::out_of_memory, std::string(e->info.key) + ": out of memory")
                    : m.encode(data, q, ctx);
            if (!r) {
                if (r.error().code == ErrorCode::out_of_memory)
                    record_estimate_skip(skipped, cfg, "delta estimate", e->info.key, r.error().message);
                return data.size();
            }
            return std::min<std::uint64_t>(r->size(), data.size());
        } catch (const std::bad_alloc&) {
            record_estimate_skip(skipped, cfg, "delta estimate", e->info.key,
                                 std::string(e->info.key) + ": out of memory");
            return data.size();
        }
    };
    out.without = size_after(fresh, {});
    out.with = size_after(target, base);
    return out;
}

std::uint64_t dictionary_cost(ByteSpan dictionary, const OptimizerConfig& cfg, const BlockHint& hint,
                              std::vector<SkippedCandidate>* skipped) {
    // Block header and descriptor (block_overhead), one chunk descriptor
    // (block, offset, length, 32-byte digest) and one stored-stream
    // descriptor, each in both index copies.
    constexpr std::uint64_t kChunk = 4 + 4 + 4 + 32, kStream = 1 + 4 + 2 + 4;
    const auto codecs = dictionary_codecs(cfg, hint, dictionary.size());
    const std::uint64_t payload = std::min<std::uint64_t>(
        smallest(codecs, dictionary, {}, cfg, "dictionary cost estimate", skipped), dictionary.size());
    return payload + block_overhead({}, dictionary.size(), payload, dictionary.size()) +
           2 * (kChunk + kStream);
}

} // namespace packer::engine
