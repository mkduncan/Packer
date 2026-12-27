"""Lets fuzz_transform say how long the forward and the inverse direction take, and each Zopfli encoding within them."""
import pathlib

def edit(path, pairs):
    p = pathlib.Path(path); t = p.read_text(encoding="utf-8")
    for old, new in pairs:
        assert t.count(old) == 1, (path, t.count(old), old)
        t = t.replace(old, new)
    p.write_text(t, encoding="utf-8", newline="\n")

MS = "static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - {}).count())"
edit("fuzz/fuzz_transform.cpp", [
    ("#include <cstdlib>\n", "#include <cstdio>\n#include <cstdlib>\n"),
    ("        auto out = tf.forward(in, tc);\n", '        const auto t0 = std::chrono::steady_clock::now();\n        auto out = tf.forward(in, tc);\n        std::fprintf(stderr, "TIMING %s forward %lld ms, applies %d\\n", e.info.key.data(), ' + MS.format("t0") + ', out && *out ? 1 : 0);\n'),
    ("        auto back = tf.inverse(parts, (*out)->params, in.size(), tc);\n", '        const auto t1 = std::chrono::steady_clock::now();\n        auto back = tf.inverse(parts, (*out)->params, in.size(), tc);\n        std::fprintf(stderr, "TIMING inverse %lld ms\\n", ' + MS.format("t1") + ');\n'),
])
edit("src/transforms/deflate_rebuild.cpp", [
    ("        if (!packer_zopfli_deflate(&zo, 2, 1, data.data(), data.size(), &bp, &out, &size)) {\n",
     '        const auto z0 = std::chrono::steady_clock::now();\n        const bool z_ok = packer_zopfli_deflate(&zo, 2, 1, data.data(), data.size(), &bp, &out, &size);\n        std::fprintf(stderr, "TIMING zopfli strategy %d iterations %d bytes %zu: %lld ms\\n", int(p.strategy), int(p.level), data.size(), ' + MS.format("z0") + ');\n        if (!z_ok) {\n'),
    ('#include <zopfli/deflate.h>\n', '#include <zopfli/deflate.h>\n#include <chrono>\n#include <cstdio>\n'),
])
print("patched")
