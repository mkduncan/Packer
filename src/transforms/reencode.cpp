// Content-fidelity re-encoders for bzip2 (ContentOrigin kind 4), xz (kind 5),
// single-volume ZIP/JAR/OOXML/EPUB/ODF archives (kind 6), lossless WebP
// (kind 7), and lossless JPEG XL (kind 8). Each re-encoder parses and verifies
// the input container, re-compresses payloads with the pinned reference encoder
// so the stream rebuilders can reconstruct them, rejects no-op outputs
// (idempotent), and decodes the output back to verify content equality before
// returning it.
#include "codecs/alloc.hpp"
#include "core/checked.hpp"
#include "transforms/pixel_codecs.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <bzlib.h>
#include <cstring>
#include <jxl/codestream_header.h>
#include <jxl/color_encoding.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <jxl/memory_manager.h>
#include <lzma.h>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <webp/decode.h>
#include <zlib.h>

namespace packer::transforms {
namespace {

constexpr std::size_t kChunk = 65536;
constexpr std::size_t kFeed = 1u << 20;
constexpr std::uint64_t kMaxXzMem = 256ull << 20;

std::uint16_t le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(std::uint16_t{p[0]} | (std::uint16_t{p[1]} << 8));
}

std::uint32_t le32(const std::uint8_t* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
           (std::uint32_t{p[3]} << 24);
}

void put_le16(Bytes& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
}

void put_le32(Bytes& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

// ---- bzip2 (ContentOrigin kind 4) ----

std::optional<Bytes> decode_single_bzip2(ByteSpan in, std::uint64_t max_out) {
    if (in.size() < 14 || in[0] != 'B' || in[1] != 'Z' || in[2] != 'h' || in[3] < '1' || in[3] > '9')
        return std::nullopt;
    bz_stream s{};
    if (BZ2_bzDecompressInit(&s, 0, 0) != BZ_OK)
        return std::nullopt;
    Bytes out;
    std::array<char, kChunk> buf{};
    std::size_t fed = 0;
    int ret = BZ_OK;
    for (;;) {
        if (s.avail_in == 0 && fed < in.size()) {
            const std::size_t n = std::min(in.size() - fed, kFeed);
            s.next_in = reinterpret_cast<char*>(const_cast<std::uint8_t*>(in.data() + fed));
            s.avail_in = static_cast<unsigned int>(n);
            fed += n;
        }
        const unsigned int before = s.avail_in;
        s.next_out = buf.data();
        s.avail_out = static_cast<unsigned int>(buf.size());
        ret = BZ2_bzDecompress(&s);
        const std::size_t got = buf.size() - s.avail_out;
        if (got > max_out - out.size()) {
            ret = BZ_MEM_ERROR;
            break;
        }
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(buf.data()),
                   reinterpret_cast<const std::uint8_t*>(buf.data()) + got);
        if (ret != BZ_OK)
            break;
        if (got == 0 && s.avail_in == before && fed == in.size())
            break;
    }
    const bool single = ret == BZ_STREAM_END && s.avail_in == 0 && fed == in.size();
    BZ2_bzDecompressEnd(&s);
    if (!single)
        return std::nullopt;
    return out;
}

std::optional<Bytes> encode_pinned_bzip2(ByteSpan plain, int block_size) {
    bz_stream s{};
    if (BZ2_bzCompressInit(&s, block_size, 0, 30) != BZ_OK)
        return std::nullopt;
    Bytes out;
    std::array<char, kChunk> buf{};
    std::size_t fed = 0;
    int ret = BZ_RUN_OK;
    for (;;) {
        if (s.avail_in == 0 && fed < plain.size()) {
            const std::size_t n = std::min(plain.size() - fed, kFeed);
            s.next_in = reinterpret_cast<char*>(const_cast<std::uint8_t*>(plain.data() + fed));
            s.avail_in = static_cast<unsigned int>(n);
            fed += n;
        }
        s.next_out = buf.data();
        s.avail_out = static_cast<unsigned int>(buf.size());
        ret = BZ2_bzCompress(&s, fed == plain.size() ? BZ_FINISH : BZ_RUN);
        const std::size_t got = buf.size() - s.avail_out;
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(buf.data()),
                   reinterpret_cast<const std::uint8_t*>(buf.data()) + got);
        if (ret == BZ_STREAM_END)
            break;
        if (ret != BZ_RUN_OK && ret != BZ_FINISH_OK) {
            BZ2_bzCompressEnd(&s);
            return std::nullopt;
        }
    }
    BZ2_bzCompressEnd(&s);
    return out;
}

// ---- xz (ContentOrigin kind 5) ----

struct ParsedXz {
    std::uint8_t check = LZMA_CHECK_CRC64;
    Bytes plain;
};

