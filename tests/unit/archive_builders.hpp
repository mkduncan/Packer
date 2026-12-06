// Builders for realistic gzip, zlib, ZIP, and TAR files in tests. DEFLATE
// data comes from the pinned encoder, so deflate-rebuild can reproduce it.
#pragma once

#include "transforms/transforms.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <vector>
#include <zlib.h>

namespace packer::testdata {

inline std::uint32_t crc(ByteSpan b) {
    return static_cast<std::uint32_t>(crc32(0, b.data(), static_cast<uInt>(b.size())));
}
inline std::uint32_t adler(ByteSpan b) {
    return static_cast<std::uint32_t>(adler32(1, b.data(), static_cast<uInt>(b.size())));
}

inline void le32(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
inline void le16(Bytes& b, std::uint32_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
}
inline void be32(Bytes& b, std::uint32_t v) {
    for (int i = 3; i >= 0; --i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

inline Bytes body(const Bytes& data, int level = 6, int mem = 8, int wbits = 15, int strategy = 0) {
    auto z = transforms::pinned_deflate(data, level, mem, wbits, strategy);
    EXPECT_TRUE(z) << z.error().message;
    return z ? *z : Bytes{};
}

inline Bytes gzip_member(const Bytes& data, int level = 6, std::string_view name = "data.txt") {
    Bytes g{0x1F,
            0x8B,
            8,
            name.empty() ? std::uint8_t{0} : std::uint8_t{0x08},
            0,
            0,
            0,
            0,
            static_cast<std::uint8_t>(level == 9   ? 2
                                      : level == 1 ? 4
                                                   : 0),
            3};
    g.insert(g.end(), name.begin(), name.end());
    if (!name.empty())
        g.push_back(0);
    const Bytes z = body(data, level);
    g.insert(g.end(), z.begin(), z.end());
    le32(g, crc(data));
    le32(g, static_cast<std::uint32_t>(data.size()));
    return g;
}

inline Bytes zlib_stream(const Bytes& data, int level = 6, int wbits = 15, int mem = 8, int strategy = 0) {
    const int flevel = level < 2 ? 0 : level < 6 ? 1 : level == 6 ? 2 : 3;
    const std::uint8_t cmf = static_cast<std::uint8_t>(((wbits - 8) << 4) | 8);
    std::uint8_t flg = static_cast<std::uint8_t>(flevel << 6);
    flg = static_cast<std::uint8_t>(flg + (31 - ((cmf << 8) | flg) % 31) % 31);
    Bytes z{cmf, flg};
    const Bytes b = body(data, level, mem, wbits, strategy);
    z.insert(z.end(), b.begin(), b.end());
    be32(z, adler(data));
    return z;
}

struct ZipEntry {
    std::string name;
    Bytes data;
    bool deflate = true;
    int level = 6;
};

inline Bytes zip_file(const std::vector<ZipEntry>& entries) {
    Bytes z, central;
    for (const auto& e : entries) {
        const Bytes stored = e.deflate ? body(e.data, e.level) : e.data;
        const std::uint32_t at = static_cast<std::uint32_t>(z.size());
        auto header = [&](Bytes& h, bool local) {
            le32(h, local ? 0x04034B50 : 0x02014B50);
            if (!local)
                le16(h, 20);
            le16(h, 20);
            le16(h, 0);
            le16(h, e.deflate ? 8 : 0);
            le16(h, 0);
            le16(h, 0x21);
            le32(h, crc(e.data));
            le32(h, static_cast<std::uint32_t>(stored.size()));
            le32(h, static_cast<std::uint32_t>(e.data.size()));
            le16(h, static_cast<std::uint32_t>(e.name.size()));
            le16(h, 0);
            if (!local) {
                le16(h, 0);
                le16(h, 0);
                le16(h, 0);
                le32(h, 0);
                le32(h, at);
            }
            h.insert(h.end(), e.name.begin(), e.name.end());
        };
        header(z, true);
        z.insert(z.end(), stored.begin(), stored.end());
        header(central, false);
    }
    const std::uint32_t cd = static_cast<std::uint32_t>(z.size());
    z.insert(z.end(), central.begin(), central.end());
    le32(z, 0x06054B50);
    le16(z, 0);
    le16(z, 0);
    le16(z, static_cast<std::uint32_t>(entries.size()));
    le16(z, static_cast<std::uint32_t>(entries.size()));
    le32(z, static_cast<std::uint32_t>(central.size()));
    le32(z, cd);
    le16(z, 0);
    return z;
}

struct TarEntry {
    std::string name;
    Bytes data;
    char type = '0';
};

// A POSIX ustar archive: 512-byte headers, data padded to 512 bytes, and two
// zero blocks at the end.
inline Bytes tar_file(const std::vector<TarEntry>& entries) {
    auto octal = [](Bytes& h, std::size_t at, std::size_t digits, std::uint64_t v) {
        for (std::size_t i = digits; i-- > 0; v >>= 3)
            h[at + i] = static_cast<std::uint8_t>('0' + (v & 7));
        h[at + digits] = 0;
    };
    Bytes t;
    for (const auto& e : entries) {
        Bytes h(512, 0);
        std::copy_n(e.name.begin(), std::min<std::size_t>(e.name.size(), 100), h.begin());
        octal(h, 100, 7, 0644);
        octal(h, 108, 7, 0);
        octal(h, 116, 7, 0);
        octal(h, 124, 11, e.data.size());
        octal(h, 136, 11, 0);
        h[156] = static_cast<std::uint8_t>(e.type);
        std::memcpy(&h[257], "ustar", 6);
        h[263] = '0';
        h[264] = '0';
        std::fill(h.begin() + 148, h.begin() + 156, std::uint8_t{' '});
        std::uint32_t sum = 0;
        for (const std::uint8_t c : h)
            sum += c;
        octal(h, 148, 6, sum);
        h[155] = ' ';
        t.insert(t.end(), h.begin(), h.end());
        t.insert(t.end(), e.data.begin(), e.data.end());
        t.resize((t.size() + 511) / 512 * 512, 0);
    }
    t.resize(t.size() + 1024, 0);
    return t;
}

} // namespace packer::testdata
