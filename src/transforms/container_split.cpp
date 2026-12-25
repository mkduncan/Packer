// Container decomposition (D-0033). Separates pieces of a stream
// so that each can be identified, transformed, and compressed on its own:
// regular TAR members, stored (method 0) ZIP entries, ar members, or the
// sub-streams a caller names. The derived stream's parts are the skeleton (every byte
// outside the pieces, in order) followed by the pieces; its parameters are
// the number of pieces and, for each, the skeleton bytes before it
// (docs/format/methods.md "container-split"). The inverse only interleaves,
// so the format depends on no container parser.

#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <set>
#include <unordered_set>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kMaxPieces = 65536;
constexpr std::uint64_t kMinPiece = 64;
constexpr std::uint64_t kMaxInput = 2ull << 30;
constexpr std::size_t kMaxMediaScanBytes = 256u << 20;
constexpr std::size_t kMaxMediaProbes = 4096;
constexpr std::size_t kMaxJpegMarkers = 4096;
constexpr std::size_t kMaxPngChunks = 8192;
constexpr std::size_t kMinEmbeddedJpeg = 512;
constexpr std::size_t kMinEmbeddedPng = 256;
constexpr std::size_t kMinEmbeddedWav = 512;

std::uint32_t le16(ByteSpan b, std::uint64_t at) {
    return b[static_cast<std::size_t>(at)] | (std::uint32_t{b[static_cast<std::size_t>(at + 1)]} << 8);
}
std::uint32_t be16(ByteSpan b, std::uint64_t at) {
    return (std::uint32_t{b[static_cast<std::size_t>(at)]} << 8) | b[static_cast<std::size_t>(at + 1)];
}
std::uint32_t le32(ByteSpan b, std::uint64_t at) {
    return le16(b, at) | (le16(b, at + 2) << 16);
}
std::uint32_t be32(ByteSpan b, std::uint64_t at) {
    return (be16(b, at) << 16) | be16(b, at + 2);
}
std::uint64_t le64(ByteSpan b, std::uint64_t at) {
    return std::uint64_t{le32(b, at)} | (std::uint64_t{le32(b, at + 4)} << 32);
}

std::vector<Piece> sort_disjoint(std::vector<Piece> pieces) {
    std::sort(pieces.begin(), pieces.end(), [](const Piece& a, const Piece& b) {
        return a.offset != b.offset ? a.offset < b.offset : a.length > b.length;
    });
    std::vector<Piece> out;
    for (const auto& pc : pieces)
        if (out.empty() || pc.offset >= out.back().offset + out.back().length)
            out.push_back(pc);
    return out;
}

// TAR: octal (or base-256) numeric field.
std::optional<std::uint64_t> tar_number(ByteSpan f) {
    if (f[0] & 0x80) {
        if (f[0] != 0x80)
            return std::nullopt; // negative or too large
        std::uint64_t v = 0;
        for (std::size_t i = 1; i < f.size(); ++i) {
            if (v >> 56)
                return std::nullopt;
            v = (v << 8) | f[i];
        }
        return v;
    }
    std::uint64_t v = 0;
    std::size_t i = 0;
    while (i < f.size() && f[i] == ' ')
        ++i;
    bool any = false;
    for (; i < f.size() && f[i] >= '0' && f[i] <= '7'; ++i) {
        if (v >> 60)
            return std::nullopt;
        v = v * 8 + (f[i] - '0');
        any = true;
    }
    for (; i < f.size(); ++i)
        if (f[i] != ' ' && f[i] != 0)
            return std::nullopt;
    return any ? std::optional<std::uint64_t>(v) : std::nullopt;
}

bool tar_header_ok(ByteSpan h) {
    const auto stored = tar_number(h.subspan(148, 8));
    if (!stored)
        return false;
    std::uint64_t u = 0;
    std::int64_t s = 0;
    for (std::size_t i = 0; i < 512; ++i) {
        const std::uint8_t c = (i >= 148 && i < 156) ? ' ' : h[i];
        u += c;
        s += static_cast<std::int8_t>(c);
    }
    return *stored == u || static_cast<std::int64_t>(*stored) == s;
}

// Parses POSIX.1-2001 PAX `<len> <key>=<value>\n` records for a `size=` override.
std::optional<std::uint64_t> parse_pax_size(ByteSpan pax) {
    std::optional<std::uint64_t> found;
    std::size_t pos = 0;
    while (pos < pax.size()) {
        std::uint64_t rec_len = 0;
        std::size_t p = pos;
        while (p < pax.size() && pax[p] >= '0' && pax[p] <= '9') {
            if (rec_len > pax.size())
                return found;
            rec_len = rec_len * 10 + (pax[p] - '0');
            ++p;
        }
        if (rec_len < 5 || p == pos || p >= pax.size() || pax[p] != ' ' || rec_len > pax.size() - pos)
            break;
        const std::size_t end = pos + static_cast<std::size_t>(rec_len);
        if (pax[end - 1] != '\n')
            break;
        ++p; // skip ' '
        if (end - p > 6 && std::memcmp(pax.data() + p, "size=", 5) == 0) {
            p += 5;
            std::uint64_t val = 0;
            bool ok = p < end - 1;
            for (; p < end - 1; ++p) {
                if (pax[p] < '0' || pax[p] > '9' || val > (~0ull - 9) / 10) {
                    ok = false;
                    break;
                }
                val = val * 10 + (pax[p] - '0');
            }
            if (ok)
                found = val;
        }
        pos = end;
    }
    return found;
}

std::optional<ContainerLayout> tar_layout(ByteSpan in) {
    ContainerLayout l;
    l.kind = "TAR";
    std::uint64_t pos = 0;
    std::optional<std::uint64_t> global_pax_size;
    std::optional<std::uint64_t> next_pax_size;
    while (pos + 512 <= in.size()) {
        const ByteSpan h = in.subspan(static_cast<std::size_t>(pos), 512);
        if (std::all_of(h.begin(), h.end(), [](std::uint8_t c) { return c == 0; }))
            break; // end of archive
        if (!tar_header_ok(h))
            break;
        const auto hdr_size = tar_number(h.subspan(124, 12));
        if (!hdr_size)
            break;
        const std::uint8_t type = h[156];
        const std::uint64_t data = pos + 512;
        if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
            if (*hdr_size > (~0ull - 511) || *hdr_size > in.size())
                break;
            const std::uint64_t blocks = (*hdr_size + 511) / 512 * 512;
            if (blocks > in.size() - data)
                break;
            if (type == 'x' || type == 'g') {
                const auto ov = parse_pax_size(
                    in.subspan(static_cast<std::size_t>(data), static_cast<std::size_t>(*hdr_size)));
                if (type == 'x')
                    next_pax_size = ov;
                else if (ov)
                    global_pax_size = ov;
            }
            pos = data + blocks;
            continue;
        }
        const std::uint64_t size = next_pax_size     ? *next_pax_size
                                   : global_pax_size ? *global_pax_size
                                                     : *hdr_size;
        next_pax_size.reset();
        if (size > (~0ull - 511))
            break;
        const std::uint64_t blocks = (size + 511) / 512 * 512;
        if (size > in.size() || blocks > in.size() - data)
            break;
        if ((type == '0' || type == 0 || type == '7') && size >= kMinPiece)
            l.pieces.push_back({data, size});
        pos = data + blocks;
    }
    if (pos == 0)
        return std::nullopt;
    return l;
}

