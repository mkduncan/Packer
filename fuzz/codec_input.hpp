// Input layout of the codec fuzz target, shared with the seed generator:
//   byte 0     bit 7: round-trip mode; bits 0-6: method (index into
//              codec_list(), modulo its size)
//   bytes 1-3  raw size, 24-bit little endian, modulo kMaxRaw + 1 (decode mode)
//   2 bytes per parameter of the codec, little endian, mapped into [min, max]
//   rest       payload to decode (decode mode) or data to compress (round trip)
#pragma once

#include "registry/registry.hpp"

#include <vector>

namespace packer::fuzz {

inline constexpr std::size_t kMaxRaw = 1u << 20;        // decode mode output size
inline constexpr std::size_t kMaxRoundTrip = 16u << 10; // round-trip input size
// Configurations whose recorded decode memory exceeds this are skipped (the
// archive reader applies a limit the same way before decoding).
inline constexpr std::uint64_t kMemoryLimit = 320ull << 20;

// Every block codec this build can run, in registry order, then every
// block filter (appended, so the codec indices of older seeds still hold).
inline const std::vector<const MethodEntry*>& codec_list() {
    static const std::vector<const MethodEntry*> list = [] {
        std::vector<const MethodEntry*> v;
        for (const MethodKind kind : {MethodKind::codec, MethodKind::filter})
            for (const auto& e : Registry::instance().methods())
                if (e.block && e.info.kind == kind && e.availability == Availability::available)
                    v.push_back(&e);
        return v;
    }();
    return list;
}

// Builds an input for codec `index`; parameter values must be in range.
inline Bytes make_codec_input(std::size_t index, bool round_trip, std::uint32_t raw_size,
                              const ParamValues& p, ByteSpan payload) {
    const MethodEntry& e = *codec_list().at(index);
    Bytes b;
    b.push_back(static_cast<std::uint8_t>(index | (round_trip ? 0x80u : 0u)));
    for (int i = 0; i < 3; ++i)
        b.push_back(static_cast<std::uint8_t>(raw_size >> (8 * i)));
    for (std::size_t i = 0; i < e.info.params.size(); ++i) {
        const auto v = static_cast<std::uint64_t>(p.at(i) - e.info.params[i].min);
        b.push_back(static_cast<std::uint8_t>(v));
        b.push_back(static_cast<std::uint8_t>(v >> 8));
    }
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}

} // namespace packer::fuzz
