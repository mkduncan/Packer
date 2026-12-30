#include "archive/pipeline.hpp"

#include "core/checked.hpp"
#include "core/oom_inject.hpp"
#include "core/prof.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <format>
#include <new>

namespace packer::archive {
namespace {

struct ResolvedStage {
    const BlockMethod* method;
    ParamValues params;
};

Result<ResolvedStage> resolve(const Stage& st) {
    const auto& reg = Registry::instance();
    const BlockMethod* m = reg.block_method(st.method.id);
    if (!m || !reg.can_decode(st.method.id, st.method.version)) {
        const auto* e = reg.find(st.method.id);
        std::string name = e ? std::string(e->info.key) : std::format("method 0x{:04x}", st.method.id);
        std::string why = e && e->availability != Availability::available
                              ? " (" + std::string(e->unavailable_reason) + ")"
                              : "";
        return make_error(ErrorCode::unsupported, "block method " + name + " version " +
                                                      std::to_string(st.method.version) +
                                                      " is not available in this build" + why);
    }
    PACKER_TRY_ASSIGN(ParamValues p, parse_params(m->info(), st.params));
    if (auto st_ok = m->check_params(p); !st_ok)
        return make_error(ErrorCode::corrupt, st_ok.error().message);
    return ResolvedStage{m, std::move(p)};
}

Status validate_pipeline_shape(const std::vector<ResolvedStage>& resolved) {
    for (std::size_t i = 0; i < resolved.size(); ++i) {
        const bool last = i + 1 == resolved.size();
        const MethodKind kind = resolved[i].method->info().kind;
        if (last ? (kind != MethodKind::codec) : (kind != MethodKind::filter))
            return make_error(ErrorCode::corrupt,
                              "block: pipeline must be zero or more filters followed by one codec");
    }
    return {};
}

} // namespace

Result<EncodedBlock> encode_block(ByteSpan raw, std::span<const StageSpec> stages, const BlockContext& ctx) {
    if (stages.empty() || stages.size() > limits::max_stages)
        return make_error(ErrorCode::invalid_argument, "pipeline: stage count out of range");
    if (raw.size() > limits::max_block_raw)
        return make_error(ErrorCode::limit_exceeded, "pipeline: block too large");
    EncodedBlock out;
    out.raw_size = raw.size();
    std::string prof_name;
    for (const auto& s : stages) {
        prof_name += (prof_name.empty() ? "" : "+") + std::string(s.method->info().key);
        for (const auto v : s.params)
            prof_name += ":" + std::to_string(v);
    }
    prof::Span prof_span("enc", prof_name + (ctx.dependencies.empty() ? "" : "+dict"), raw.size());
    Bytes current;
    ByteSpan input = raw;
    std::uint64_t mem = 0;
    for (std::size_t i = 0; i < stages.size(); ++i) {
        const auto& spec = stages[i];
        if (!spec.method)
            return make_error(ErrorCode::invalid_argument, "pipeline: null method");
        const MethodInfo& info = spec.method->info();
        const bool last = i + 1 == stages.size();
        if (!ctx.dependencies.empty() &&
            (stages.size() != 1 || !info.raw_dictionary || ctx.dependencies.size() != 1))
            return make_error(ErrorCode::invalid_argument,
                              "pipeline: dependencies given to a stage that does not read them");
        if (last != (info.kind == MethodKind::codec))
            return make_error(ErrorCode::invalid_argument, "pipeline: the last stage must be the only codec");
        if (!info.has_encoder)
            return make_error(ErrorCode::unsupported, "pipeline: no encoder for " + std::string(info.key));
        if (input.size() > info.max_input)
            return make_error(ErrorCode::limit_exceeded,
                              std::string(info.key) + ": input exceeds method limit");
        if (spec.params.size() != info.params.size())
            return make_error(ErrorCode::invalid_argument,
                              std::string(info.key) + ": parameter count mismatch");
        // Round-trip the parameters through their stored form so the encoder
        // sees exactly what a decoder will see.
        Stage st;
        st.method = {info.id, info.version};
        st.params = serialize_params(info, spec.params);
        st.input_size = input.size();
        PACKER_TRY_STATUS(parse_params(info, st.params));
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::block_encode, info.key,
                                                 input.size()))
            return make_error(ErrorCode::out_of_memory, std::string(info.key) + ": out of memory");
        Bytes next;
        try {
            PACKER_TRY_ASSIGN(next, spec.method->encode(input, spec.params, ctx));
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory, std::string(info.key) + ": out of memory");
        }
        mem = std::max(mem, spec.method->decode_memory(spec.params, input.size()));
        out.stages.push_back(std::move(st));
        current = std::move(next);
        input = current;
    }
    out.payload = std::move(current);
    if (out.payload.capacity() > out.payload.size() + (1u << 20))
        out.payload.shrink_to_fit();
    out.decode_memory = mem;
    prof_span.out = out.payload.size();
    return out;
}