std::optional<ContainerLayout> zip_layout(ByteSpan in) {
    if (in.size() < 22)
        return std::nullopt;
    // End of central directory: the last signature within the comment range.
    const std::uint64_t lo = in.size() > 22 + 65535 ? in.size() - 22 - 65535 : 0;
    std::optional<std::uint64_t> eocd;
    for (std::uint64_t p = in.size() - 22 + 1; p-- > lo;)
        if (le32(in, p) == 0x06054B50 && p + 22 + le16(in, p + 20) == in.size()) {
            eocd = p;
            break;
        }
    if (!eocd)
        return std::nullopt;
    std::uint64_t entries = le16(in, *eocd + 10);
    std::uint64_t cd_size = le32(in, *eocd + 12);
    std::uint64_t cd_off = le32(in, *eocd + 16);
    std::uint64_t cd_end = *eocd;
    if (cd_size == 0xFFFFFFFF || cd_off == 0xFFFFFFFF || entries == 0xFFFF) {
        // ZIP64: require a valid 20-byte ZIP64 EOCD Locator immediately before EOCD
        // and a matching ZIP64 EOCD record ending at *eocd - 20.
        if (*eocd < 20 + 56 || le32(in, *eocd - 20) != 0x07064B50u)
            return std::nullopt;
        const std::uint64_t loc = *eocd - 20;
        const std::uint64_t z64_rel = le64(in, loc + 8);
        // Support both zero-prefixed and SFX-prefixed ZIP64: the ZIP64 EOCD record
        // ends immediately before the locator (`z64_pos + 12 + rec_size == loc`).
        // With a non-zero SFX prefix `base`, `z64_pos = base + z64_rel` and
        // `z_cd_off + z_cd_size == z64_rel`.
        std::optional<std::uint64_t> z64_pos;
        if (z64_rel <= loc - 56 && le32(in, z64_rel) == 0x06064B50u && le64(in, z64_rel + 4) >= 44 &&
            le64(in, z64_rel + 4) <= loc - 12 - z64_rel && z64_rel + 12 + le64(in, z64_rel + 4) == loc) {
            z64_pos = z64_rel;
        } else {
            const std::uint64_t min_cand = loc > 56 + 4096 ? std::max(z64_rel, loc - 56 - 4096) : z64_rel;
            for (std::uint64_t cand = loc - 56 + 1; cand-- > min_cand;) {
                if (le32(in, cand) != 0x06064B50u)
                    continue;
                const std::uint64_t rec_size = le64(in, cand + 4);
                if (rec_size < 44 || rec_size > loc - 12 - cand || cand + 12 + rec_size != loc)
                    continue;
                const std::uint64_t z_cd_size = le64(in, cand + 40);
                const std::uint64_t z_cd_off = le64(in, cand + 48);
                if (z_cd_size <= z64_rel && z_cd_off == z64_rel - z_cd_size) {
                    z64_pos = cand;
                    break;
                }
            }
        }
        if (!z64_pos)
            return std::nullopt;
        const std::uint64_t z_entries = le64(in, *z64_pos + 32);
        const std::uint64_t z_cd_size = le64(in, *z64_pos + 40);
        const std::uint64_t z_cd_off = le64(in, *z64_pos + 48);
        if (entries != 0xFFFF && entries != z_entries)
            return std::nullopt;
        if (cd_size != 0xFFFFFFFF && cd_size != z_cd_size)
            return std::nullopt;
        if (cd_off != 0xFFFFFFFF && cd_off != z_cd_off)
            return std::nullopt;
        entries = z_entries;
        cd_size = z_cd_size;
        cd_off = z_cd_off;
        cd_end = *z64_pos;
    }
    if (cd_size > cd_end || cd_off > cd_end - cd_size || entries > cd_size / 46)
        return std::nullopt;
    const std::uint64_t cd = cd_end - cd_size;
    const std::uint64_t base = cd - cd_off; // bytes prepended to the archive (self-extracting stubs)
    ContainerLayout l;
    l.kind = "ZIP";
    bool has_deflate = false, has_zstd = false, has_bzip2 = false, has_xz = false, has_lzma = false;
    for (std::uint64_t p = cd, n = 0; n < entries; ++n) {
        if (p + 46 > cd_end || le32(in, p) != 0x02014B50)
            return std::nullopt;
        const std::uint32_t flags = le16(in, p + 8), method = le16(in, p + 10);
        std::uint64_t csize = le32(in, p + 20), usize = le32(in, p + 24);
        const std::uint64_t name = le16(in, p + 28), extra = le16(in, p + 30), comment = le16(in, p + 32);
        std::uint64_t local_rel = le32(in, p + 42);
        const std::uint64_t extra_pos = p + 46 + name;
        p += 46 + name + extra + comment;
        if (p > cd_end)
            return std::nullopt;
        if (usize == 0xFFFFFFFF || csize == 0xFFFFFFFF || local_rel == 0xFFFFFFFF) {
            bool resolved = false;
            for (std::uint64_t ep = extra_pos; ep + 4 <= extra_pos + extra;) {
                const std::uint32_t hid = le16(in, ep), hlen = le16(in, ep + 2);
                ep += 4;
                if (hlen > extra_pos + extra - ep)
                    break;
                if (hid == 0x0001u) {
                    std::uint64_t fp = ep;
                    bool ok = true;
                    if (usize == 0xFFFFFFFF) {
                        if (ep + hlen - fp < 8)
                            ok = false;
                        else {
                            usize = le64(in, fp);
                            fp += 8;
                        }
                    }
                    if (ok && csize == 0xFFFFFFFF) {
                        if (ep + hlen - fp < 8)
                            ok = false;
                        else {
                            csize = le64(in, fp);
                            fp += 8;
                        }
                    }
                    if (ok && local_rel == 0xFFFFFFFF) {
                        if (ep + hlen - fp < 8)
                            ok = false;
                        else
                            local_rel = le64(in, fp);
                    }
                    resolved = ok;
                    break;
                }
                ep += hlen;
            }
            if (!resolved)
                continue;
        }
        if (method == 8) {
            l.deflated_entries = true;
            has_deflate = true;
        } else if (method == 93) {
            has_zstd = true;
        } else if (method == 12) {
            has_bzip2 = true;
        } else if (method == 95) {
            has_xz = true;
        } else if (method == 14) {
            has_lzma = true;
        }
        if (method != 0 || (flags & 1) || csize != usize || csize < kMinPiece)
            continue;
        if (local_rel > cd - base)
            continue;
        const std::uint64_t local = base + local_rel;
        if (local + 30 > cd || le32(in, local) != 0x04034B50)
            continue;
        const std::uint32_t l_flags = le16(in, local + 6);
        const std::uint32_t l_method = le16(in, local + 8);
        const std::uint64_t l_name = le16(in, local + 26);
        const std::uint64_t l_extra = le16(in, local + 28);
        if (l_method != method || (l_flags & 1u) != (flags & 1u) || l_name != name)
            continue;
        if ((l_flags & 0x08u) == 0) {
            const std::uint32_t l_csize = le32(in, local + 18), l_usize = le32(in, local + 22);
            if ((l_csize != 0xFFFFFFFFu && l_csize != csize) || (l_usize != 0xFFFFFFFFu && l_usize != usize))
                continue;
        }
        const std::uint64_t data = local + 30 + l_name + l_extra;
        if (data > cd || csize > cd - data)
            continue;
        l.pieces.push_back({data, csize});
    }
    if (has_deflate)
        l.skeleton_transforms.push_back("deflate-rebuild");
    if (has_zstd)
        l.skeleton_transforms.push_back("zstd-rebuild");
    if (has_bzip2)
        l.skeleton_transforms.push_back("bzip2-rebuild");
    if (has_xz)
        l.skeleton_transforms.push_back("xz-rebuild");
    if (has_lzma)
        l.skeleton_transforms.push_back("lzma-rebuild");
    l.pieces = sort_disjoint(std::move(l.pieces));
    if (l.pieces.empty() && l.skeleton_transforms.empty())
        return std::nullopt;
    return l;
}

