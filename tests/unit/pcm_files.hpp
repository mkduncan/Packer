// WAVE and AIFF/AIFC files with known samples, and the parameters that wav-flac
// and wav-takx store for them.
#pragma once
#include "core/bytes.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace packer::testsupport {

inline void le(Bytes& b, std::uint64_t v, int n) {
    for (int i = 0; i < n; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

inline void be(Bytes& b, std::uint64_t v, int n) {
    for (int i = n - 1; i >= 0; --i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

inline void chunk(Bytes& b, const char* id, const Bytes& body) {
    b.insert(b.end(), id, id + 4);
    le(b, body.size(), 4);
    b.insert(b.end(), body.begin(), body.end());
    if (body.size() & 1)
        b.push_back(0);
}

inline void aiff_chunk(Bytes& b, const char* id, const Bytes& body) {
    b.insert(b.end(), id, id + 4);
    be(b, body.size(), 4);
    b.insert(b.end(), body.begin(), body.end());
    if (body.size() & 1)
        b.push_back(0);
}

struct Wave {
    unsigned bits = 16, channels = 2;
    std::uint32_t frames = 6000;
    std::uint16_t tag = 1;      // 1 PCM, 0xFFFE extensible, others not PCM
    std::size_t partial = 0;    // bytes of an incomplete sample frame at the end of the data chunk
    bool chunks_around = false; // LIST chunks before and after the data chunk
    bool noise = false;         // full-scale random samples instead of tones
};

// The sample value of frame f, channel c for the wave's sample size.
inline std::int64_t value(const Wave& w, std::uint32_t f, unsigned c, std::uint32_t& rng) {
    const double full = std::ldexp(1.0, static_cast<int>(w.bits) - 1) - 1;
    if (w.noise) {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<std::int64_t>(std::llround((rng / 4294967296.0 * 2 - 1) * full));
    }
    const double t = f / 8000.0;
    const double s = 0.6 * std::sin(2 * 3.141592653589793 * (220 + 110 * c) * t) +
                     0.2 * std::sin(2 * 3.141592653589793 * 1375 * t);
    rng = rng * 1664525u + 1013904223u;
    return std::llround(s * full) + static_cast<std::int64_t>(rng >> 29) - 4;
}

struct Built {
    Bytes file, header_and_tail;
    std::vector<std::int64_t> samples; // interleaved, signed
};

inline Built wave(const Wave& w) {
    Built r;
    const unsigned bytes = w.bits / 8;
    Bytes fmt;
    le(fmt, w.tag, 2);
    le(fmt, w.channels, 2);
    le(fmt, 8000, 4);
    le(fmt, 8000ull * w.channels * bytes, 4);
    le(fmt, w.channels * bytes, 2);
    le(fmt, w.bits, 2);
    if (w.tag == 0xFFFE) {
        le(fmt, 22, 2);
        le(fmt, w.bits, 2);
        le(fmt, 0, 4);
        const std::uint8_t guid[] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        fmt.insert(fmt.end(), guid, guid + 16);
    }
    Bytes data;
    std::uint32_t rng = 12345;
    for (std::uint32_t f = 0; f < w.frames; ++f)
        for (unsigned c = 0; c < w.channels; ++c) {
            const std::int64_t v = value(w, f, c, rng);
            r.samples.push_back(v);
            le(data, bytes == 1 ? static_cast<std::uint64_t>(v + 128) : static_cast<std::uint64_t>(v),
               static_cast<int>(bytes));
        }
    for (std::size_t i = 0; i < w.partial; ++i)
        data.push_back(static_cast<std::uint8_t>(0xA0 + i));
    const std::string_view info = "INFOISFT\x07\0\0\0Packer\0";
    Bytes list(info.begin(), info.end());
    Bytes body{'W', 'A', 'V', 'E'};
    chunk(body, "fmt ", fmt);
    if (w.chunks_around)
        chunk(body, "LIST", list);
    const std::size_t data_at = body.size() + 8 + 8; // RIFF header, data chunk header
    chunk(body, "data", data);
    if (w.chunks_around)
        chunk(body, "LIST", list);
    r.file = {'R', 'I', 'F', 'F'};
    le(r.file, body.size(), 4);
    r.file.insert(r.file.end(), body.begin(), body.end());
    const std::size_t pcm = std::size_t(w.frames) * w.channels * bytes;
    r.header_and_tail.assign(r.file.begin(), r.file.begin() + static_cast<std::ptrdiff_t>(data_at));
    r.header_and_tail.insert(r.header_and_tail.end(),
                             r.file.begin() + static_cast<std::ptrdiff_t>(data_at + pcm), r.file.end());
    return r;
}

inline Built aiff_file(unsigned bits, unsigned channels, std::uint32_t frames, std::string_view comp = "") {
    Built r;
    const unsigned bytes = bits / 8;
    const bool aifc = !comp.empty();
    const bool little = comp == "sowt" || comp == "raw ";
    const bool unsigned8 = comp == "raw ";
    Bytes comm;
    be(comm, channels, 2);
    be(comm, frames, 4);
    be(comm, bits, 2);
    be(comm, 0x400B, 2);
    be(comm, 0xFA000000u, 4);
    be(comm, 0, 4);
    if (aifc) {
        comm.insert(comm.end(), comp.begin(), comp.end());
        comm.push_back(0);
        comm.push_back(0);
    }
    Bytes ssnd;
    be(ssnd, 16, 4); // non-zero SSND alignment offset
    be(ssnd, 0, 4);
    for (int i = 0; i < 16; ++i)
        ssnd.push_back(static_cast<std::uint8_t>(0x30 + i));
    Wave w;
    w.bits = bits;
    w.channels = channels;
    w.frames = frames;
    std::uint32_t rng = 54321;
    for (std::uint32_t f = 0; f < frames; ++f) {
        for (unsigned c = 0; c < channels; ++c) {
            const std::int64_t v = value(w, f, c, rng);
            r.samples.push_back(v);
            if (bytes == 1) {
                ssnd.push_back(static_cast<std::uint8_t>(unsigned8 ? (v + 128) : v));
            } else if (little) {
                le(ssnd, static_cast<std::uint64_t>(v), static_cast<int>(bytes));
            } else {
                be(ssnd, static_cast<std::uint64_t>(v), static_cast<int>(bytes));
            }
        }
    }
    Bytes body = aifc ? Bytes{'A', 'I', 'F', 'C'} : Bytes{'A', 'I', 'F', 'F'};
    if (aifc) {
        Bytes fver;
        be(fver, 0xA2805140u, 4);
        aiff_chunk(body, "FVER", fver);
    }
    aiff_chunk(body, "COMM", comm);
    const std::size_t data_at =
        body.size() + 8 + 8 + 8 + 16; // FORM header + SSND header + offset/blockSize + 16
    aiff_chunk(body, "SSND", ssnd);
    r.file = {'F', 'O', 'R', 'M'};
    be(r.file, body.size(), 4);
    r.file.insert(r.file.end(), body.begin(), body.end());
    const std::size_t pcm = std::size_t(frames) * channels * bytes;
    r.header_and_tail.assign(r.file.begin(), r.file.begin() + static_cast<std::ptrdiff_t>(data_at));
    r.header_and_tail.insert(r.header_and_tail.end(),
                             r.file.begin() + static_cast<std::ptrdiff_t>(data_at + pcm), r.file.end());
    return r;
}

inline Bytes pcm_file_params(std::uint64_t offset, std::uint64_t frames, unsigned channels, unsigned bytes) {
    Bytes p;
    for (std::uint64_t v : {offset, frames}) {
        do {
            p.push_back(static_cast<std::uint8_t>((v & 0x7F) | (v > 0x7F ? 0x80 : 0)));
            v >>= 7;
        } while (v);
    }
    p.push_back(static_cast<std::uint8_t>(channels));
    p.push_back(static_cast<std::uint8_t>(bytes));
    return p;
}

} // namespace packer::testsupport