std::optional<ParsedXz> decode_single_xz(ByteSpan in, std::uint64_t max_out) {
    static constexpr std::uint8_t kMagic[6] = {0xFD, '7', 'z', 'X', 'Z', 0x00};
    if (in.size() < 24 || std::memcmp(in.data(), kMagic, 6) != 0)
        return std::nullopt;
    if (in[6] != 0 || (in[7] & 0xF0u) != 0)
        return std::nullopt;
    const std::uint8_t check = in[7] & 0x0Fu;
    if (check != LZMA_CHECK_NONE && check != LZMA_CHECK_CRC32 && check != LZMA_CHECK_CRC64 &&
        check != LZMA_CHECK_SHA256)
        return std::nullopt;
    if (lzma_crc32(in.data() + 6, 2, 0) != le32(in.data() + 8))
        return std::nullopt;

    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_stream_decoder(&s, kMaxXzMem, 0) != LZMA_OK)
        return std::nullopt;
    ParsedXz res;
    res.check = check;
    std::array<std::uint8_t, kChunk> buf{};
    std::size_t fed = 0;
    lzma_ret ret = LZMA_OK;
    for (;;) {
        if (s.avail_in == 0 && fed < in.size()) {
            const std::size_t n = std::min(in.size() - fed, kFeed);
            s.next_in = in.data() + fed;
            s.avail_in = n;
            fed += n;
        }
        const std::size_t before = s.avail_in;
        s.next_out = buf.data();
        s.avail_out = buf.size();
        ret = lzma_code(&s, LZMA_RUN);
        const std::size_t got = buf.size() - s.avail_out;
        if (got > max_out - res.plain.size()) {
            ret = LZMA_MEMLIMIT_ERROR;
            break;
        }
        res.plain.insert(res.plain.end(), buf.data(), buf.data() + got);
        if (ret != LZMA_OK)
            break;
        if (got == 0 && s.avail_in == before && fed == in.size())
            break;
    }
    const bool single = ret == LZMA_STREAM_END && s.avail_in == 0 && fed == in.size();
    lzma_end(&s);
    if (!single)
        return std::nullopt;
    return res;
}

// ---- ZIP (ContentOrigin kind 6) ----

struct ParsedZipEntry {
    std::uint16_t ver_made = 0;
    std::uint16_t ver_needed_cd = 0;
    std::uint16_t ver_needed_loc = 0;
    std::uint16_t flags = 0;
    std::uint16_t method = 0;
    std::uint16_t mtime = 0;
    std::uint16_t mdate = 0;
    std::uint32_t crc = 0;
    std::uint16_t disk_start = 0;
    std::uint16_t int_attr = 0;
    std::uint32_t ext_attr = 0;
    Bytes name;
    Bytes local_extra;
    Bytes cd_extra;
    Bytes comment;
    Bytes plain;
};

struct ParsedZip {
    std::vector<ParsedZipEntry> entries;
    Bytes archive_comment;
    bool has_deflate = false;
};

bool extra_has_zip64(ByteSpan ex) {
    for (std::size_t p = 0; p + 4 <= ex.size();) {
        const std::uint16_t id = le16(ex.data() + p);
        const std::uint16_t len = le16(ex.data() + p + 2);
        p += 4;
        if (id == 0x0001u)
            return true;
        if (len > ex.size() - p)
            return true; // malformed extra field -> do not rewrite
        p += len;
    }
    return false;
}

std::uint32_t zlib_crc32_all(ByteSpan data) {
    uLong c = crc32(0L, Z_NULL, 0);
    for (std::size_t off = 0; off < data.size();) {
        const std::size_t n = std::min<std::size_t>(data.size() - off, 1u << 30);
        c = crc32(c, data.data() + off, static_cast<uInt>(n));
        off += n;
    }
    return static_cast<std::uint32_t>(c);
}

std::optional<Bytes> inflate_raw_exact(ByteSpan body, std::uint64_t expected_usize, std::uint64_t max_out) {
    if (expected_usize > max_out)
        return std::nullopt;
    z_stream s{};
    if (inflateInit2(&s, -15) != Z_OK)
        return std::nullopt;
    Bytes out;
    out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_usize, 16u << 20)));
    std::array<Bytef, kChunk> buf{};
    std::size_t fed = 0;
    int ret = Z_OK;
    for (;;) {
        if (s.avail_in == 0 && fed < body.size()) {
            const std::size_t n = std::min(body.size() - fed, kFeed);
            s.next_in = const_cast<Bytef*>(body.data() + fed);
            s.avail_in = static_cast<uInt>(n);
            fed += n;
        }
        const uInt before = s.avail_in;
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
        if (got == 0 && s.avail_in == before && fed == body.size())
            break;
    }
    const bool whole =
        ret == Z_STREAM_END && s.avail_in == 0 && fed == body.size() && out.size() == expected_usize;
    inflateEnd(&s);
    if (!whole)
        return std::nullopt;
    return out;
}