// ar (static libraries and Debian packages): 60-byte member headers after
// "!<arch>\n", each member padded to an even size. Static libraries separate
// object members >= 512 bytes for deduplication; Debian packages ("debian-binary"
// first) separate control/data tar archives >= 64 bytes for nested transforms.
std::optional<ContainerLayout> ar_layout(ByteSpan in) {
    const bool deb = in.size() >= 68 && std::memcmp(in.data() + 8, "debian-binary   ", 16) == 0;
    const std::uint64_t min_member = deb ? kMinPiece : std::uint64_t{512};
    ContainerLayout l;
    l.kind = deb ? "deb" : "ar";
    l.for_deduplication = !deb;
    std::uint64_t pos = 8;
    while (pos + 60 <= in.size()) {
        const ByteSpan h = in.subspan(static_cast<std::size_t>(pos), 60);
        if (h[58] != '`' || h[59] != '\n')
            break;
        std::uint64_t size = 0;
        std::size_t i = 48;
        while (i < 58 && h[i] == ' ')
            ++i;
        const std::size_t digits = i;
        for (; i < 58 && h[i] >= '0' && h[i] <= '9'; ++i)
            size = size * 10 + (h[i] - '0');
        bool ok = i > digits;
        for (; i < 58; ++i)
            ok = ok && h[i] == ' ';
        if (!ok)
            break;
        const std::uint64_t data = pos + 60;
        if (size > in.size() - data)
            break;
        const bool table = h[0] == '/' && !(h[1] >= '0' && h[1] <= '9');
        const bool import =
            size >= 6 && le16(in, data) == 0 && le16(in, data + 2) == 0xFFFF && le16(in, data + 4) < 2;
        if (!table && !import && size >= min_member)
            l.pieces.push_back({data, size});
        pos = data + size + (size & 1);
    }
    if (pos == 8)
        return std::nullopt;
    return l;
}

// SVR4 newc ("070701") and crc ("070702") CPIO archives (Linux initramfs and RPM payloads).
std::optional<std::uint32_t> cpio_hex8(ByteSpan s) {
    std::uint32_t v = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const std::uint8_t c = s[i];
        std::uint32_t d = 0;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            return std::nullopt;
        v = (v << 4) | d;
    }
    return v;
}

bool cpio_header_ok(ByteSpan h) {
    if (h.size() < 110)
        return false;
    if (std::memcmp(h.data(), "070701", 6) != 0 && std::memcmp(h.data(), "070702", 6) != 0)
        return false;
    for (std::size_t i = 6; i < 110; i += 8)
        if (!cpio_hex8(h.subspan(i, 8)))
            return false;
    return true;
}

std::optional<ContainerLayout> cpio_layout(ByteSpan in) {
    ContainerLayout l;
    l.kind = "CPIO";
    std::uint64_t pos = 0;
    std::size_t members = 0;
    while (pos + 110 <= in.size() && members < kMaxPieces) {
        const ByteSpan h = in.subspan(static_cast<std::size_t>(pos), 110);
        if (!cpio_header_ok(h))
            break;
        const auto mode_opt = cpio_hex8(h.subspan(14, 8));
        const auto filesize_opt = cpio_hex8(h.subspan(54, 8));
        const auto namesize_opt = cpio_hex8(h.subspan(94, 8));
        if (!mode_opt || !filesize_opt || !namesize_opt)
            break;
        const std::uint32_t mode = *mode_opt;
        const std::uint32_t filesize = *filesize_opt;
        const std::uint32_t namesize = *namesize_opt;
        if (namesize == 0 || namesize > 4096 || namesize > in.size() - pos - 110)
            break;
        if (in[static_cast<std::size_t>(pos + 110 + namesize - 1)] != 0)
            break;
        const std::uint64_t data = (pos + 110 + namesize + 3) & ~std::uint64_t{3};
        if (data > in.size())
            break;
        if (namesize == 11 && filesize == 0 && std::memcmp(in.data() + pos + 110, "TRAILER!!!\0", 11) == 0) {
            ++members;
            break;
        }
        if (filesize > in.size() - data)
            break;
        if ((mode & 0xF000u) == 0x8000u && filesize >= kMinPiece)
            l.pieces.push_back({data, filesize});
        ++members;
        const std::uint64_t next = (data + filesize + 3) & ~std::uint64_t{3};
        pos = next <= in.size() ? next : in.size();
    }
    if (members == 0)
        return std::nullopt;
    return l;
}

