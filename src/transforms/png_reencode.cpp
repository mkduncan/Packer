// Content fidelity for PNG files (D-0069): the image data is inflated and
// deflated again by the pinned zlib into one IDAT chunk, every other chunk
// unchanged, so the decoded image is identical while the file's bytes are
// not. The result is a form deflate-rebuild reproduces.
#include "transforms/transforms.hpp"

#include <array>
#include <cstring>
#include <zlib.h>

namespace packer::transforms {
namespace {

constexpr std::uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
constexpr std::uint32_t kMaxChunk = 0x7FFFFFFF;

std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

void put_be32(Bytes& out, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8)
        out.push_back(static_cast<std::uint8_t>(v >> s));
}

struct Parsed {
    std::size_t idat_begin = 0; // offset of the first IDAT chunk
    std::size_t idat_end = 0;   // offset just past the last IDAT chunk of the run
    Bytes zdata;                // the concatenated IDAT data
};

// The chunk layout of a well-formed PNG file: signature, IHDR first, valid
// CRCs, one run of IDAT chunks, IEND last with nothing after it.
std::optional<Parsed> parse(ByteSpan in) {
    if (in.size() < 8 || std::memcmp(in.data(), kSignature, 8) != 0)
        return std::nullopt;
    Parsed p;
    int idat = 0; // 0 before the run, 1 inside it, 2 after it
    bool first = true, end = false;
    std::size_t pos = 8;
    while (pos < in.size()) {
        if (end || in.size() - pos < 12)
            return std::nullopt;
        const std::uint32_t len = be32(in.data() + pos);
        if (len > kMaxChunk || in.size() - pos - 12 < len)
            return std::nullopt;
        const std::uint8_t* type = in.data() + pos + 4;
        for (int i = 0; i < 4; ++i)
            if (!((type[i] >= 'A' && type[i] <= 'Z') || (type[i] >= 'a' && type[i] <= 'z')))
                return std::nullopt;
        const auto crc = static_cast<std::uint32_t>(crc32(0, type, len + 4));
        if (crc != be32(in.data() + pos + 8 + len))
            return std::nullopt;
        const bool is_idat = std::memcmp(type, "IDAT", 4) == 0;
        if (first && (std::memcmp(type, "IHDR", 4) != 0 || len != 13))
            return std::nullopt;
        if (std::memcmp(type, "IEND", 4) == 0) {
            if (len != 0)
                return std::nullopt;
            end = true;
        }
        if (is_idat) {
            if (idat == 2)
                return std::nullopt;
            if (idat == 0)
                p.idat_begin = pos;
            idat = 1;
            p.zdata.insert(p.zdata.end(), type + 4, type + 4 + len);
        } else if (idat == 1) {
            idat = 2;
            p.idat_end = pos;
        }
        first = false;
        pos += 12 + std::size_t{len};
    }
    if (!end || idat != 2)
        return std::nullopt;
    return p;
}

// Inflates a complete zlib stream (no preset dictionary) that ends exactly
// at the end of `z`, to at most `max_out` bytes.
std::optional<Bytes> inflate_all(ByteSpan z, std::uint64_t max_out) {
    if (z.size() < 6 || (z[0] & 0x0F) != 8 || (z[0] >> 4) > 7 || ((z[0] << 8) | z[1]) % 31 != 0 ||
        (z[1] & 0x20))
        return std::nullopt;
    z_stream s{};
    if (inflateInit2(&s, 15) != Z_OK)
        return std::nullopt;
    Bytes out;
    std::array<Bytef, 65536> buf{};
    std::size_t fed = 0;
    int ret = Z_OK;
    while (true) {
        if (s.avail_in == 0 && fed < z.size()) {
            const std::size_t n = std::min<std::size_t>(z.size() - fed, 1u << 20);
            s.next_in = const_cast<Bytef*>(z.data() + fed);
            s.avail_in = static_cast<uInt>(n);
            fed += n;
        }
        s.next_out = buf.data();
        s.avail_out = static_cast<uInt>(buf.size());
        ret = inflate(&s, Z_NO_FLUSH);
        const std::size_t got = buf.size() - s.avail_out;
        if (got > max_out - out.size()) {
            ret = Z_MEM_ERROR;
            break;
        }
        out.insert(out.end(), buf.data(), buf.data() + got);
        if (ret != Z_OK)
            break;
    }
    const bool whole = ret == Z_STREAM_END && s.avail_in == 0 && fed == z.size();
    inflateEnd(&s);
    if (!whole)
        return std::nullopt;
    return out;
}

} // namespace

std::optional<Bytes> png_reencode(ByteSpan input, std::uint64_t max_inflated) {
    const auto p = parse(input);
    if (!p)
        return std::nullopt;
    const auto image = inflate_all(p->zdata, max_inflated);
    if (!image)
        return std::nullopt;
    auto body = pinned_deflate(*image, 6, 8, 15, Z_DEFAULT_STRATEGY);
    if (!body)
        return std::nullopt;
    Bytes z{0x78, 0x9C};
    z.insert(z.end(), body->begin(), body->end());
    put_be32(z, static_cast<std::uint32_t>(
                    adler32(adler32(0, nullptr, 0), image->data(), static_cast<uInt>(image->size()))));
    if (z.size() > kMaxChunk)
        return std::nullopt;

    Bytes out(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(p->idat_begin));
    put_be32(out, static_cast<std::uint32_t>(z.size()));
    const std::size_t at = out.size();
    out.insert(out.end(), {'I', 'D', 'A', 'T'});
    out.insert(out.end(), z.begin(), z.end());
    put_be32(out, static_cast<std::uint32_t>(crc32(0, out.data() + at, static_cast<uInt>(z.size() + 4))));
    out.insert(out.end(), input.begin() + static_cast<std::ptrdiff_t>(p->idat_end), input.end());
    if (out.size() == input.size() && std::memcmp(out.data(), input.data(), out.size()) == 0)
        return std::nullopt;

    // The result is read back as a reader would: its image data must inflate
    // to the original's.
    const auto q = parse(out);
    if (!q)
        return std::nullopt;
    const auto again = inflate_all(q->zdata, max_inflated);
    if (!again || *again != *image)
        return std::nullopt;
    return out;
}

