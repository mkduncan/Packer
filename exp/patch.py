import pathlib
p = pathlib.Path("src/engine/create.cpp"); s = p.read_text()
def one(a, b):
    global s
    assert s.count(a) == 1, a
    s = s.replace(a, b)
one("    constexpr std::size_t kWindow = 32;\n", "    std::size_t kWindow = 32;\n    bool grow = false;\n    for (const std::size_t W : {256u, 128u, 64u, 32u}) { kWindow = W;\n")
one("        for (const std::size_t k : {8u, 16u, 24u})\n", "        for (std::size_t k = 8; k < kWindow; k += 8)\n")
a = "    return all >= 64 && seen * 8 >= all;"
one(a, '''    std::fprintf(stderr, "GROW block %zu window %zu of %zu distinct %zu seen %zu share %.4f", block.size() >> 20, W, all, second.size(), seen, double(seen) / double(all));
    std::fputc(10, stderr);
    const char* part = std::getenv("GROW_PART");
    grow = all >= 64 && double(seen) >= double(all) * (part ? std::atof(part) : 0.125);
    }
    return grow;''')
s = s.replace("#include <cstring>", "#include <cstdio>\n#include <cstdlib>\n#include <cstring>", 1)
p.write_text(s)