// ISO 9660 disc images: walks Primary (and optional Joliet Supplementary)
// Volume Descriptor directory trees iteratively with cycle and sector bounds.
std::optional<ContainerLayout> iso_layout(ByteSpan in) {
    if (in.size() < 0x8800 || in[0x8000] != 0x01 || std::memcmp(in.data() + 0x8001, "CD001\x01", 6) != 0)
        return std::nullopt;
    if (le16(in, 0x8000 + 128) != 2048 || be16(in, 0x8000 + 130) != 2048)
        return std::nullopt;

    struct DirExtent {
        std::uint32_t lba = 0;
        std::uint32_t len = 0;
    };
    std::vector<DirExtent> queue;
    std::set<std::uint32_t> visited;

    auto push_root = [&](std::uint64_t vd_off) {
        const std::uint64_t r = vd_off + 156;
        if (in[static_cast<std::size_t>(r)] < 34)
            return;
        const std::uint32_t lba = le32(in, r + 2), len = le32(in, r + 10);
        if (be32(in, r + 6) != lba || be32(in, r + 14) != len || len == 0)
            return;
        if (std::uint64_t{lba} * 2048 > in.size() || len > in.size() - std::uint64_t{lba} * 2048)
            return;
        if (visited.insert(lba).second)
            queue.push_back({lba, len});
    };

    push_root(0x8000);
    for (std::uint64_t vd = 0x8800; vd + 2048 <= in.size() && vd < 0x20000; vd += 2048) {
        if (std::memcmp(in.data() + vd + 1, "CD001", 5) != 0)
            break;
        if (in[static_cast<std::size_t>(vd)] == 0xFF)
            break;
        if (in[static_cast<std::size_t>(vd)] == 0x02 && le16(in, vd + 128) == 2048)
            push_root(vd);
    }
    if (queue.empty())
        return std::nullopt;

    ContainerLayout l;
    l.kind = "ISO";
    std::size_t scanned_sectors = 0;
    constexpr std::size_t kMaxDirSectors = 4096;
    for (std::size_t qi = 0; qi < queue.size() && scanned_sectors < kMaxDirSectors; ++qi) {
        const auto [dir_lba, dir_len] = queue[qi];
        const std::uint64_t base = std::uint64_t{dir_lba} * 2048;
        const std::uint64_t end = base + dir_len;
        if (end > in.size())
            continue;
        for (std::uint64_t sec = base; sec < end && scanned_sectors < kMaxDirSectors;
             sec += 2048, ++scanned_sectors) {
            const std::uint64_t sec_end = std::min<std::uint64_t>(sec + 2048, end);
            for (std::uint64_t p = sec; p < sec_end;) {
                const std::uint8_t rlen = in[static_cast<std::size_t>(p)];
                if (rlen == 0)
                    break; // padding to end of 2048-byte sector
                if (rlen < 34 || rlen > sec_end - p)
                    break;
                const std::uint32_t ext_lba = le32(in, p + 2), data_len = le32(in, p + 10);
                const std::uint8_t flags = in[static_cast<std::size_t>(p + 25)];
                const std::uint8_t unit_sz = in[static_cast<std::size_t>(p + 26)];
                const std::uint8_t gap_sz = in[static_cast<std::size_t>(p + 27)];
                const std::uint8_t name_len = in[static_cast<std::size_t>(p + 32)];
                p += rlen;
                if (name_len == 0 || 33u + name_len > rlen)
                    continue;
                if (be32(in, p - rlen + 6) != ext_lba || be32(in, p - rlen + 14) != data_len)
                    continue;
                if (unit_sz != 0 || gap_sz != 0)
                    continue; // skip interleaved extents
                const std::uint64_t ext_off = std::uint64_t{ext_lba} * 2048;
                if (ext_off > in.size() || data_len > in.size() - ext_off)
                    continue;
                if (flags & 0x02u) {
                    const std::uint8_t id0 = in[static_cast<std::size_t>(p - rlen + 33)];
                    if (name_len == 1 && (id0 == 0 || id0 == 1))
                        continue; // "." and ".."
                    if (data_len > 0 && visited.size() < kMaxDirSectors && visited.insert(ext_lba).second)
                        queue.push_back({ext_lba, data_len});
                } else if (data_len >= kMinPiece && ext_off >= 0x8800 && l.pieces.size() < kMaxPieces * 2) {
                    l.pieces.push_back({ext_off, data_len});
                }
            }
        }
    }
    l.pieces = sort_disjoint(std::move(l.pieces));
    if (l.pieces.empty() && l.skeleton_transforms.empty())
        return std::nullopt;
    return l;
}

// Quake / Half-Life PAK ("PACK"): 12-byte header + 64-byte directory entries.
std::optional<ContainerLayout> pak_layout(ByteSpan in) {
    if (in.size() < 12 + 64 || std::memcmp(in.data(), "PACK", 4) != 0)
        return std::nullopt;
    const std::uint64_t dir_off = le32(in, 4), dir_len = le32(in, 8);
    if (dir_off < 12 || dir_len < 64 || dir_len % 64 != 0 || dir_len / 64 > kMaxPieces)
        return std::nullopt;
    if (dir_off > in.size() || dir_len > in.size() - dir_off)
        return std::nullopt;
    const std::uint64_t count = dir_len / 64;
    ContainerLayout l;
    l.kind = "PAK";
    for (std::uint64_t i = 0; i < count; ++i) {
        const std::uint64_t e = dir_off + i * 64;
        const std::uint8_t c0 = in[static_cast<std::size_t>(e)];
        if (c0 < 0x20 || c0 >= 0x7F)
            return std::nullopt;
        if (std::memchr(in.data() + e, 0, 56) == nullptr)
            return std::nullopt;
        const std::uint64_t f_off = le32(in, e + 56), f_len = le32(in, e + 60);
        if (f_len == 0)
            continue;
        if (f_off < 12 || f_off > in.size() || f_len > in.size() - f_off)
            return std::nullopt;
        if (f_off < dir_off + dir_len && dir_off < f_off + f_len)
            return std::nullopt;
        if (f_len >= kMinPiece)
            l.pieces.push_back({f_off, f_len});
    }
    l.pieces = sort_disjoint(std::move(l.pieces));
    if (l.pieces.empty() && l.skeleton_transforms.empty())
        return std::nullopt;
    return l;
}

// Doom / id Tech 1 WAD ("IWAD" / "PWAD"): 12-byte header + 16-byte lump entries.
std::optional<ContainerLayout> wad_layout(ByteSpan in) {
    if (in.size() < 12 + 16)
        return std::nullopt;
    if (std::memcmp(in.data(), "IWAD", 4) != 0 && std::memcmp(in.data(), "PWAD", 4) != 0)
        return std::nullopt;
    const std::uint64_t numlumps = le32(in, 4), dir_off = le32(in, 8);
    if (numlumps == 0 || numlumps > kMaxPieces || dir_off < 12)
        return std::nullopt;
    const std::uint64_t dir_len = numlumps * 16;
    if (dir_off > in.size() || dir_len > in.size() - dir_off)
        return std::nullopt;
    ContainerLayout l;
    l.kind = "WAD";
    for (std::uint64_t i = 0; i < numlumps; ++i) {
        const std::uint64_t e = dir_off + i * 16;
        const std::uint64_t f_off = le32(in, e), f_len = le32(in, e + 4);
        const std::uint8_t n0 = in[static_cast<std::size_t>(e + 8)];
        if (f_len == 0)
            continue;
        if (n0 < 0x20 || n0 >= 0x7F)
            return std::nullopt;
        if (f_off < 12 || f_off > in.size() || f_len > in.size() - f_off)
            return std::nullopt;
        if (f_off < dir_off + dir_len && dir_off < f_off + f_len)
            return std::nullopt;
        if (f_len >= kMinPiece)
            l.pieces.push_back({f_off, f_len});
    }
    l.pieces = sort_disjoint(std::move(l.pieces));
    if (l.pieces.empty() && l.skeleton_transforms.empty())
        return std::nullopt;
    return l;
}

