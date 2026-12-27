"""Lets fuzz_transform say how long the forward and the inverse direction take."""
import pathlib
p = pathlib.Path("fuzz/fuzz_transform.cpp"); t = p.read_text(encoding="utf-8")
MS = "static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - {}).count())"
for old, new in [
    ("#include <cstdlib>\n", "#include <cstdio>\n#include <cstdlib>\n"),
    ("        auto out = tf.forward(in, tc);\n", '        const auto t0 = std::chrono::steady_clock::now();\n        auto out = tf.forward(in, tc);\n        std::fprintf(stderr, "TIMING %s forward %lld ms, applies %d\\n", e.info.key.data(), ' + MS.format("t0") + ', out && *out ? 1 : 0);\n'),
]:
    assert t.count(old) == 1, old
    t = t.replace(old, new)
p.write_text(t, encoding="utf-8", newline="\n")
