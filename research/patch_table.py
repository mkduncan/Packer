"""Prototype: the table of the DEFLATE streams of one file counts its real size (it was taken as 44 bytes for each stream, which ends at 1,489 streams).
With "moved" a table beyond the limits of today's format (64 KiB, 4,096 streams) lies in front of the residual; archives that use it are not valid ones."""
import pathlib, sys
p = pathlib.Path("src/transforms/deflate_rebuild.cpp"); s = p.read_text(encoding="utf-8")
def rep(a, b, n=1):
    global s
    assert s.count(a) == n, (a, s.count(a)); s = s.replace(a, b)
rep("        ps.table = 24 + 20 * ps.segs.size();\n", """        const auto len = [](std::uint64_t v) { std::size_t n = 1; while (v >>= 7) ++n; return n; };
        ps.table = 4 + len(ps.inflated.size()) + len(ps.segs.size());
        for (const auto& g : ps.segs)
            ps.table += 5 + len(g.length);
""")
if "moved" in sys.argv:
    rep("constexpr std::size_t kMaxStreams = 4096;", "constexpr std::size_t kMaxStreams = 1u << 20, kFewStreams = 4096, kMaxTable = 64u << 20;")
    s = s.replace("table_bytes_ + ps.table > kMaxParams", "table_bytes_ + ps.table > kMaxTable").replace("table_bytes_ + ps->table > kMaxParams", "table_bytes_ + ps->table > kMaxTable")
    rep("""        if (w.size() > kMaxParams)
            return make_error(ErrorCode::internal, "deflate-rebuild: stream table too large");
""", """        const bool moved = w.size() > kMaxParams || streams.size() > kFewStreams;
""")
    rep("        out.params = w.take();\n        out.parts.push_back(std::move(residual));\n", """        out.params = w.take();
        if (moved) {
            residual.insert(residual.begin(), out.params.begin(), out.params.end());
            Writer t;
            t.varint(0);
            t.varint(out.params.size());
            out.params = t.take();
        }
        out.parts.push_back(std::move(residual));
""")
    rep("""        Reader r(params, "deflate-rebuild parameters");
""", """        std::uint64_t moved = 0;
        Bytes table;
        if (!params.empty() && params[0] == 0) {
            Reader q(params.subspan(1), "deflate-rebuild parameters");
            PACKER_TRY_ASSIGN(moved, q.varint());
            if (!moved || moved > residual_size)
                return corrupt("table out of range");
            PACKER_TRY_ASSIGN(const PartView front, parts.read(0, 0, moved));
            table.assign(front.bytes.begin(), front.bytes.begin() + static_cast<std::ptrdiff_t>(moved));
        }
        Reader r(moved ? ByteSpan(table) : params, "deflate-rebuild parameters");
""")
    rep("        std::uint64_t rp = 0, ip = 0, out_pos = 0;\n", "        std::uint64_t rp = moved, ip = 0, out_pos = 0;\n")
p.write_text(s, encoding="utf-8"); print("patched: table of streams")