// Godot Engine resource pack ("GDPC", pack format v1, v2, and v3, unencrypted).
std::optional<ContainerLayout> pck_layout(ByteSpan in) {
    if (in.size() < 88 || std::memcmp(in.data(), "GDPC", 4) != 0)
        return std::nullopt;
    const std::uint32_t pack_ver = le32(in, 4);
    if (pack_ver != 1 && pack_ver != 2 && pack_ver != 3)
        return std::nullopt;
    std::uint64_t header_end = 0;
    std::uint64_t file_base = 0;
    std::uint64_t dir_start = 0;
    if (pack_ver == 1) {
        header_end = 84; // magic(4) + ver(4) + engine_ver(12) + reserved(64)
        dir_start = 84;
    } else if (pack_ver == 2) {
        if (in.size() < 100)
            return std::nullopt;
        const std::uint32_t pack_flags = le32(in, 20);
        if (pack_flags & 1u)
            return std::nullopt; // PACK_DIR_ENCRYPTED
        // Bit 1 (PACK_REL_FILEBASE) marks file_base relative to the PCK start (offset 0 here).
        file_base = le64(in, 24);
        header_end = 96; // magic(4) + ver(4) + engine_ver(12) + flags(4) + file_base(8) + reserved(64)
        dir_start = 96;
    } else {
        if (in.size() < 108)
            return std::nullopt;
        const std::uint32_t pack_flags = le32(in, 20);
        if (pack_flags & 1u)
            return std::nullopt; // PACK_DIR_ENCRYPTED
        file_base = le64(in, 24);
        header_end = 104; // v2 header + u64 dir_offset at byte 32
        dir_start = le64(in, 32);
        if (dir_start < header_end)
            return std::nullopt;
    }
    if (in.size() < 4 || dir_start > in.size() - 4)
        return std::nullopt;
    std::uint64_t pos = dir_start;
    const std::uint32_t count = le32(in, pos);
    pos += 4;
    if (count == 0 || count > kMaxPieces)
        return std::nullopt;
    ContainerLayout l;
    l.kind = "PCK";
    const std::uint64_t entry_tail = (pack_ver >= 2 ? 36u : 32u);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (pos > in.size() - 4)
            return std::nullopt;
        const std::uint32_t path_len = le32(in, pos);
        pos += 4;
        if (path_len == 0 || path_len > 4096 || path_len + entry_tail > in.size() - pos)
            return std::nullopt;
        pos += path_len;
        const std::uint64_t rel_ofs = le64(in, pos);
        const std::uint64_t f_len = le64(in, pos + 8);
        pos += 16 + 16; // ofs + size + md5
        std::uint32_t eflags = 0;
        if (pack_ver >= 2) {
            eflags = le32(in, pos);
            pos += 4;
        }
        if (eflags & 3u)
            continue; // encrypted file (bit 0) or removal marker (bit 1)
        const auto abs_ofs = checked_add(file_base, rel_ofs);
        if (!abs_ofs || *abs_ofs > in.size() || f_len > in.size() - *abs_ofs)
            return std::nullopt;
        if (f_len >= kMinPiece)
            l.pieces.push_back({*abs_ofs, f_len});
    }
    const std::uint64_t dir_end = pos;
    for (const auto& pc : l.pieces) {
        if (pc.offset < header_end)
            return std::nullopt;
        if (pc.offset < dir_end && dir_start < pc.offset + pc.length)
            return std::nullopt;
    }
    l.pieces = sort_disjoint(std::move(l.pieces));
    if (l.pieces.empty() && l.skeleton_transforms.empty())
        return std::nullopt;
    return l;
}

class ContainerSplit final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::container_split;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "container-split";
            m.display_name = "Container decomposition";
            m.family = "structural decomposition: skeleton plus separated pieces";
            m.license = "LicenseRef-Packer-First-Party";
            m.tier = Tier::core;
            m.speed_note = "one pass over the container in each direction";
            m.memory_note = "whole stream in memory: input, skeleton, and pieces";
            m.suitable_for =
                "TAR (including PAX/GNU), ZIP/ZIP64, CPIO, ISO 9660, ar/deb, Quake PAK, Doom WAD, "
                "Godot PCK, images and sound in PDF and OLE (.doc, .xls, .ppt) files, and nested streams";
            m.decoder_note = "interleaves the skeleton and the pieces; layout in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = true;
            m.max_input = kMaxInput;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() > kMaxInput)
            return std::optional<TransformOutput>{};
        const auto l = container_layout(input, &ctx);
        if (!l || l->pieces.empty())
            return std::optional<TransformOutput>{};
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (ctx.max_expansion && input.size() > ctx.max_expansion)
            return std::optional<TransformOutput>{};
        PACKER_TRY_ASSIGN(TransformOutput out, container_split_output(input, l->pieces));
        out.note = l->kind + ": " + out.note;
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "container-split: " + what);
        };
        Reader r(params, "container-split parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t n, r.varint_max(kMaxPieces, "piece count"));
        if (n == 0)
            return corrupt("no pieces");
        if (parts.size() != n + 1)
            return corrupt("part count differs from the piece count");
        std::uint64_t total = parts[0].size();
        for (std::size_t i = 1; i < parts.size(); ++i) {
            const auto t = checked_add(total, parts[i].size());
            if (!t)
                return corrupt("size overflow");
            total = *t;
        }
        if (total != expected_size)
            return corrupt("parts do not add up to the recorded size");
        const ByteSpan skeleton = parts[0];
        Bytes out;
        out.reserve(static_cast<std::size_t>(expected_size));
        std::uint64_t sp = 0;
        for (std::uint64_t i = 1; i <= n; ++i) {
            if ((i & 1023) == 0 && ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            if (gap > skeleton.size() - sp)
                return corrupt("gap beyond the skeleton");
            out.insert(out.end(), skeleton.begin() + static_cast<std::ptrdiff_t>(sp),
                       skeleton.begin() + static_cast<std::ptrdiff_t>(sp + gap));
            sp += gap;
            const ByteSpan piece = parts[static_cast<std::size_t>(i)];
            out.insert(out.end(), piece.begin(), piece.end());
        }
        PACKER_TRY_STATUS(r.expect_end());
        out.insert(out.end(), skeleton.begin() + static_cast<std::ptrdiff_t>(sp), skeleton.end());
        return out;
    }
};

// RPM v3/v4 package: 96-byte lead (0xEDABEEDB), 8-byte-aligned signature
// header section, main header section, then the compressed payload (gzip, xz,
// zstd, bzip2, or lzma wrapping a cpio archive).
std::optional<std::uint64_t> rpm_header_end(ByteSpan in, std::uint64_t pos, bool pad_to_8) {
    if (pos > in.size() || in.size() - pos < 16)
        return std::nullopt;
    if (in[static_cast<std::size_t>(pos)] != 0x8Eu || in[static_cast<std::size_t>(pos + 1)] != 0xADu ||
        in[static_cast<std::size_t>(pos + 2)] != 0xE8u || in[static_cast<std::size_t>(pos + 3)] != 0x01u)
        return std::nullopt;
    if (le32(in, pos + 4) != 0)
        return std::nullopt;
    const std::uint64_t nindex = be32(in, pos + 8);
    const std::uint64_t hsize = be32(in, pos + 12);
    if (nindex > 1000000)
        return std::nullopt;
    const std::uint64_t raw_size = 16 + nindex * 16 + hsize;
    const std::uint64_t padded = pad_to_8 ? ((raw_size + 7u) & ~std::uint64_t{7}) : raw_size;
    if (padded < raw_size || padded > in.size() - pos)
        return std::nullopt;
    return pos + padded;
}