std::optional<ParsedZip> parse_single_zip(ByteSpan in, std::uint64_t max_inflated) {
    if (in.size() < 22)
        return std::nullopt;
    const std::size_t lo = in.size() > 22 + 65535 ? in.size() - 22 - 65535 : 0;
    std::optional<std::size_t> eocd;
    for (std::size_t p = in.size() - 22 + 1; p-- > lo;) {
        if (le32(in.data() + p) == 0x06054B50u && p + 22 + le16(in.data() + p + 20) == in.size()) {
            eocd = p;
            break;
        }
    }
    if (!eocd)
        return std::nullopt;
    const std::uint16_t disk = le16(in.data() + *eocd + 4);
    const std::uint16_t cd_disk = le16(in.data() + *eocd + 6);
    const std::uint16_t disk_entries = le16(in.data() + *eocd + 8);
    const std::uint16_t entries = le16(in.data() + *eocd + 10);
    const std::uint32_t cd_size = le32(in.data() + *eocd + 12);
    const std::uint32_t cd_off = le32(in.data() + *eocd + 16);
    if (disk != 0 || cd_disk != 0 || disk_entries != entries || entries == 0 || entries > 4096 ||
        entries == 0xFFFFu)
        return std::nullopt;
    if (cd_size == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu || cd_size > *eocd || cd_off != *eocd - cd_size)
        return std::nullopt;

    struct RawCd {
        std::size_t cd_pos = 0;
        std::uint32_t local = 0;
        std::uint32_t csize = 0;
        std::uint32_t usize = 0;
    };
    std::vector<RawCd> cds;
    cds.reserve(entries);
    std::size_t p = cd_off;
    for (std::uint16_t i = 0; i < entries; ++i) {
        if (p + 46 > *eocd || le32(in.data() + p) != 0x02014B50u)
            return std::nullopt;
        const std::uint16_t nlen = le16(in.data() + p + 28);
        const std::uint16_t elen = le16(in.data() + p + 30);
        const std::uint16_t clen = le16(in.data() + p + 32);
        if (46ull + nlen + elen + clen > *eocd - p)
            return std::nullopt;
        cds.push_back({p, le32(in.data() + p + 42), le32(in.data() + p + 20), le32(in.data() + p + 24)});
        p += 46 + nlen + elen + clen;
    }
    if (p != *eocd)
        return std::nullopt;

    if (cds.front().local != 0)
        return std::nullopt;
    for (std::size_t i = 1; i < cds.size(); ++i)
        if (cds[i].local <= cds[i - 1].local)
            return std::nullopt;

    ParsedZip z;
    z.archive_comment.assign(in.begin() + static_cast<std::ptrdiff_t>(*eocd + 22), in.end());
    z.entries.reserve(entries);
    std::uint64_t remaining_budget = max_inflated;

    for (std::size_t i = 0; i < cds.size(); ++i) {
        const std::size_t cp = cds[i].cd_pos;
        const std::size_t loc = cds[i].local;
        const std::size_t next_loc =
            (i + 1 < cds.size()) ? std::size_t{cds[i + 1].local} : std::size_t{cd_off};
        if (loc + 30 > next_loc || le32(in.data() + loc) != 0x04034B50u)
            return std::nullopt;

        ParsedZipEntry e;
        e.ver_made = le16(in.data() + cp + 4);
        e.ver_needed_cd = le16(in.data() + cp + 6);
        e.flags = le16(in.data() + cp + 8);
        e.method = le16(in.data() + cp + 10);
        e.mtime = le16(in.data() + cp + 12);
        e.mdate = le16(in.data() + cp + 14);
        e.crc = le32(in.data() + cp + 16);
        const std::uint32_t csize = cds[i].csize;
        const std::uint32_t usize = cds[i].usize;
        const std::uint16_t cd_nlen = le16(in.data() + cp + 28);
        const std::uint16_t cd_elen = le16(in.data() + cp + 30);
        const std::uint16_t cd_clen = le16(in.data() + cp + 32);
        e.disk_start = le16(in.data() + cp + 34);
        e.int_attr = le16(in.data() + cp + 36);
        e.ext_attr = le32(in.data() + cp + 38);

        if ((e.flags & 0x0001u) != 0 || (e.method != 0 && e.method != 8))
            return std::nullopt;
        if (csize == 0xFFFFFFFFu || usize == 0xFFFFFFFFu || e.disk_start != 0)
            return std::nullopt;

        e.ver_needed_loc = le16(in.data() + loc + 4);
        const std::uint16_t l_flags = le16(in.data() + loc + 6);
        const std::uint16_t l_method = le16(in.data() + loc + 8);
        const std::uint16_t l_mtime = le16(in.data() + loc + 10);
        const std::uint16_t l_mdate = le16(in.data() + loc + 12);
        const std::uint32_t l_crc = le32(in.data() + loc + 14);
        const std::uint32_t l_csize = le32(in.data() + loc + 18);
        const std::uint32_t l_usize = le32(in.data() + loc + 22);
        const std::uint16_t l_nlen = le16(in.data() + loc + 26);
        const std::uint16_t l_elen = le16(in.data() + loc + 28);

        if (l_flags != e.flags || l_method != e.method || l_mtime != e.mtime || l_mdate != e.mdate ||
            l_nlen != cd_nlen)
            return std::nullopt;
        if (30ull + l_nlen + l_elen > next_loc - loc)
            return std::nullopt;
        const std::size_t data_off = loc + 30 + l_nlen + l_elen;
        if (std::memcmp(in.data() + loc + 30, in.data() + cp + 46, cd_nlen) != 0)
            return std::nullopt;

        const ByteSpan loc_extra = in.subspan(loc + 30 + l_nlen, l_elen);
        const ByteSpan cd_extra = in.subspan(cp + 46 + cd_nlen, cd_elen);
        if (extra_has_zip64(loc_extra) || extra_has_zip64(cd_extra))
            return std::nullopt;

        if ((e.flags & 0x0008u) == 0) {
            if (l_crc != e.crc || l_csize != csize || l_usize != usize)
                return std::nullopt;
            if (data_off + csize != next_loc)
                return std::nullopt;
        } else {
            if (l_crc != 0 || l_csize != 0 || l_usize != 0)
                return std::nullopt;
            if (csize > next_loc - data_off)
                return std::nullopt;
            const std::size_t dd_pos = data_off + csize;
            const std::size_t dd_len = next_loc - dd_pos;
            if (dd_len == 16) {
                if (le32(in.data() + dd_pos) != 0x08074B50u || le32(in.data() + dd_pos + 4) != e.crc ||
                    le32(in.data() + dd_pos + 8) != csize || le32(in.data() + dd_pos + 12) != usize)
                    return std::nullopt;
            } else if (dd_len == 12) {
                if (le32(in.data() + dd_pos) != e.crc || le32(in.data() + dd_pos + 4) != csize ||
                    le32(in.data() + dd_pos + 8) != usize)
                    return std::nullopt;
            } else {
                return std::nullopt;
            }
        }

        const ByteSpan payload = in.subspan(data_off, csize);
        if (e.method == 0) {
            if (csize != usize || usize > remaining_budget)
                return std::nullopt;
            remaining_budget -= usize;
            e.plain.assign(payload.begin(), payload.end());
        } else {
            z.has_deflate = true;
            auto inf = inflate_raw_exact(payload, usize, remaining_budget);
            if (!inf)
                return std::nullopt;
            remaining_budget -= inf->size();
            e.plain = std::move(*inf);
        }
        if (zlib_crc32_all(e.plain) != e.crc)
            return std::nullopt;

        e.name.assign(in.data() + cp + 46, in.data() + cp + 46 + cd_nlen);
        e.local_extra.assign(loc_extra.begin(), loc_extra.end());
        e.cd_extra.assign(cd_extra.begin(), cd_extra.end());
        e.comment.assign(in.data() + cp + 46 + cd_nlen + cd_elen,
                         in.data() + cp + 46 + cd_nlen + cd_elen + cd_clen);
        z.entries.push_back(std::move(e));
    }
    if (!z.has_deflate)
        return std::nullopt;
    return z;
}