Status decode_block(ByteSpan payload, const BlockDesc& desc, MutableByteSpan out, const BlockContext& ctx) {
    if (desc.stages.empty() || desc.stages.size() > limits::max_stages)
        return make_error(ErrorCode::corrupt, "block: invalid stage count");
    if (out.size() != desc.raw_size || desc.stages.front().input_size != desc.raw_size)
        return make_error(ErrorCode::corrupt, "block: size mismatch");
    std::vector<ResolvedStage> resolved;
    resolved.reserve(desc.stages.size());
    for (const auto& st : desc.stages) {
        PACKER_TRY_ASSIGN(ResolvedStage r, resolve(st));
        resolved.push_back(std::move(r));
    }
    PACKER_TRY_STATUS(validate_pipeline_shape(resolved));
    std::string prof_name;
    for (const auto& r : resolved) {
        prof_name += (prof_name.empty() ? "" : "+") + std::string(r.method->info().key);
        for (const auto v : r.params)
            prof_name += ":" + std::to_string(v);
    }
    const prof::Span prof_span("dec", prof_name, payload.size());
    // Only a codec that reads a raw dictionary may be given dependencies,
    // and then only alone (methods.md: filters never read them).
    if (!desc.dependencies.empty() &&
        (desc.stages.size() != 1 || !resolved.front().method->info().raw_dictionary ||
         desc.dependencies.size() != 1))
        return make_error(ErrorCode::corrupt, "block: dependencies given to a stage that does not read them");
    // Decode from the last stage (the codec) back to the first filter.
    Bytes bufs[2];
    int next_buf = 0;
    ByteSpan input = payload;
    for (std::size_t k = desc.stages.size(); k-- > 0;) {
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const auto& st = desc.stages[k];
        const auto& r = resolved[k];
        if (st.input_size > r.method->info().max_input)
            return make_error(ErrorCode::corrupt, "block: stage size exceeds method limit");
        MutableByteSpan target;
        if (k == 0) {
            target = out;
        } else {
            Bytes& buf = bufs[next_buf];
            next_buf ^= 1;
            try {
                buf.resize(static_cast<std::size_t>(st.input_size));
            } catch (const std::bad_alloc&) {
                return make_error(ErrorCode::out_of_memory,
                                  std::string(r.method->info().key) + ": out of memory");
            }
            target = buf;
        }
        if (::packer::testing::should_inject_oom(::packer::testing::OomPoint::block_decode,
                                                 r.method->info().key, st.input_size))
            return make_error(ErrorCode::out_of_memory,
                              std::string(r.method->info().key) + ": out of memory");
        try {
            PACKER_TRY_STATUS(r.method->decode(input, target, r.params, ctx));
        } catch (const std::bad_alloc&) {
            return make_error(ErrorCode::out_of_memory,
                              std::string(r.method->info().key) + ": out of memory");
        }
        input = target;
    }
    return {};
}

Result<std::uint64_t> block_decode_memory(const BlockDesc& desc) {
    if (desc.stages.empty() || desc.stages.size() > limits::max_stages)
        return make_error(ErrorCode::corrupt, "block: invalid stage count");
    std::vector<ResolvedStage> resolved;
    resolved.reserve(desc.stages.size());
    std::uint64_t stage_mem = desc.decode_memory;
    bool all_available = true;
    for (const auto& st : desc.stages) {
        auto r = resolve(st);
        if (!r) {
            // Keep planning functional when a stage method is unavailable in this build
            // so extract/verify reports the real ErrorCode::unsupported during decode (D-06).
            if (r.error().code == ErrorCode::unsupported) {
                all_available = false;
                continue;
            }
            return std::unexpected(r.error());
        }
        stage_mem = std::max(stage_mem, r->method->decode_memory(r->params, st.input_size));
        resolved.push_back(std::move(*r));
    }
    if (all_available)
        PACKER_TRY_STATUS(validate_pipeline_shape(resolved));
    std::uint64_t total = desc.raw_size;
    std::uint64_t largest_intermediate = 0;
    for (std::size_t k = 1; k < desc.stages.size(); ++k)
        largest_intermediate = std::max(largest_intermediate, desc.stages[k].input_size);
    // Two ping-pong buffers at most.
    const auto inter = checked_mul(largest_intermediate, desc.stages.size() > 2 ? 2 : 1);
    if (!inter)
        return make_error(ErrorCode::corrupt, "block: memory overflow");
    const auto sum = checked_add(total, *inter);
    if (!sum)
        return make_error(ErrorCode::corrupt, "block: memory overflow");
    const auto all = checked_add(*sum, stage_mem);
    if (!all)
        return make_error(ErrorCode::corrupt, "block: memory overflow");
    return *all;
}

} // namespace packer::archive
