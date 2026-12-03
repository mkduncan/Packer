// Block pipelines (Section 10): a block is encoded by zero or more reversible
// filters followed by exactly one codec. The same decode routine serves
// extraction, verification, and the writer's own post-encode check, so the
// path that verifies an archive is the path that restores it.
#pragma once

#include "archive/format.hpp"
#include "core/error.hpp"
#include "registry/method.hpp"

#include <span>

namespace packer::archive {

struct StageSpec {
    const BlockMethod* method = nullptr;
    ParamValues params; // index-aligned with method->info().params
};

struct EncodedBlock {
    Bytes payload;
    std::uint64_t raw_size = 0;
    std::uint64_t decode_memory = 0;
    std::vector<Stage> stages; // encode order
};

// Runs the stages in order. The last stage must be a codec; earlier stages
// must be filters. Parameters are validated against each method's schema.
Result<EncodedBlock> encode_block(ByteSpan raw, std::span<const StageSpec> stages, const BlockContext& ctx);

// Decodes a block payload into `out` (exactly desc.raw_size bytes). Every
// stage's method must be compiled into this build; unknown methods are
// reported as unsupported, never guessed.
Status decode_block(ByteSpan payload, const BlockDesc& desc, MutableByteSpan out, const BlockContext& ctx);

// Memory a block needs to decode (output buffer, intermediate buffers, and the
// largest per-stage decoder requirement).
Result<std::uint64_t> block_decode_memory(const BlockDesc& desc);

} // namespace packer::archive
