import pathlib
p = pathlib.Path("src/engine/create.cpp"); s = p.read_text()
a = "    return all >= 64 && seen * 8 >= all;"
assert s.count(a) == 1
log = '    std::fprintf(stderr, "GROW block %zu of %zu windows %zu distinct %zu seen", block.size(), all, second.size(), seen);\n    std::fputc(10, stderr);\n'
p.write_text(s.replace(a, log + a).replace("#include <cstring>", "#include <cstdio>\n#include <cstring>", 1))
