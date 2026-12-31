"""Prototype, after patch_fast.py: Brotli stays in Maximum, but a block is packed with it in full only when its sample is at least 3% smaller than every other method's."""
import pathlib
def edit(name, pairs):
    p = pathlib.Path(name); s = p.read_text(encoding="utf-8")
    for a, b in pairs:
        assert s.count(a) == 1, (name, a, s.count(a)); s = s.replace(a, b)
    p.write_text(s, encoding="utf-8")
edit("src/config/profile.cpp", [('        {{"lzma2", "preset", 9},\n         {"bsc", "", 0},', '        {{"lzma2", "preset", 9},\n         {"brotli", "quality", 11},\n         {"bsc", "", 0},'),
    ('    v.back().codecs["lzma2"].params["encoder"] = 1;\n', '    v.back().codecs["brotli"].params["lgwin"] = 26;\n    v.back().codecs["lzma2"].params["encoder"] = 1;\n')])
edit("src/engine/optimizer.cpp", [("    // The top candidates, plus any whose sample was the whole block (already measured).\n", """    std::erase_if(order, [&](std::size_t i) {
        const Trial& t = trials[i];
        return t.method && t.method->info.key == "brotli" && !t.full &&
               std::any_of(trials.begin(), trials.end(), [&](const Trial& o) {
                   return o.method && o.method->info.key != "brotli" && usable(o) && o.r.sample_out && o.r.sample_out * 100 <= t.r.sample_out * 103;
               });
    });
    // The top candidates, plus any whose sample was the whole block (already measured).
""")])
print("patched: brotli by its sample")