// ---- Lossless WebP (ContentOrigin kind 7) ----

struct ParsedLosslessWebp {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool has_vp8x = false;
    std::uint8_t vp8x_flags = 0;
    std::vector<std::pair<std::array<char, 4>, Bytes>> pre_chunks;
    std::vector<std::pair<std::array<char, 4>, Bytes>> post_chunks;
    Bytes rgba;
};

std::optional<ParsedLosslessWebp> parse_single_lossless_webp(ByteSpan in, std::uint64_t max_decoded) {
    if (in.size() < 20 || std::memcmp(in.data(), "RIFF", 4) != 0 ||
        std::memcmp(in.data() + 8, "WEBP", 4) != 0)
        return std::nullopt;
    const std::uint64_t riff_len = le32(in.data() + 4);
    if (8ull + riff_len != in.size())
        return std::nullopt;

    WebPBitstreamFeatures feat{};
    if (WebPGetFeatures(in.data(), in.size(), &feat) != VP8_STATUS_OK)
        return std::nullopt;
    if (feat.format != 2 || feat.has_animation != 0 || feat.width <= 0 || feat.height <= 0 ||
        feat.width > 16383 || feat.height > 16383)
        return std::nullopt;

    ParsedLosslessWebp res;
    res.width = static_cast<std::uint32_t>(feat.width);
    res.height = static_cast<std::uint32_t>(feat.height);
    const auto rgba_bytes = checked_mul(std::uint64_t{res.width} * 4u, res.height);
    if (!rgba_bytes || *rgba_bytes > max_decoded)
        return std::nullopt;

    bool saw_vp8l = false;
    std::size_t pos = 12;
    while (pos < in.size()) {
        if (in.size() - pos < 8)
            return std::nullopt;
        std::array<char, 4> tag{};
        std::memcpy(tag.data(), in.data() + pos, 4);
        const std::uint32_t clen = le32(in.data() + pos + 4);
        pos += 8;
        if (clen > in.size() - pos)
            return std::nullopt;
        const bool odd = (clen & 1u) != 0;
        if (odd && clen == in.size() - pos)
            return std::nullopt;

        if (std::memcmp(tag.data(), "VP8L", 4) == 0) {
            if (saw_vp8l || clen < 5)
                return std::nullopt;
            saw_vp8l = true;
        } else if (std::memcmp(tag.data(), "VP8X", 4) == 0) {
            if (pos != 20 || clen != 10 || (in[pos] & 0x02u) != 0)
                return std::nullopt;
            res.has_vp8x = true;
            res.vp8x_flags = in[pos];
        } else if (std::memcmp(tag.data(), "ICCP", 4) == 0 || std::memcmp(tag.data(), "EXIF", 4) == 0 ||
                   std::memcmp(tag.data(), "XMP ", 4) == 0) {
            Bytes payload(in.data() + pos, in.data() + pos + clen);
            if (!saw_vp8l)
                res.pre_chunks.emplace_back(tag, std::move(payload));
            else
                res.post_chunks.emplace_back(tag, std::move(payload));
        } else {
            return std::nullopt;
        }
        pos += static_cast<std::size_t>(clen) + (odd ? 1u : 0u);
    }
    if (!saw_vp8l || pos != in.size())
        return std::nullopt;

    res.rgba.resize(static_cast<std::size_t>(*rgba_bytes));
    if (!WebPDecodeRGBAInto(in.data(), in.size(), res.rgba.data(), res.rgba.size(),
                            static_cast<int>(res.width * 4u)))
        return std::nullopt;
    return res;
}