std::optional<ContainerLayout> rpm_layout(ByteSpan in) {
    if (in.size() < 96 + 32)
        return std::nullopt;
    if (in[0] != 0xEDu || in[1] != 0xABu || in[2] != 0xEEu || in[3] != 0xDBu)
        return std::nullopt;
    if (in[4] != 3 && in[4] != 4)
        return std::nullopt;
    const auto main_off = rpm_header_end(in, 96, true);
    if (!main_off)
        return std::nullopt;
    const auto payload_off = rpm_header_end(in, *main_off, false);
    if (!payload_off)
        return std::nullopt;
    const std::uint64_t payload_len = in.size() - *payload_off;
    ContainerLayout l;
    l.kind = "RPM";
    if (payload_len >= kMinPiece)
        l.pieces.push_back({*payload_off, payload_len});
    return l;
}

bool media_budget_expired(const TransformContext* ctx) noexcept {
    if (!ctx)
        return false;
    if (ctx->stop.stop_requested())
        return true;
    return ctx->deadline && std::chrono::steady_clock::now() >= *ctx->deadline;
}

// Walks JPEG marker segments from SOI (FF D8) at `start` to EOI (FF D9),
// skipping APP/COM payloads (including nested EXIF thumbnails) by length.
// Returns whether that is a complete JPEG; `p` is where the reading ended.
bool parse_jpeg_at(ByteSpan in, std::size_t start, std::size_t& p) noexcept {
    p = start;
    if (start + 4 > in.size() || in[start] != 0xFFu || in[start + 1] != 0xD8u || in[start + 2] != 0xFFu)
        return false;
    const std::uint8_t m0 = in[start + 3];
    if (!((m0 >= 0xE0u && m0 <= 0xEFu) || m0 == 0xDBu || (m0 >= 0xC0u && m0 <= 0xC4u) || m0 == 0xDDu ||
          m0 == 0xFEu))
        return false;
    p = start + 2;
    bool saw_sof = false;
    bool saw_sos = false;
    for (std::size_t markers = 0; markers < kMaxJpegMarkers && p + 1 < in.size(); ++markers) {
        if (in[p] != 0xFFu)
            return false;
        while (p < in.size() && in[p] == 0xFFu)
            ++p;
        if (p >= in.size())
            return false;
        const std::uint8_t m = in[p++];
        if (m == 0xD9u) // EOI
            return saw_sof && saw_sos;
        if (m == 0x00u || m == 0xD8u)
            return false;
        if (m == 0x01u || (m >= 0xD0u && m <= 0xD7u))
            continue; // standalone marker (TEM, RST0..RST7)
        if (p + 2 > in.size())
            return false;
        const std::size_t seg_len = be16(in, p);
        if (seg_len < 2 || seg_len > in.size() - p)
            return false;
        if ((m >= 0xC0u && m <= 0xC3u) || (m >= 0xC5u && m <= 0xC7u) || (m >= 0xC9u && m <= 0xCBu) ||
            (m >= 0xCDu && m <= 0xCFu))
            saw_sof = true;
        p += seg_len;
        if (m == 0xDAu) { // SOS: scan entropy-coded data to next non-stuffed/non-RST marker
            saw_sos = true;
            while (p < in.size()) {
                const auto* hit =
                    static_cast<const std::uint8_t*>(std::memchr(in.data() + p, 0xFF, in.size() - p));
                if (!hit) {
                    p = in.size();
                    return false;
                }
                const std::size_t ff = static_cast<std::size_t>(hit - in.data());
                if (ff + 1 >= in.size())
                    return false;
                const std::uint8_t next = in[ff + 1];
                if (next == 0x00u || (next >= 0xD0u && next <= 0xD7u)) {
                    p = ff + 2;
                    continue;
                }
                if (next == 0xFFu) {
                    p = ff + 1;
                    continue;
                }
                p = ff;
                break;
            }
        }
    }
    return false;
}

bool is_png_type_byte(std::uint8_t b) noexcept {
    return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z');
}

