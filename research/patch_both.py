"""Prototype: a grown block is packed by zstd with and without its long matcher, on two threads, and the smaller result stays."""
import pathlib
p = pathlib.Path("src/codecs/zstd.cpp"); s = p.read_text(encoding="utf-8")
a = "    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {\n"
assert s.count(a) == 1
s = s.replace(a, r"""    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        if (p[p_long] == 0 || in.size() <= (std::size_t{48} << 20))
            return encode_one(in, p, ctx);
        ParamValues q = p;
        q[p_long] = 0;
        Result<Bytes> plain = make_error(ErrorCode::internal, "zstd: not run");
        std::thread t([&] { plain = encode_one(in, q, ctx); });
        auto far = encode_one(in, p, ctx);
        t.join();
        if (plain && far)
            std::fprintf(stderr, "GROW both %zu MiB: long %zu plain %zu\n", in.size() >> 20, far->size(), plain->size());
        return plain && (!far || plain->size() < far->size()) ? std::move(plain) : std::move(far);
    }

    Result<Bytes> encode_one(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const {
""")
p.write_text("#include <cstdio>\n#include <thread>\n" + s, encoding="utf-8"); print("patched: with and without the long matcher")