// ---- Lossless JPEG XL (ContentOrigin kind 8) ----

std::uint32_t be32_r(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

void put_be32_r(Bytes& out, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8)
        out.push_back(static_cast<std::uint8_t>(v >> s));
}

struct ParsedLosslessJxl {
    bool is_container = false;
    std::vector<std::pair<std::array<char, 4>, Bytes>> pre_boxes;
    std::vector<std::pair<std::array<char, 4>, Bytes>> post_boxes;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint8_t channels = 0;
    std::uint8_t depth = 8;
    Bytes pixels;
};

struct JxlDecDel {
    void operator()(JxlDecoder* d) const noexcept { JxlDecoderDestroy(d); }
};

void* jxl_reencode_alloc(void* opaque, std::size_t size) noexcept {
    return static_cast<codecs::CappedAllocator*>(opaque)->allocate(size);
}

void jxl_reencode_free(void* opaque, void* address) noexcept {
    static_cast<codecs::CappedAllocator*>(opaque)->release(address);
}

std::optional<ParsedLosslessJxl> parse_single_lossless_jxl(ByteSpan in, std::uint64_t max_decoded) {
    if (in.size() < 2)
        return std::nullopt;
    ParsedLosslessJxl res;
    ByteSpan cs;
    static constexpr std::uint8_t kSig[12] = {0, 0, 0, 0x0C, 'J', 'X', 'L', ' ', 0x0D, 0x0A, 0x87, 0x0A};
    if (in[0] == 0xFF && in[1] == 0x0A) {
        cs = in;
    } else if (in.size() >= 20 && std::memcmp(in.data(), kSig, 12) == 0) {
        res.is_container = true;
        bool saw_jxlc = false;
        std::size_t pos = 0;
        while (pos < in.size()) {
            if (in.size() - pos < 8)
                return std::nullopt;
            std::uint64_t bsize = be32_r(in.data() + pos);
            std::array<char, 4> btype{};
            std::memcpy(btype.data(), in.data() + pos + 4, 4);
            if (bsize == 0)
                bsize = in.size() - pos;
            else if (bsize < 8 || bsize > in.size() - pos)
                return std::nullopt;
            const ByteSpan payload = in.subspan(pos + 8, static_cast<std::size_t>(bsize) - 8);
            if (std::memcmp(btype.data(), "jbrd", 4) == 0 || std::memcmp(btype.data(), "jBRD", 4) == 0 ||
                std::memcmp(btype.data(), "jxlp", 4) == 0)
                return std::nullopt;
            if (std::memcmp(btype.data(), "jxlc", 4) == 0) {
                if (saw_jxlc || payload.size() < 2 || payload[0] != 0xFF || payload[1] != 0x0A)
                    return std::nullopt;
                saw_jxlc = true;
                cs = payload;
            } else {
                Bytes copy(payload.begin(), payload.end());
                if (!saw_jxlc)
                    res.pre_boxes.emplace_back(btype, std::move(copy));
                else
                    res.post_boxes.emplace_back(btype, std::move(copy));
            }
            pos += static_cast<std::size_t>(bsize);
        }
        if (!saw_jxlc)
            return std::nullopt;
    } else {
        return std::nullopt;
    }

    const std::uint64_t mem_cap = std::min<std::uint64_t>(
        512ull << 20, std::max<std::uint64_t>(64ull << 20, max_decoded * 4 + (64ull << 20)));
    codecs::CappedAllocator cap(mem_cap);
    const JxlMemoryManager mm{&cap, &jxl_reencode_alloc, &jxl_reencode_free};
    std::unique_ptr<JxlDecoder, JxlDecDel> dec(JxlDecoderCreate(&mm));
    if (!dec)
        return std::nullopt;
    if (JxlDecoderSetKeepOrientation(dec.get(), JXL_TRUE) != JXL_DEC_SUCCESS ||
        JxlDecoderSetUnpremultiplyAlpha(dec.get(), JXL_FALSE) != JXL_DEC_SUCCESS ||
        JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING |
                                                 JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS)
        return std::nullopt;
    if (JxlDecoderSetInput(dec.get(), cs.data(), cs.size()) != JXL_DEC_SUCCESS)
        return std::nullopt;
    JxlDecoderCloseInput(dec.get());

    JxlPixelFormat fmt{};
    bool got_info = false, got_color = false, got_image = false;
    for (;;) {
        const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
        if (cap.exceeded() || cap.out_of_memory())
            return std::nullopt;
        if (st == JXL_DEC_BASIC_INFO) {
            JxlBasicInfo info;
            std::memset(&info, 0, sizeof(info));
            if (JxlDecoderGetBasicInfo(dec.get(), &info) != JXL_DEC_SUCCESS)
                return std::nullopt;
            if (info.xsize == 0 || info.ysize == 0 || info.xsize > 16384 || info.ysize > 16384)
                return std::nullopt;
            if ((info.bits_per_sample != 8 && info.bits_per_sample != 16) ||
                info.exponent_bits_per_sample != 0)
                return std::nullopt;
            if (info.uses_original_profile != JXL_TRUE || info.have_animation != JXL_FALSE ||
                info.orientation != JXL_ORIENT_IDENTITY || info.intrinsic_xsize != info.xsize ||
                info.intrinsic_ysize != info.ysize)
                return std::nullopt;
            if ((info.num_color_channels != 1 && info.num_color_channels != 3) || info.num_extra_channels > 1)
                return std::nullopt;
            if (info.num_extra_channels == 1 &&
                (info.alpha_bits != info.bits_per_sample || info.alpha_exponent_bits != 0 ||
                 info.alpha_premultiplied != JXL_FALSE))
                return std::nullopt;

            res.width = info.xsize;
            res.height = info.ysize;
            res.channels = static_cast<std::uint8_t>(info.num_color_channels + info.num_extra_channels);
            res.depth = static_cast<std::uint8_t>(info.bits_per_sample);
            const auto need =
                checked_mul(std::uint64_t{res.width} * res.channels * (res.depth / 8u), res.height);
            if (!need || *need > max_decoded)
                return std::nullopt;
            fmt = {res.channels, res.depth == 16 ? JXL_TYPE_UINT16 : JXL_TYPE_UINT8, JXL_LITTLE_ENDIAN, 0};
            res.pixels.resize(static_cast<std::size_t>(*need));
            got_info = true;
        } else if (st == JXL_DEC_COLOR_ENCODING) {
            if (!got_info)
                return std::nullopt;
            JxlColorEncoding prof;
            JxlColorEncoding want;
            std::memset(&prof, 0, sizeof(prof));
            std::memset(&want, 0, sizeof(want));
            if (JxlDecoderGetColorAsEncodedProfile(dec.get(), JXL_COLOR_PROFILE_TARGET_ORIGINAL, &prof) !=
                JXL_DEC_SUCCESS)
                return std::nullopt;
            const bool is_gray = (res.channels == 1 || res.channels == 2);
            JxlColorEncodingSetToSRGB(&want, is_gray ? JXL_TRUE : JXL_FALSE);
            if (prof.color_space != want.color_space || prof.white_point != want.white_point ||
                (!is_gray && prof.primaries != want.primaries) ||
                prof.transfer_function != want.transfer_function ||
                prof.rendering_intent != want.rendering_intent)
                return std::nullopt;
            got_color = true;
        } else if (st == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
            if (!got_info || !got_color || got_image)
                return std::nullopt;
            std::size_t buf_sz = 0;
            if (JxlDecoderImageOutBufferSize(dec.get(), &fmt, &buf_sz) != JXL_DEC_SUCCESS ||
                buf_sz != res.pixels.size())
                return std::nullopt;
            if (JxlDecoderSetImageOutBuffer(dec.get(), &fmt, res.pixels.data(), res.pixels.size()) !=
                JXL_DEC_SUCCESS)
                return std::nullopt;
        } else if (st == JXL_DEC_FULL_IMAGE) {
            got_image = true;
        } else if (st == JXL_DEC_SUCCESS) {
            break;
        } else {
            return std::nullopt;
        }
    }
    if (!got_image || JxlDecoderReleaseInput(dec.get()) != 0)
        return std::nullopt;
    return res;
}

} // namespace