// Walks PNG chunks from signature through IEND. Returns total byte length or 0.
std::size_t parse_png_at(ByteSpan in, std::size_t start) noexcept {
    static constexpr std::uint8_t kSig[8] = {0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n'};
    if (start + 33 > in.size() || std::memcmp(in.data() + start, kSig, 8) != 0)
        return 0;
    std::size_t p = start + 8;
    bool first = true;
    for (std::size_t chunks = 0; chunks < kMaxPngChunks && p + 12 <= in.size(); ++chunks) {
        const std::uint32_t clen = be32(in, p);
        if (clen > 0x7FFFFFFFu || static_cast<std::size_t>(clen) + 12u > in.size() - p)
            return 0;
        const std::uint8_t* ty = in.data() + p + 4;
        if (!is_png_type_byte(ty[0]) || !is_png_type_byte(ty[1]) || !is_png_type_byte(ty[2]) ||
            !is_png_type_byte(ty[3]))
            return 0;
        if (first) {
            if (clen != 13 || std::memcmp(ty, "IHDR", 4) != 0)
                return 0;
            first = false;
        }
        p += 12u + static_cast<std::size_t>(clen);
        if (std::memcmp(ty, "IEND", 4) == 0)
            return clen == 0 ? (p - start) : 0;
    }
    return 0;
}

// Validates a RIFF/WAVE container with fmt (PCM/float/extensible) and data chunks.
std::size_t parse_wav_at(ByteSpan in, std::size_t start) noexcept {
    if (start + 44 > in.size() || std::memcmp(in.data() + start, "RIFF", 4) != 0 ||
        std::memcmp(in.data() + start + 8, "WAVE", 4) != 0)
        return 0;
    const std::uint64_t riff_sz = le32(in, start + 4);
    if (riff_sz < 36 || riff_sz > in.size() - start - 8)
        return 0;
    const std::size_t total = static_cast<std::size_t>(riff_sz + 8);
    bool has_fmt = false;
    bool has_data = false;
    std::size_t p = start + 12;
    for (std::size_t chunks = 0; chunks < 4096 && p + 8 <= start + total; ++chunks) {
        const std::uint32_t csz = le32(in, p + 4);
        const std::uint64_t step = 8u + std::uint64_t{csz} + (csz & 1u);
        if (std::uint64_t{csz} > start + total - p - 8)
            return 0;
        if (std::memcmp(in.data() + p, "fmt ", 4) == 0 && csz >= 16) {
            const std::uint32_t tag = le16(in, p + 8);
            if (tag == 1 || tag == 3 || tag == 0xFFFEu)
                has_fmt = true;
        } else if (std::memcmp(in.data() + p, "data", 4) == 0 && csz >= 256) {
            has_data = true;
        }
        if (step > start + total - p)
            break;
        p += static_cast<std::size_t>(step);
    }
    return (has_fmt && has_data) ? total : 0;
}

void scan_embedded_media(ByteSpan in, const TransformContext* ctx, std::vector<Piece>& out) {
    const std::size_t limit = std::min(in.size(), kMaxMediaScanBytes);
    std::size_t probes = 0;
    // A damaged picture is read up to its fault and then once more by the scan.
    // Many of them, one behind the other, must not make the scan quadratic.
    std::size_t failed_reads_left = in.size();
    for (std::size_t pos = 0; pos + 8 < limit && out.size() < 4096 && probes < kMaxMediaProbes;) {
        if ((pos & 0x3FFFFu) == 0 && media_budget_expired(ctx))
            break;
        const std::uint8_t b = in[pos];
        if (b == 0xFFu && pos + kMinEmbeddedJpeg <= in.size() && in[pos + 1] == 0xD8u &&
            in[pos + 2] == 0xFFu) {
            ++probes;
            std::size_t end = 0;
            if (parse_jpeg_at(in, pos, end)) {
                if (end - pos >= kMinEmbeddedJpeg) {
                    out.push_back({pos, end - pos});
                    pos = end;
                    continue;
                }
            } else if (end - pos > failed_reads_left) {
                break;
            } else {
                failed_reads_left -= end - pos;
            }
        } else if (b == 0x89u && pos + kMinEmbeddedPng <= in.size() && in[pos + 1] == 'P' &&
                   in[pos + 2] == 'N' && in[pos + 3] == 'G') {
            ++probes;
            const std::size_t len = parse_png_at(in, pos);
            if (len >= kMinEmbeddedPng) {
                out.push_back({pos, len});
                pos += len;
                continue;
            }
        } else if (b == 'R' && pos + kMinEmbeddedWav <= in.size() && in[pos + 1] == 'I' &&
                   in[pos + 2] == 'F' && in[pos + 3] == 'F' && in[pos + 8] == 'W' && in[pos + 9] == 'A' &&
                   in[pos + 10] == 'V' && in[pos + 11] == 'E') {
            ++probes;
            const std::size_t len = parse_wav_at(in, pos);
            if (len >= kMinEmbeddedWav) {
                out.push_back({pos, len});
                pos += len;
                continue;
            }
        }
        ++pos;
    }
}

std::optional<ContainerLayout> pdf_layout(ByteSpan in, const TransformContext* ctx) {
    if (in.size() < 64 || std::memcmp(in.data(), "%PDF-", 5) != 0)
        return std::nullopt;
    ContainerLayout l;
    l.kind = "PDF";
    scan_embedded_media(in, ctx, l.pieces);
    l.skeleton_transforms = {"deflate-rebuild"};
    l.pieces = sort_disjoint(std::move(l.pieces));
    if (l.pieces.empty())
        return std::nullopt;
    return l;
}

// OLE Compound File Binary (CFB v3/v4): extracts embedded JPEG/PNG/WAVE spans
// plus contiguous FAT stream runs that start with zlib/gzip/ZIP signatures.
std::optional<ContainerLayout> ole_layout(ByteSpan in, const TransformContext* ctx) {
    static constexpr std::uint8_t kOle[8] = {0xD0u, 0xCFu, 0x11u, 0xE0u, 0xA1u, 0xB1u, 0x1Au, 0xE1u};
    if (in.size() < 512 || std::memcmp(in.data(), kOle, 8) != 0)
        return std::nullopt;
    const std::uint32_t major = le16(in, 26);
    const std::uint32_t bom = le16(in, 28);
    const std::uint32_t shift = le16(in, 30);
    if (bom != 0xFFFEu || !((major == 3 && shift == 9) || (major == 4 && shift == 12)))
        return std::nullopt;
    const std::uint64_t sec_sz = std::uint64_t{1} << shift;
    if (in.size() < sec_sz)
        return std::nullopt;
    const std::uint64_t total_secs = (in.size() - sec_sz) / sec_sz;
    if (total_secs == 0 || total_secs > (1ull << 24))
        return std::nullopt;
    const std::uint32_t num_fat = le32(in, 44);
    const std::uint32_t first_dir = le32(in, 48);
    const std::uint32_t mini_cutoff = le32(in, 56);
    const std::uint32_t first_difat = le32(in, 68);
    const std::uint32_t num_difat = le32(in, 72);
    if (num_fat == 0 || num_fat > total_secs || num_fat > 131072u || num_difat > 4096u)
        return std::nullopt;
    constexpr std::uint32_t kEndOfChain = 0xFFFFFFFEu;
    constexpr std::uint32_t kFreeSec = 0xFFFFFFFFu;
    constexpr std::uint32_t kMaxRegSec = 0xFFFFFFFAu;
    constexpr std::size_t kMaxStreamRuns = 4096;
    auto sec_off = [&](std::uint32_t sid) noexcept { return (std::uint64_t{sid} + 1u) * sec_sz; };

    std::vector<std::uint32_t> fat_secs;
    fat_secs.reserve(num_fat);
    for (std::size_t i = 0; i < 109 && fat_secs.size() < num_fat; ++i) {
        const std::uint32_t s = le32(in, 76 + i * 4);
        if (s == kFreeSec)
            break;
        if (s < total_secs)
            fat_secs.push_back(s);
    }
    std::uint32_t cur_df = first_difat;
    std::unordered_set<std::uint32_t> seen_df;
    const std::uint64_t entries_per_sec = sec_sz / 4;
    for (std::uint32_t d = 0; d < num_difat && cur_df <= kMaxRegSec && cur_df < total_secs &&
                              fat_secs.size() < num_fat && seen_df.insert(cur_df).second;
         ++d) {
        const std::uint64_t base = sec_off(cur_df);
        for (std::uint64_t j = 0; j + 1 < entries_per_sec && fat_secs.size() < num_fat; ++j) {
            const std::uint32_t s = le32(in, base + j * 4);
            if (s == kFreeSec)
                break;
            if (s < total_secs)
                fat_secs.push_back(s);
        }
        cur_df = le32(in, base + (entries_per_sec - 1) * 4);
    }
    std::vector<std::uint32_t> fat;
    fat.reserve(std::min<std::uint64_t>(fat_secs.size() * entries_per_sec, total_secs));
    for (const std::uint32_t fs : fat_secs) {
        if (fat.size() >= total_secs)
            break;
        const std::uint64_t base = sec_off(fs);
        for (std::uint64_t j = 0; j < entries_per_sec && fat.size() < total_secs; ++j)
            fat.push_back(le32(in, base + j * 4));
    }

    ContainerLayout l;
    l.kind = "OLE";
    l.skeleton_transforms = {"deflate-rebuild"};
    // Collect embedded media first so contiguous media spans inside wrapper streams take priority.
    scan_embedded_media(in, ctx, l.pieces);

    auto starts_transformable = [](ByteSpan s) noexcept {
        if (s.size() < 64)
            return false;
        if (s[0] == 0x1Fu && s[1] == 0x8Bu && s[2] == 0x08u)
            return true;
        if (s[0] == 'P' && s[1] == 'K' && s[2] == 0x03u && s[3] == 0x04u)
            return true;
        if ((s[0] & 0x0Fu) == 8u && (s[0] >> 4) <= 7u && (((std::uint32_t{s[0]} << 8) | s[1]) % 31u) == 0u)
            return true;
        return false;
    };

    std::uint32_t ds = first_dir;
    std::unordered_set<std::uint32_t> seen_dir;
    const std::uint64_t dirs_per_sec = sec_sz / 128;
    std::vector<Piece> stream_pieces;
    auto add_run = [&](std::uint32_t first, std::uint64_t len) {
        const std::uint64_t off = sec_off(first);
        if (len >= 512 && stream_pieces.size() < kMaxStreamRuns &&
            starts_transformable(in.subspan(static_cast<std::size_t>(off), static_cast<std::size_t>(len))))
            stream_pieces.push_back({off, len});
    };
    // No two streams share a sector, so each is followed once at most.
    std::vector<bool> used(static_cast<std::size_t>(total_secs));
    for (std::size_t step = 0; step < 4096 && ds != kEndOfChain && ds <= kMaxRegSec && ds < total_secs &&
                               seen_dir.insert(ds).second;
         ++step) {
        const std::uint64_t dbase = sec_off(ds);
        for (std::uint64_t k = 0; k < dirs_per_sec && stream_pieces.size() < kMaxStreamRuns; ++k) {
            const std::uint64_t eoff = dbase + k * 128;
            if (in[static_cast<std::size_t>(eoff + 66)] != 2u) // stream object
                continue;
            const std::uint32_t start_sec = le32(in, eoff + 116);
            const std::uint64_t sz = (major == 3) ? le32(in, eoff + 120) : le64(in, eoff + 120);
            if (sz < std::max<std::uint64_t>(mini_cutoff, 512u) || sz > in.size() || start_sec >= total_secs)
                continue;
            // Follow FAT chain and emit contiguous sector runs when transformable.
            std::uint32_t cur = start_sec;
            std::uint64_t rem = sz;
            std::uint32_t run_start = cur;
            std::uint64_t run_len = 0;
            while (rem > 0 && cur < total_secs && !used[cur] && stream_pieces.size() < kMaxStreamRuns) {
                used[cur] = true;
                const std::uint64_t take = std::min(rem, sec_sz);
                if (run_len == 0) {
                    run_start = cur;
                    run_len = take;
                } else if (cur == run_start + run_len / sec_sz) {
                    run_len += take;
                } else {
                    add_run(run_start, run_len);
                    run_start = cur;
                    run_len = take;
                }
                rem -= take;
                if (cur >= fat.size())
                    break;
                cur = fat[cur];
            }
            add_run(run_start, run_len);
        }
        if (ds >= fat.size())
            break;
        ds = fat[ds];
    }
    // Add the stream runs that do not touch embedded media. The scan found the media in ascending
    // order and without overlaps, so the first one that ends behind a run's start decides.
    const std::size_t media = l.pieces.size();
    for (const auto& sp : stream_pieces) {
        const auto end = l.pieces.begin() + static_cast<std::ptrdiff_t>(media);
        const auto mp = std::partition_point(
            l.pieces.begin(), end, [&](const Piece& m) { return m.offset + m.length <= sp.offset; });
        if (mp == end || mp->offset >= sp.offset + sp.length)
            l.pieces.push_back(sp);
    }
    l.pieces = sort_disjoint(std::move(l.pieces));
    if (l.pieces.empty())
        return std::nullopt;
    return l;
}

} // namespace

