// Fuzz target: block codec and block filter decoders (Section 31.7), the
// parsers that read stage payloads from archives. Decode mode feeds arbitrary payloads with any
// in-range parameters and recorded size; the decoder must fail cleanly or
// produce exactly that size, never crash, hang, or exceed the recorded
// memory. Round-trip mode checks decode(encode(x)) == x for any data and
// any parameters the codec accepts. Input layout: codec_input.hpp.
#include "codec_input.hpp"

#include <algorithm>
#include <cstdlib>

using namespace packer;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto& list = fuzz::codec_list();
    if (size < 4 || list.empty())
        return 0;
    const bool round_trip = (data[0] & 0x80) != 0;
    const MethodEntry& e = *list[(data[0] & 0x7F) % list.size()];
    const std::size_t raw = (data[1] | (data[2] << 8) | (data[3] << 16)) % (fuzz::kMaxRaw + 1);
    std::size_t pos = 4;
    ParamValues p = default_params(e.info);
    for (std::size_t i = 0; i < e.info.params.size(); ++i) {
        if (pos + 2 > size)
            return 0;
        const auto& ps = e.info.params[i];
        const auto span = static_cast<std::uint64_t>(ps.max - ps.min) + 1;
        p[i] = ps.min +
               static_cast<std::int64_t>(static_cast<std::uint64_t>(data[pos] | (data[pos + 1] << 8)) % span);
        pos += 2;
    }
    if (!e.block->check_params(p))
        return 0;
    ByteSpan rest(data + pos, size - pos);
    const BlockContext ctx;

    if (round_trip) {
        rest = rest.first(std::min(rest.size(), fuzz::kMaxRoundTrip));
        if (e.block->decode_memory(p, rest.size()) > fuzz::kMemoryLimit)
            return 0;
        auto enc = e.block->encode(rest, p, ctx);
        if (!enc) {
            if (enc.error().code == ErrorCode::out_of_memory)
                return 0;
            std::abort(); // accepted parameters must encode
        }
        Bytes back(rest.size());
        if (!e.block->decode(*enc, back, p, ctx))
            std::abort();
        if (!std::equal(back.begin(), back.end(), rest.begin(), rest.end()))
            std::abort();
        return 0;
    }

    if (e.block->decode_memory(p, raw) > fuzz::kMemoryLimit)
        return 0;
    Bytes out(raw);
    (void)e.block->decode(rest, out, p, ctx);
    return 0;
}