std::optional<Bytes> bzip2_reencode(ByteSpan input, std::uint64_t max_decompressed) {
    const auto plain = decode_single_bzip2(input, max_decompressed);
    if (!plain)
        return std::nullopt;
    auto out = encode_pinned_bzip2(*plain, 9);
    if (!out)
        return std::nullopt;
    if (out->size() == input.size() && std::memcmp(out->data(), input.data(), out->size()) == 0)
        return std::nullopt;
    const auto again = decode_single_bzip2(*out, max_decompressed);
    if (!again || *again != *plain)
        return std::nullopt;
    return out;
}

std::optional<Bytes> xz_reencode(ByteSpan input, std::uint64_t max_decompressed) {
    const auto parsed = decode_single_xz(input, max_decompressed);
    if (!parsed)
        return std::nullopt;
    auto out = pinned_xz_stream(parsed->plain, 6, false, parsed->check);
    if (!out)
        return std::nullopt;
    if (out->size() == input.size() && std::memcmp(out->data(), input.data(), out->size()) == 0)
        return std::nullopt;
    const auto again = decode_single_xz(*out, max_decompressed);
    if (!again || again->check != parsed->check || again->plain != parsed->plain)
        return std::nullopt;
    return std::move(*out);
}

std::optional<Bytes> zip_reencode(ByteSpan input, std::uint64_t max_inflated) {
    const auto parsed = parse_single_zip(input, max_inflated);
    if (!parsed)
        return std::nullopt;

    Bytes out;
    out.reserve(input.size());
    Bytes cd;

    for (const auto& e : parsed->entries) {
        Bytes body;
        std::uint16_t new_flags = static_cast<std::uint16_t>(e.flags & ~0x0008u);
        if (e.method == 0) {
            body = e.plain;
        } else {
            new_flags = static_cast<std::uint16_t>(new_flags & ~0x0006u);
            auto def = pinned_deflate(e.plain, 6, 8, 15, Z_DEFAULT_STRATEGY);
            if (!def)
                return std::nullopt;
            body = std::move(*def);
        }
        if (out.size() > 0xFFFFFFFEull || body.size() > 0xFFFFFFFEull || e.plain.size() > 0xFFFFFFFEull)
            return std::nullopt;
        const auto local_off = static_cast<std::uint32_t>(out.size());
        const auto csize = static_cast<std::uint32_t>(body.size());
        const auto usize = static_cast<std::uint32_t>(e.plain.size());

        // Local file header
        put_le32(out, 0x04034B50u);
        put_le16(out, e.ver_needed_loc);
        put_le16(out, new_flags);
        put_le16(out, e.method);
        put_le16(out, e.mtime);
        put_le16(out, e.mdate);
        put_le32(out, e.crc);
        put_le32(out, csize);
        put_le32(out, usize);
        put_le16(out, static_cast<std::uint16_t>(e.name.size()));
        put_le16(out, static_cast<std::uint16_t>(e.local_extra.size()));
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.local_extra.begin(), e.local_extra.end());
        out.insert(out.end(), body.begin(), body.end());

        // Central directory header
        put_le32(cd, 0x02014B50u);
        put_le16(cd, e.ver_made);
        put_le16(cd, e.ver_needed_cd);
        put_le16(cd, new_flags);
        put_le16(cd, e.method);
        put_le16(cd, e.mtime);
        put_le16(cd, e.mdate);
        put_le32(cd, e.crc);
        put_le32(cd, csize);
        put_le32(cd, usize);
        put_le16(cd, static_cast<std::uint16_t>(e.name.size()));
        put_le16(cd, static_cast<std::uint16_t>(e.cd_extra.size()));
        put_le16(cd, static_cast<std::uint16_t>(e.comment.size()));
        put_le16(cd, e.disk_start);
        put_le16(cd, e.int_attr);
        put_le32(cd, e.ext_attr);
        put_le32(cd, local_off);
        cd.insert(cd.end(), e.name.begin(), e.name.end());
        cd.insert(cd.end(), e.cd_extra.begin(), e.cd_extra.end());
        cd.insert(cd.end(), e.comment.begin(), e.comment.end());
    }

    if (out.size() > 0xFFFFFFFEull || cd.size() > 0xFFFFFFFEull)
        return std::nullopt;
    const auto cd_off = static_cast<std::uint32_t>(out.size());
    const auto cd_size = static_cast<std::uint32_t>(cd.size());
    out.insert(out.end(), cd.begin(), cd.end());

    // End of central directory
    const auto n_entries = static_cast<std::uint16_t>(parsed->entries.size());
    put_le32(out, 0x06054B50u);
    put_le16(out, 0);
    put_le16(out, 0);
    put_le16(out, n_entries);
    put_le16(out, n_entries);
    put_le32(out, cd_size);
    put_le32(out, cd_off);
    put_le16(out, static_cast<std::uint16_t>(parsed->archive_comment.size()));
    out.insert(out.end(), parsed->archive_comment.begin(), parsed->archive_comment.end());

    if (out.size() == input.size() && std::memcmp(out.data(), input.data(), out.size()) == 0)
        return std::nullopt;

    const auto again = parse_single_zip(out, max_inflated);
    if (!again || again->entries.size() != parsed->entries.size() ||
        again->archive_comment != parsed->archive_comment)
        return std::nullopt;
    for (std::size_t i = 0; i < parsed->entries.size(); ++i) {
        if (again->entries[i].name != parsed->entries[i].name ||
            again->entries[i].crc != parsed->entries[i].crc ||
            again->entries[i].plain != parsed->entries[i].plain)
            return std::nullopt;
    }
    return out;
}

