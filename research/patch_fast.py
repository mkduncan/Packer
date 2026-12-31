"""Prototype: Maximum without Brotli and zstd, 7-Zip's LZMA2 encoder alone, and its match finder on a second thread. No change of the format."""
import pathlib
def edit(name, pairs):
    p = pathlib.Path(name); s = p.read_text(encoding="utf-8")
    for a, b in pairs:
        assert s.count(a) == 1, (name, a, s.count(a)); s = s.replace(a, b)
    p.write_text(s, encoding="utf-8")
edit("cmake/deps/lzmasdk.cmake", [('"${LS}/LzFindOpt.c"\n', '"${LS}/LzFindOpt.c" "${LS}/LzFindMt.c" "${LS}/MtCoder.c" "${LS}/MtDec.c" "${LS}/7zStream.c" "${LS}/Threads.c"\n'), ("target_compile_definitions(packer_lzma_enc PRIVATE Z7_ST)\n", "")])
edit("src/codecs/lzma2.cpp", [("    p.lzmaProps.numThreads = 1;", "    p.lzmaProps.numThreads = 2;"), ("    p.numTotalThreads = 1;", "    p.numTotalThreads = 2;"),
    ("        ParamValues q = p;\n        q[p_encoder] = 1 - p[p_encoder];", "        if (p[p_encoder] == 1)\n            return {};\n        ParamValues q = p;\n        q[p_encoder] = 1 - p[p_encoder];")])
edit("src/config/profile.cpp", [('        {{"zstd", "level", 19},\n         {"lzma2", "preset", 9},\n         {"brotli", "quality", 11},\n         {"bsc", "", 0},', '        {{"lzma2", "preset", 9},\n         {"bsc", "", 0},'),
    ('    v.back().codecs["zstd"].params["window_log"] = 26;\n    v.back().codecs["brotli"].params["lgwin"] = 26;\n', '    v.back().codecs["lzma2"].params["encoder"] = 1;\n    v.back().codecs["lzma2"].params["extreme"] = 1;\n')])
print("patched")