std::optional<ContainerLayout> container_layout(ByteSpan input, const TransformContext* ctx) {
    if (input.size() >= 4 && le32(input, 0) == 0x04034B50)
        return zip_layout(input);
    if (input.size() >= 8 && std::memcmp(input.data(), "!<arch>\n", 8) == 0)
        return ar_layout(input);
    if (input.size() >= 128 && input[0] == 0xEDu && input[1] == 0xABu && input[2] == 0xEEu &&
        input[3] == 0xDBu) {
        if (auto r = rpm_layout(input))
            return r;
    }
    if (input.size() >= 110 && cpio_header_ok(input.first(110)))
        return cpio_layout(input);
    if (input.size() >= 0x8800 && input[0x8000] == 0x01 &&
        std::memcmp(input.data() + 0x8001, "CD001\x01", 6) == 0)
        return iso_layout(input);
    if (input.size() >= 76 && std::memcmp(input.data(), "PACK", 4) == 0) {
        if (auto p = pak_layout(input))
            return p;
    }
    if (input.size() >= 28 &&
        (std::memcmp(input.data(), "IWAD", 4) == 0 || std::memcmp(input.data(), "PWAD", 4) == 0)) {
        if (auto w = wad_layout(input))
            return w;
    }
    if (input.size() >= 88 && std::memcmp(input.data(), "GDPC", 4) == 0) {
        if (auto g = pck_layout(input))
            return g;
    }
    if (input.size() >= 512 && tar_header_ok(input.first(512)))
        return tar_layout(input);
    if (input.size() >= 64 && std::memcmp(input.data(), "%PDF-", 5) == 0)
        return pdf_layout(input, ctx);
    if (input.size() >= 512 && input[0] == 0xD0u && input[1] == 0xCFu && input[2] == 0x11u &&
        input[3] == 0xE0u && input[4] == 0xA1u && input[5] == 0xB1u && input[6] == 0x1Au && input[7] == 0xE1u)
        return ole_layout(input, ctx);
    return zip_layout(input); // ZIP after a prefix (self-extracting archives)
}

Result<TransformOutput> container_split_output(ByteSpan input, std::span<const Piece> pieces) {
    if (pieces.empty())
        return make_error(ErrorCode::invalid_argument, "container-split: no pieces");
    Bytes skeleton;
    std::vector<Bytes> separated_parts;
    std::uint64_t at = 0, separated = 0;
    Writer gaps;
    for (const auto& p : pieces) {
        if (p.offset < at || p.length > input.size() || p.offset > input.size() - p.length)
            return make_error(ErrorCode::invalid_argument,
                              "container-split: pieces overlap or exceed the input");
        // The parameters stay within the format's 64 KiB; later pieces stay in
        // the skeleton.
        if (separated_parts.size() == kMaxPieces || gaps.size() + 20 > (64u << 10))
            break;
        gaps.varint(p.offset - at);
        skeleton.insert(skeleton.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                        input.begin() + static_cast<std::ptrdiff_t>(p.offset));
        separated_parts.emplace_back(input.begin() + static_cast<std::ptrdiff_t>(p.offset),
                                     input.begin() + static_cast<std::ptrdiff_t>(p.offset + p.length));
        at = p.offset + p.length;
        separated += p.length;
    }
    skeleton.insert(skeleton.end(), input.begin() + static_cast<std::ptrdiff_t>(at), input.end());
    const std::size_t n = separated_parts.size();
    Writer w;
    w.varint(n);
    Bytes params = w.take();
    const Bytes g = gaps.take();
    params.insert(params.end(), g.begin(), g.end());
    TransformOutput out;
    out.params = std::move(params);
    out.note = std::format("{} piece{} separated ({} bytes), skeleton {} bytes", n, n == 1 ? "" : "s",
                           separated, skeleton.size());
    out.parts.reserve(n + 1);
    out.parts.push_back(std::move(skeleton));
    for (auto& p : separated_parts)
        out.parts.push_back(std::move(p));
    return out;
}

const StreamTransform& container_split() {
    static const ContainerSplit t;
    return t;
}

} // namespace packer::transforms