std::optional<Bytes> webp_reencode(ByteSpan input, std::uint64_t max_decoded) {
    const auto parsed = parse_single_lossless_webp(input, max_decoded);
    if (!parsed)
        return std::nullopt;

    const Bytes simple = webp_lossless_encode(parsed->rgba, parsed->width, parsed->height, 4, 6, true);
    if (simple.size() < 20 || std::memcmp(simple.data() + 12, "VP8L", 4) != 0)
        return std::nullopt;
    const std::uint32_t vp8l_len = le32(simple.data() + 16);
    if (vp8l_len > simple.size() - 20)
        return std::nullopt;
    const ByteSpan vp8l(simple.data() + 20, vp8l_len);

    Bytes out;
    auto add_chunk = [&](const char* tag, ByteSpan payload) {
        out.insert(out.end(), tag, tag + 4);
        put_le32(out, static_cast<std::uint32_t>(payload.size()));
        out.insert(out.end(), payload.begin(), payload.end());
        if ((payload.size() & 1u) != 0)
            out.push_back(0);
    };

    out.insert(out.end(), {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'E', 'B', 'P'});
    const bool need_vp8x = parsed->has_vp8x || !parsed->pre_chunks.empty() || !parsed->post_chunks.empty();
    if (need_vp8x) {
        std::uint8_t flags = static_cast<std::uint8_t>(parsed->vp8x_flags & (0x20u | 0x10u | 0x08u | 0x04u));
        for (const auto& [t, _] : parsed->pre_chunks) {
            if (std::memcmp(t.data(), "ICCP", 4) == 0)
                flags |= 0x20u;
            if (std::memcmp(t.data(), "EXIF", 4) == 0)
                flags |= 0x08u;
            if (std::memcmp(t.data(), "XMP ", 4) == 0)
                flags |= 0x04u;
        }
        for (const auto& [t, _] : parsed->post_chunks) {
            if (std::memcmp(t.data(), "ICCP", 4) == 0)
                flags |= 0x20u;
            if (std::memcmp(t.data(), "EXIF", 4) == 0)
                flags |= 0x08u;
            if (std::memcmp(t.data(), "XMP ", 4) == 0)
                flags |= 0x04u;
        }
        for (std::size_t i = 3; i < parsed->rgba.size(); i += 4) {
            if (parsed->rgba[i] != 255) {
                flags |= 0x10u; // alpha present
                break;
            }
        }
        const std::uint32_t wm1 = parsed->width - 1, hm1 = parsed->height - 1;
        const std::array<std::uint8_t, 10> vp8x{
            flags,
            0,
            0,
            0,
            static_cast<std::uint8_t>(wm1),
            static_cast<std::uint8_t>(wm1 >> 8),
            static_cast<std::uint8_t>(wm1 >> 16),
            static_cast<std::uint8_t>(hm1),
            static_cast<std::uint8_t>(hm1 >> 8),
            static_cast<std::uint8_t>(hm1 >> 16),
        };
        add_chunk("VP8X", vp8x);
    }
    for (const auto& [t, payload] : parsed->pre_chunks)
        add_chunk(t.data(), payload);
    add_chunk("VP8L", vp8l);
    for (const auto& [t, payload] : parsed->post_chunks)
        add_chunk(t.data(), payload);

    if (out.size() - 8 > 0xFFFFFFFEull)
        return std::nullopt;
    const auto riff_sz = static_cast<std::uint32_t>(out.size() - 8);
    out[4] = static_cast<std::uint8_t>(riff_sz);
    out[5] = static_cast<std::uint8_t>(riff_sz >> 8);
    out[6] = static_cast<std::uint8_t>(riff_sz >> 16);
    out[7] = static_cast<std::uint8_t>(riff_sz >> 24);

    if (out.size() == input.size() && std::memcmp(out.data(), input.data(), out.size()) == 0)
        return std::nullopt;
    const auto again = parse_single_lossless_webp(out, max_decoded);
    if (!again || again->width != parsed->width || again->height != parsed->height ||
        again->rgba != parsed->rgba || again->pre_chunks != parsed->pre_chunks ||
        again->post_chunks != parsed->post_chunks)
        return std::nullopt;
    return out;
}

