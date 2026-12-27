#include "registry/method.hpp"

#include "core/serialize.hpp"

namespace packer {

std::string_view method_kind_name(MethodKind k) noexcept {
    switch (k) {
    case MethodKind::codec:
        return "codec";
    case MethodKind::filter:
        return "filter";
    case MethodKind::transform:
        return "transform";
    }
    return "unknown";
}

std::string_view tier_name(Tier t) noexcept {
    switch (t) {
    case Tier::core:
        return "core";
    case Tier::extended:
        return "extended";
    case Tier::experimental:
        return "experimental";
    }
    return "unknown";
}

ParamValues default_params(const MethodInfo& info) {
    ParamValues v;
    v.reserve(info.params.size());
    for (const auto& p : info.params)
        v.push_back(p.def);
    return v;
}

Bytes serialize_params(const MethodInfo& info, const ParamValues& values) {
    Writer w;
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < info.params.size(); ++i)
        if (info.params[i].stored)
            ++n;
    w.varint(n);
    for (std::size_t i = 0; i < info.params.size(); ++i) {
        if (!info.params[i].stored)
            continue;
        w.varint(i);
        w.svarint(i < values.size() ? values[i] : info.params[i].def);
    }
    return w.take();
}

Result<ParamValues> parse_params(const MethodInfo& info, ByteSpan stored) {
    ParamValues v = default_params(info);
    Reader r(stored, "method parameters");
    PACKER_TRY_ASSIGN(const std::uint64_t n, r.varint_max(info.params.size(), "parameter count"));
    std::uint64_t last = 0;
    for (std::uint64_t k = 0; k < n; ++k) {
        PACKER_TRY_ASSIGN(const std::uint64_t idx, r.varint());
        if (idx >= info.params.size() || !info.params[idx].stored || (k > 0 && idx <= last))
            return r.fail("invalid parameter index for " + std::string(info.key));
        last = idx;
        PACKER_TRY_ASSIGN(const std::int64_t val, r.svarint());
        const auto& spec = info.params[idx];
        if (val < spec.min || val > spec.max)
            return r.fail("parameter '" + std::string(spec.key) + "' out of range for " +
                          std::string(info.key));
        v[idx] = val;
    }
    PACKER_TRY_STATUS(r.expect_end());
    return v;
}

std::optional<std::size_t> param_index(const MethodInfo& info, std::string_view key) {
    for (std::size_t i = 0; i < info.params.size(); ++i)
        if (info.params[i].key == key)
            return i;
    return std::nullopt;
}

PartRun PartSource::run(std::size_t, std::uint64_t, std::uint64_t limit) {
    return {limit, false};
}

Result<Bytes> StreamTransform::inverse_from(PartSource& parts, ByteSpan params, std::uint64_t expected_size,
                                            const TransformContext& ctx) const {
    std::vector<PartView> views;
    std::vector<ByteSpan> spans;
    views.reserve(parts.count());
    spans.reserve(parts.count());
    for (std::size_t i = 0; i < parts.count(); ++i) {
        PACKER_TRY_ASSIGN(PartView v, parts.read(i, 0, parts.size(i)));
        // A view of a slice would keep the whole block in memory until the end.
        if (v.owner && v.owner->size() != v.bytes.size()) {
            v.copy.assign(v.bytes.begin(), v.bytes.end());
            v.bytes = v.copy;
            v.owner.reset();
        }
        views.push_back(std::move(v));
        spans.push_back(views.back().bytes);
    }
    return inverse(spans, params, expected_size, ctx);
}

std::optional<std::uint64_t> StreamTransform::working_memory(std::span<const ByteSpan>) const {
    return 0;
}

std::uint64_t BlockMethod::decode_memory(const ParamValues&, std::uint64_t raw_size) const {
    return raw_size;
}

std::uint64_t BlockMethod::encode_memory(const ParamValues& p, std::uint64_t raw_size) const {
    return decode_memory(p, raw_size) + raw_size * 2;
}

} // namespace packer
