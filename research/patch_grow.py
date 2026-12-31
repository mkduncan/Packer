"""Prototype: a solid block grows past the profile's size (up to 128 MiB) while its content repeats over a long distance, or while one file fills it. No change of the format."""
import pathlib
def edit(name, pairs):
    p = pathlib.Path(name); s = p.read_text(encoding="utf-8")
    for a, b in pairs:
        assert s.count(a) == 1, (name, a, s.count(a)); s = s.replace(a, b)
    p.write_text(s, encoding="utf-8")
edit("src/engine/create_internal.hpp", [("        std::uint64_t sealed = 0;\n    };", "        std::uint64_t sealed = 0;\n        std::uint64_t limit = 0; // raw bytes, when the block may grow past the profile's size\n    };\n    bool may_grow(const Lane& L) const;"),])
edit("src/engine/create.cpp", [
    ("        const auto block_size = static_cast<std::size_t>(L.hint.block_size(block_size_));\n", "        const auto block_size = static_cast<std::size_t>(std::max(L.limit, L.hint.block_size(block_size_)));\n"),
    ("        if (L.buf.size() == block_size) {\n            PACKER_TRY_STATUS(seal(L));", "        if (L.buf.size() == block_size && may_grow(L)) {\n            L.limit = std::uint64_t{block_size} * 2;\n        } else if (L.buf.size() == block_size) {\n            PACKER_TRY_STATUS(seal(L));"),
    ("Status Builder::seal(Lane& L) {\n    close_chunk(L);\n", r'''// Whether more of the same would be better off in this block: one file fills most of
// it, or its second half repeats the first over a distance that a new block would cut.
bool Builder::may_grow(const Lane& L) const {
    constexpr std::size_t kWindow = 32, kMost = std::size_t{128} << 20;
    const std::size_t n = L.buf.size();
    if (L.hint.max_block || n * 2 > kMost || n < (std::size_t{16} << 20) || !L.open || std::uint64_t{n} * 2 > open_budget_)
        return false;
    if (all_chunks_[static_cast<std::size_t>(*L.open)].length >= n / 4 * 3) {
        std::fprintf(stderr, "GROW %s %zu one file\n", L.hint.lane.c_str(), n >> 20);
        return true;
    }
    auto load = [&](std::size_t i) { std::uint64_t v; std::memcpy(&v, L.buf.data() + i, 8); return v; };
    auto sampled = [&](std::size_t i) -> std::uint64_t { // 0, or the hash of the window at i for one position in 256, chosen by content
        const std::uint64_t a = load(i);
        if (((a * 0x9E3779B97F4A7C15ull) >> 56) != 0 || a == load(i + 8))
            return 0;
        return ((a * 0xC2B2AE3D27D4EB4Full ^ load(i + 8)) * 0x9E3779B97F4A7C15ull ^ load(i + 16)) * 0xD6E8FEB86659FD93ull ^ load(i + 24);
    };
    std::vector<std::uint64_t> first;
    for (std::size_t i = 0; i + kWindow <= n / 2; ++i)
        if (const auto h = sampled(i))
            first.push_back(h);
    std::sort(first.begin(), first.end());
    std::size_t seen = 0, all = 0;
    for (std::size_t i = n / 2; i + kWindow <= n; ++i)
        if (const auto h = sampled(i)) {
            ++all;
            seen += std::binary_search(first.begin(), first.end(), h);
        }
    std::fprintf(stderr, "GROW %s %zu repeats %.1f%% of %zu\n", L.hint.lane.c_str(), n >> 20, all ? 100.0 * static_cast<double>(seen) / static_cast<double>(all) : 0.0, all);
    return all > 1000 && seen * 8 >= all;
}

Status Builder::seal(Lane& L) {
    close_chunk(L);
    L.limit = 0;
''')])
s = pathlib.Path("src/engine/create.cpp"); s.write_text("#include <cstdio>\n#include <cstring>\n" + s.read_text(encoding="utf-8"), encoding="utf-8")
# Zstandard's own matcher does not look far enough back in a block of this size
edit("src/engine/optimizer.cpp", [("        const BlockMethod& m = *e->block;\n        clamp_small_block_params(e->info.key, params, raw.size());\n", "        const BlockMethod& m = *e->block;\n        clamp_small_block_params(e->info.key, params, raw.size());\n        if (e->info.key == \"zstd\" && raw.size() > (std::size_t{48} << 20) && params.size() > 2)\n            params[2] = 1;\n")])
import sys
if "repeats-only" in sys.argv: # one file that fills the block is no reason to grow
    edit("src/engine/create.cpp", [("    if (all_chunks_[static_cast<std::size_t>(*L.open)].length >= n / 4 * 3) {", "    if (false) {")])
print("patched")