std::optional<Bytes> jxl_reencode(ByteSpan input, std::uint64_t max_decoded) {
    const auto parsed = parse_single_lossless_jxl(input, max_decoded);
    if (!parsed)
        return std::nullopt;

    const Bytes enc = jxl_lossless_encode(parsed->pixels, parsed->width, parsed->height, parsed->channels,
                                          parsed->depth, false, 7);
    const ByteSpan cs = jxl_codestream_of(enc);
    if (cs.empty())
        return std::nullopt;

    Bytes out;
    if (!parsed->is_container) {
        out = enc;
    } else {
        auto add_box = [&](const char* btype, ByteSpan payload) -> bool {
            if (payload.size() > 0xFFFFFFF7ull)
                return false;
            put_be32_r(out, static_cast<std::uint32_t>(8 + payload.size()));
            out.insert(out.end(), btype, btype + 4);
            out.insert(out.end(), payload.begin(), payload.end());
            return true;
        };
        for (const auto& [t, payload] : parsed->pre_boxes)
            if (!add_box(t.data(), payload))
                return std::nullopt;
        if (!add_box("jxlc", cs))
            return std::nullopt;
        for (const auto& [t, payload] : parsed->post_boxes)
            if (!add_box(t.data(), payload))
                return std::nullopt;
    }

    if (out.size() == input.size() && std::memcmp(out.data(), input.data(), out.size()) == 0)
        return std::nullopt;
    const auto again = parse_single_lossless_jxl(out, max_decoded);
    if (!again || again->width != parsed->width || again->height != parsed->height ||
        again->channels != parsed->channels || again->depth != parsed->depth ||
        again->pixels != parsed->pixels || again->pre_boxes != parsed->pre_boxes ||
        again->post_boxes != parsed->post_boxes)
        return std::nullopt;
    return out;
}

} // namespace packer::transforms
