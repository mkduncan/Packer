// GIF files for the tests of gif-rebuild, written with an LZW encoder of their
// own: strings in a map, one table for the encoder and the size of its codes.
#pragma once

#include "core/bytes.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace packer::testsupport {

struct GifImage {
    unsigned width = 0, height = 0;
    Bytes pixels;
    unsigned min_bits = 8;
    bool initial_clear = true, end_code = true;
    std::vector<std::size_t> clears; // codes before each clear code; the last one repeats
    std::vector<std::uint8_t> blocks{255};
    std::size_t tail = 0;       // zero bytes after the codes
    std::size_t shorten_at = 0; // the code with this number ends one pixel early
};

inline Bytes gif_codes(const GifImage& g) {
    Bytes out;
    std::uint32_t acc = 0;
    unsigned held = 0, bits = g.min_bits + 1;
    auto put = [&](unsigned code) {
        acc |= code << held;
        for (held += bits; held >= 8; held -= 8, acc >>= 8)
            out.push_back(static_cast<std::uint8_t>(acc));
    };
    const unsigned clear = 1u << g.min_bits;
    std::map<std::string, unsigned> table;
    unsigned entries = 0;
    auto reset = [&] {
        table.clear();
        for (unsigned i = 0; i < clear; ++i)
            table[std::string(1, static_cast<char>(i))] = i;
        entries = clear + 2;
        bits = g.min_bits + 1;
    };
    reset();
    if (g.initial_clear)
        put(clear);
    std::size_t since = 0, clears = 0, codes = 0;
    for (std::size_t i = 0; i < g.pixels.size();) {
        if (!g.clears.empty() && since == g.clears[std::min(clears, g.clears.size() - 1)]) {
            put(clear);
            reset();
            since = 0;
            ++clears;
        }
        std::string s(1, static_cast<char>(g.pixels[i]));
        while (i + s.size() < g.pixels.size() &&
               table.contains(s + static_cast<char>(g.pixels[i + s.size()])))
            s += static_cast<char>(g.pixels[i + s.size()]);
        if (++codes == g.shorten_at && s.size() > 1)
            s.pop_back();
        put(table.at(s));
        // The decoder has added the string of the code before this one.
        if (since > 0 && entries <= 4096 && entries == 1u << bits && bits < 12)
            ++bits;
        i += s.size();
        ++since;
        if (i < g.pixels.size() && entries < 4096)
            table.emplace(s + static_cast<char>(g.pixels[i]), entries++);
    }
    if (g.end_code)
        put(clear + 1);
    if (held > 0)
        out.push_back(static_cast<std::uint8_t>(acc));
    out.insert(out.end(), g.tail, 0);
    return out;
}

inline Bytes gif_file(const std::vector<GifImage>& images, std::string_view after = {}) {
    Bytes out;
    auto text = [&](std::string_view s) { out.insert(out.end(), s.begin(), s.end()); };
    auto le16 = [&](unsigned v) {
        out.push_back(static_cast<std::uint8_t>(v));
        out.push_back(static_cast<std::uint8_t>(v >> 8));
    };
    text("GIF89a");
    le16(images.front().width);
    le16(images.front().height);
    text(std::string_view("\xF7\0\0", 3)); // 256 colours
    for (unsigned i = 0; i < 768; ++i)
        out.push_back(static_cast<std::uint8_t>(i / 3 * (1 + i % 3)));
    text(std::string_view("\x21\xFF\x0BNETSCAPE2.0\x03\x01\0\0\0", 19));
    for (const GifImage& g : images) {
        text(std::string_view("\x21\xF9\x04\0\x0A\0\0\0", 8));
        out.push_back(0x2C);
        le16(0);
        le16(0);
        le16(g.width);
        le16(g.height);
        out.push_back(0);
        out.push_back(static_cast<std::uint8_t>(g.min_bits));
        const Bytes codes = gif_codes(g);
        for (std::size_t at = 0, k = 0; at < codes.size(); ++k) {
            const std::size_t n =
                std::min<std::size_t>(g.blocks[std::min(k, g.blocks.size() - 1)], codes.size() - at);
            out.push_back(static_cast<std::uint8_t>(n));
            out.insert(out.end(), codes.begin() + static_cast<std::ptrdiff_t>(at),
                       codes.begin() + static_cast<std::ptrdiff_t>(at + n));
            at += n;
        }
        out.push_back(0);
    }
    out.push_back(0x3B);
    text(after);
    return out;
}

// A picture with areas, a gradient, and some noise, `shift` pixels along.
inline GifImage gif_picture(unsigned width, unsigned height, unsigned min_bits = 8, unsigned shift = 0) {
    GifImage g;
    g.width = width;
    g.height = height;
    g.min_bits = min_bits;
    std::uint32_t seed = 12345 + shift;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            seed = seed * 1664525u + 1013904223u;
            const unsigned v =
                (x + shift) / 16 % 2 && y / 16 % 2 ? (x + y) / 8 : (seed >> 24 < 24 ? seed >> 27 : 3);
            g.pixels.push_back(static_cast<std::uint8_t>(v & ((1u << min_bits) - 1)));
        }
    return g;
}

} // namespace packer::testsupport
