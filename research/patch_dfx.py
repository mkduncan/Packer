"""Prototype: a DEFLATE body that no pinned encoder reproduces is rebuilt from its inflated data and a list of corrections (strategy 0x30).
The corrections lie in the residual, in front of the place of the body. Never merged; archives of this program are not valid ones."""
import pathlib
src = pathlib.Path("research/dfx.cpp").read_text(encoding="utf-8")
inc, body = [], []
for l in src.splitlines(): (inc if l.startswith("#include") else body).append(l)
pathlib.Path("src/transforms/dfx.hpp").write_text("#pragma once\n" + "\n".join(inc) + "\n#define DFX_NO_MAIN\nnamespace packer::dfx {\n" + "\n".join(body) + "\n} // namespace packer::dfx\n", encoding="utf-8")
p = pathlib.Path("src/transforms/deflate_rebuild.cpp"); s = p.read_text(encoding="utf-8")
def rep(a, b, n=1):
    global s
    assert s.count(a) == n, (a, s.count(a)); s = s.replace(a, b)
rep('#include "transforms/batch_pool.hpp"\n', '#include "transforms/batch_pool.hpp"\n#include "transforms/dfx.hpp"\n')
rep("    if (p.strategy == 0x10)\n        return p.level", "    if (p.strategy == 0x30)\n        return true;\n    if (p.strategy == 0x10)\n        return p.level")
rep("    ZParams p;\n    Bytes inflated;\n};", "    ZParams p;\n    Bytes inflated;\n    Bytes fix;\n};")
rep("                    ++unmatched;", "                    correct(ps);")
rep("            ++unmatched;\n        }\n    }", """            correct(ps);
        }
    }

    // A body of another encoder: a model of zlib's search and what it got wrong.
    void correct(PreparedSite& ps) {
        auto parsed = dfx::parse(ps.body.data(), ps.body.size());
        if (parsed && parsed->body == ps.body.size() && parsed->data.size() == ps.inflated.size()) {
            int model = 0;
            Bytes fix = dfx::fix_of(*parsed, model);
            if (!fix.empty() && fix.size() < ps.body.size() / 4) {
                const Bytes back = dfx::rebuild(ps.inflated, fix);
                if (back.size() == ps.body.size() && std::equal(back.begin(), back.end(), ps.body.begin())) {
                    table_bytes_ += ps.table;
                    share.deflate_bytes_rebuilt += ps.body.size();
                    ++share.deflate_streams_rebuilt;
                    streams.push_back({std::move(ps.segs), {1, 15, 15, 0x30}, std::move(ps.inflated), std::move(fix)});
                    return;
                }
            }
        }
        ++unmatched;
    }""")
rep("streams.push_back({std::move(ps.segs), p, std::move(ps.inflated)});", "streams.push_back({std::move(ps.segs), p, std::move(ps.inflated), {}});")
rep("            w.varint(s.inflated.size());\n", "            if (s.p.strategy == 0x30)\n                w.varint(s.fix.size());\n            w.varint(s.inflated.size());\n")
rep("                at = g.offset + g.length;\n                body += g.length;", "                if (&g == &s.segments.front())\n                    residual.insert(residual.end(), s.fix.begin(), s.fix.end());\n                at = g.offset + g.length;\n                body += g.length;")
rep("            std::vector<InverseSeg> segs;\n        };", "            std::vector<InverseSeg> segs;\n            std::uint64_t fix_off = 0, fix_len = 0;\n        };")
rep("            PACKER_TRY_ASSIGN(const std::uint64_t isize, r.varint());\n", "            if (strategy == 0x30) {\n                PACKER_TRY_ASSIGN(task.fix_len, r.varint());\n            }\n            PACKER_TRY_ASSIGN(const std::uint64_t isize, r.varint());\n")
rep("            if (task.p.strategy >= 0x20) {\n", "            if (task.p.strategy == 0x20 || task.p.strategy == 0x21) {\n")
rep("                rp += gap;\n                out_pos += gap;\n", "                rp += gap;\n                out_pos += gap;\n                if (task.fix_len && !task.fix_off) {\n                    if (task.fix_len > residual_size - rp)\n                        return corrupt(\"corrections out of range\");\n                    task.fix_off = rp + 1;\n                    rp += task.fix_len;\n                }\n")
rep("        if (residual_size) {\n            PACKER_TRY_ASSIGN(const PartView residual, parts.read(0, 0, residual_size));\n", "        std::vector<Bytes> fixes(tasks.size());\n        if (residual_size) {\n            PACKER_TRY_ASSIGN(const PartView residual, parts.read(0, 0, residual_size));\n            for (std::size_t k = 0; k < tasks.size(); ++k)\n                if (tasks[k].fix_len)\n                    fixes[k].assign(residual.bytes.begin() + static_cast<std::ptrdiff_t>(tasks[k].fix_off - 1), residual.bytes.begin() + static_cast<std::ptrdiff_t>(tasks[k].fix_off - 1 + tasks[k].fix_len));\n")
rep("            } else {\n                const ByteSpan data = t.isize ? input() : ByteSpan{};\n                done =", "            } else if (t.p.strategy == 0x30) {\n                const ByteSpan data = t.isize ? input() : ByteSpan{};\n                const Bytes back = data.size() == t.isize ? dfx::rebuild(Bytes(data.begin(), data.end()), fixes[static_cast<std::size_t>(&t - tasks.data())]) : Bytes{};\n                done = back.size() == t.body && sink(back);\n            } else {\n                const ByteSpan data = t.isize ? input() : ByteSpan{};\n                done =")
p.write_text(s, encoding="utf-8")
print("patched deflate_rebuild.cpp")
