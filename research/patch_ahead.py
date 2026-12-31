"""Prototype (an oracle): files that are rebuilt from their parts are rebuilt side by side, all of them, not only the first 16 MiB. It holds more memory than a window that moves along would."""
import pathlib
def edit(name, pairs):
    p = pathlib.Path(name); s = p.read_text(encoding="utf-8")
    for a, b in pairs:
        assert s.count(a) == 1, (name, a, s.count(a)); s = s.replace(a, b)
    p.write_text(s, encoding="utf-8")
edit("src/engine/extract.cpp", [("std::min<std::uint64_t>(o_.decode_ahead_bytes / 4, 16ull << 20)", "std::max<std::uint64_t>(o_.decode_ahead_bytes / 4, 1ull << 30)")])
edit("src/archive/reader.cpp", [("std::min<std::uint64_t>(4ull << 20, budget)", "std::min<std::uint64_t>(64ull << 20, budget)"),
    ("std::min<std::uint64_t>(limits_.block_cache_bytes / 2, 64ull << 20)", "1ull << 30"),
    ("constexpr std::size_t kMaxDirectInputs = 32;", "constexpr std::size_t kMaxDirectInputs = 100000;"),
    ("constexpr std::size_t kMaxSubStreamsPerItem = 64;", "constexpr std::size_t kMaxSubStreamsPerItem = 100000;"),
    ("constexpr std::size_t kMaxTotalSubStreams = 256;", "constexpr std::size_t kMaxTotalSubStreams = 1u << 20;")])
print("patched: ahead")