namespace {

std::uint32_t le16_gz(const std::uint8_t* p) {
    return p[0] | (std::uint32_t{p[1]} << 8);
}
std::uint32_t le32_gz(const std::uint8_t* p) {
    return le16_gz(p) | (le16_gz(p + 2) << 16);
}

void put_le32_gz(Bytes& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

struct ParsedGzip {
    std::size_t header_end = 0;
    Bytes plain;
};

std::optional<ParsedGzip> parse_single_gzip(ByteSpan in, std::uint64_t max_out) {
    if (in.size() < 20 || in[0] != 0x1F || in[1] != 0x8B || in[2] != 8)
        return std::nullopt;
    const std::uint8_t flg = in[3];
    if (flg & 0xE0)
        return std::nullopt;
    std::size_t pos = 10;
    if (flg & 0x04) {
        if (in.size() - pos < 2)
            return std::nullopt;
        const std::size_t xlen = le16_gz(in.data() + pos);
        pos += 2;
        if (in.size() - pos < xlen)
            return std::nullopt;
        pos += xlen;
    }
    for (const std::uint8_t bit : {std::uint8_t{0x08}, std::uint8_t{0x10}}) {
        if (flg & bit) {
            while (pos < in.size() && in[pos] != 0)
                ++pos;
            if (pos >= in.size())
                return std::nullopt;
            ++pos;
        }
    }
    if (flg & 0x02) {
        if (in.size() - pos < 2)
            return std::nullopt;
        const std::uint32_t hcrc = crc32(0, in.data(), static_cast<uInt>(pos)) & 0xFFFFu;
        if (hcrc != le16_gz(in.data() + pos))
            return std::nullopt;
        pos += 2;
    }
    if (in.size() - pos < 10)
        return std::nullopt; // body + 8-byte trailer
    const std::size_t body_len = in.size() - pos - 8;

    z_stream s{};
    if (inflateInit2(&s, -15) != Z_OK)
        return std::nullopt;
    ParsedGzip g;
    g.header_end = pos;
    std::array<Bytef, 65536> buf{};
    std::size_t fed = 0;
    int ret = Z_OK;
    while (true) {
        if (s.avail_in == 0 && fed < body_len) {
            const std::size_t n = std::min<std::size_t>(body_len - fed, 1u << 20);
            s.next_in = const_cast<Bytef*>(in.data() + pos + fed);
            s.avail_in = static_cast<uInt>(n);
            fed += n;
        }
        s.next_out = buf.data();
        s.avail_out = static_cast<uInt>(buf.size());
        ret = inflate(&s, Z_NO_FLUSH);
        const std::size_t got = buf.size() - s.avail_out;
        if (got > max_out - g.plain.size()) {
            ret = Z_MEM_ERROR;
            break;
        }
        g.plain.insert(g.plain.end(), buf.data(), buf.data() + got);
        if (ret != Z_OK)
            break;
    }
    const bool single_member = ret == Z_STREAM_END && s.avail_in == 0 && fed == body_len;
    inflateEnd(&s);
    if (!single_member)
        return std::nullopt;

    std::uint32_t computed_crc = static_cast<std::uint32_t>(crc32(0, nullptr, 0));
    for (std::size_t off = 0; off < g.plain.size();) {
        const std::size_t n = std::min<std::size_t>(g.plain.size() - off, 1u << 30);
        computed_crc =
            static_cast<std::uint32_t>(crc32(computed_crc, g.plain.data() + off, static_cast<uInt>(n)));
        off += n;
    }
    const std::uint8_t* tail = in.data() + in.size() - 8;
    if (computed_crc != le32_gz(tail) || static_cast<std::uint32_t>(g.plain.size()) != le32_gz(tail + 4))
        return std::nullopt;
    return g;
}

} // namespace

std::optional<Bytes> gzip_reencode(ByteSpan input, std::uint64_t max_inflated) {
    const auto g = parse_single_gzip(input, max_inflated);
    if (!g)
        return std::nullopt;
    auto body = pinned_deflate(g->plain, 6, 8, 15, Z_DEFAULT_STRATEGY);
    if (!body)
        return std::nullopt;

    Bytes out(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(g->header_end));
    out[8] = 0; // XFL = 0 for default level 6
    if (out[3] & 0x02) {
        const std::size_t hc_at = g->header_end - 2;
        const std::uint32_t hcrc = crc32(0, out.data(), static_cast<uInt>(hc_at)) & 0xFFFFu;
        out[hc_at] = static_cast<std::uint8_t>(hcrc & 0xFF);
        out[hc_at + 1] = static_cast<std::uint8_t>((hcrc >> 8) & 0xFF);
    }
    out.insert(out.end(), body->begin(), body->end());
    const std::uint8_t* orig_tail = input.data() + input.size() - 8;
    put_le32_gz(out, le32_gz(orig_tail));
    put_le32_gz(out, le32_gz(orig_tail + 4));
    if (out.size() == input.size() && std::memcmp(out.data(), input.data(), out.size()) == 0)
        return std::nullopt;

    const auto again = parse_single_gzip(out, max_inflated);
    if (!again || again->plain != g->plain)
        return std::nullopt;
    return out;
}

} // namespace packer::transforms
