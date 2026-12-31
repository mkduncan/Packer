"""Prototype: Zopfli's settings are tried only on a stream that is small enough to come from Zopfli. libdeflate at level 9 gives the measure. No change of the format."""
import pathlib
p = pathlib.Path("src/transforms/deflate_rebuild.cpp"); s = p.read_text(encoding="utf-8")
def rep(a, b, n=1):
    global s
    assert s.count(a) == n, (a, s.count(a)); s = s.replace(a, b)
rep("class Finder {\npublic:\n", """// Zopfli's output is among the smallest there is. A stream clearly larger than a quick
// strong encoder's cannot be one of its own, and need not wait for its settings.
bool zopfli_possible(ByteSpan inflated, ByteSpan body) {
    struct Free {
        void operator()(libdeflate_compressor* c) const { libdeflate_free_compressor(c); }
    };
    const std::unique_ptr<libdeflate_compressor, Free> c(libdeflate_alloc_compressor(9));
    if (!c)
        return true;
    Bytes out(body.size());
    const std::size_t n = libdeflate_deflate_compress(c.get(), inflated.data(), inflated.size(), out.data(), out.size());
    return n == 0 || n + n / 50 + 16 >= body.size();
}
void drop_zopfli(std::vector<ZParams>& order, ByteSpan inflated, ByteSpan body) {
    const auto z = [](const ZParams& q) { return q.strategy >= 0x20; };
    if (std::any_of(order.begin(), order.end(), z) && !zopfli_possible(inflated, body))
        std::erase_if(order, z);
}

class Finder {
public:
""")
rep("""                                  ps.inflated.size(), last_, ps.feat);
""", """                                  ps.inflated.size(), last_, ps.feat);
        drop_zopfli(order, ps.inflated, ps.body);
""")
rep("""                const auto order = search_order(ps.s.level_class, ps.s.window_bits, ps.s.filtered_first,
                                                ps.body[0], ps.inflated.size(), batch_last, ps.feat);
""", """                auto order = search_order(ps.s.level_class, ps.s.window_bits, ps.s.filtered_first,
                                          ps.body[0], ps.inflated.size(), batch_last, ps.feat);
                drop_zopfli(order, ps.inflated, ps.body);
""")
p.write_text(s, encoding="utf-8"); print("patched: Zopfli only where it can be")
