// Fuzz target: opening an arbitrary file as an archive and reconstructing
// every stream under tight resource limits. Any outcome other than success or
// a structured error (crash, hang, unbounded allocation) is a defect.
// Encrypted archives are opened with the password of the encrypted seeds.
// An update packs bytes with the methods that the archive names for its blocks.
// That is done here too: what comes out must decode to what went in.
#include "archive/codec.hpp"
#include "archive/pipeline.hpp"
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "engine/optimizer.hpp"
#include "filesystem/file.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>

using namespace packer;
using namespace packer::archive;

namespace {
// Per-process scratch file, removed at exit.
struct Scratch {
    std::filesystem::path path;
    Scratch() {
        std::random_device rd;
        path = std::filesystem::temp_directory_path() /
               ("packer-fuzz-archive-" + std::to_string(rd()) + std::to_string(rd()) + ".pkra");
    }
    ~Scratch() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
} g_scratch;

void append_decoded(Bytes& out, const EncodedBlock& b) {
    BlockDesc d;
    d.raw_size = b.raw_size;
    d.stored_size = b.payload.size();
    d.stages = b.stages;
    d.decode_memory = b.decode_memory;
    Bytes raw(static_cast<std::size_t>(b.raw_size));
    if (!decode_block(b.payload, d, raw, {}))
        std::abort();
    out.insert(out.end(), raw.begin(), raw.end());
}

void pack_with_method_of(const BlockDesc& b, const Bytes& raw) {
    static const engine::OptimizerConfig cfg = [] {
        auto c = engine::make_optimizer_config(*config::find_builtin("Maximum"), true,
                                               std::chrono::steady_clock::now());
        c.min_recorded = 0;
        c.slow_decode_block_cap = 1024;
        return c;
    }();
    engine::BlockHint hint;
    hint.lane = "all";
    hint.allow_split = true;
    hint.origins = {{0, raw.size(),
                     std::make_shared<const engine::OldBlock>(
                         engine::OldBlock{b.stages, b.raw_size, b.stored_size, !b.dependencies.empty()})}};
    const auto r = engine::pack_as_before(raw, hint, cfg, {}, 1, 0);
    if (!r || !*r)
        return;
    Bytes back;
    append_decoded(back, (*r)->block);
    for (const auto& extra : (*r)->extra_blocks)
        append_decoded(back, extra);
    if (back != raw)
        std::abort();
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto& path = g_scratch.path;
    {
        // Scratch file: plain truncating write (no sync) keeps executions fast.
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
        if (!f)
            return 0;
    }
    ReadLimits lim;
    lim.max_index_raw = 1u << 22;
    lim.max_block_memory = 1u << 24;
    lim.max_whole_stream = 1u << 24;
    lim.block_cache_bytes = 1u << 22;
    lim.max_kdf_memory = 1u << 16; // Argon2id within milliseconds
    auto r = ArchiveReader::open(path, lim, [] { return SecretBytes::copy("fuzz"); });
    if (r) {
        std::uint64_t budget = 1u << 26; // total bytes reconstructed per input
        for (std::uint64_t s = 0; s < r->index().streams.size() && budget > 0; ++s) {
            (void)r->read_stream(s, [&](ByteSpan b) -> Status {
                if (b.size() > budget)
                    return make_error(ErrorCode::limit_exceeded, "fuzz budget");
                budget -= b.size();
                return {};
            });
        }
        for (std::uint64_t b = 0; b < r->index().blocks.size(); ++b)
            (void)r->check_block(b);
        const Bytes raw(data, data + std::min<std::size_t>(size, 3000));
        for (std::size_t b = 0; b < std::min<std::size_t>(r->index().blocks.size(), 4); ++b)
            pack_with_method_of(r->index().blocks[b], raw);
    }
    return 0;
}
