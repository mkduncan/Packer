// LZMA1 stream reconstruction (.lz lzip, .lzma LZMA_Alone, and ZIP method 14)
// on the pinned liblzma 5.8.4. Finds CRC32-verified lzip v1 members and ZIP
// method-14 entries anywhere in a file, or a standalone .lzma stream at offset
// 0, and keeps each stream that liblzma 5.8.4 reproduces byte for byte at its
// header's exact lc/lp/pb and dictionary size across presets 0..9 (normal and
// extreme). Method version 1 is bound to liblzma 5.8.4.
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <format>
#include <lzma.h>
#include <optional>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 18;
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxParams = 65536;
constexpr std::size_t kChunk = 65536;
constexpr std::size_t kFeed = 1u << 30;
constexpr std::uint64_t kMaxDecoderMem = 256ull << 20;
constexpr std::uint64_t kMaxEncoderMem = 768ull << 20;

bool is_standard_lzma_dict(std::uint32_t d) {
    if (d < LZMA_DICT_SIZE_MIN)
        return false;
    if ((d & (d - 1u)) == 0)
        return true;
    // 3 * 2^(k - 1) dictionary steps used by lzip / 7-Zip / LZMA SDK.
    const std::uint32_t third = d / 3u;
    return third * 3u == d && (third & (third - 1u)) == 0;
}

// Flavor codes stored per stream:
//   0x00 = lzip v1 member ("LZIP\x01" + ds_byte + LZMA1 w/ EOPM + CRC32 + usize + msize)
//   0x01 = .lzma (LZMA_Alone) with unknown size (0xFF x 8) + EOPM
//   0x02 = .lzma (LZMA_Alone) with explicit 64-bit size, no EOPM
//   0x82 = .lzma (LZMA_Alone) with explicit 64-bit size + EOPM
//   0x03 = ZIP method 14 payload ([ver_maj, ver_min, 5, 0] + props5 + LZMA1EXT without EOPM)
//   0x83 = ZIP method 14 payload ([ver_maj, ver_min, 5, 0] + props5 + LZMA1EXT with EOPM)

std::uint16_t le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(std::uint16_t{p[0]} | (std::uint16_t{p[1]} << 8));
}

std::uint32_t le32(const std::uint8_t* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
           (std::uint32_t{p[3]} << 24);
}

std::uint64_t le64(const std::uint8_t* p) {
    return std::uint64_t{le32(p)} | (std::uint64_t{le32(p + 4)} << 32);
}

void put_le32(std::uint8_t* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

void put_le64(std::uint8_t* p, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

bool valid_preset_code(std::uint8_t code) {
    return (code & 0x7Fu) <= 9;
}

std::uint32_t to_lzma_preset(std::uint8_t code) {
    return static_cast<std::uint32_t>(code & 0x7Fu) | ((code & 0x80u) ? LZMA_PRESET_EXTREME : 0u);
}

bool decode_props_byte(std::uint8_t props, std::uint32_t& lc, std::uint32_t& lp, std::uint32_t& pb) {
    if (props >= 9 * 5 * 5)
        return false;
    pb = props / 45u;
    const std::uint32_t rem = props % 45u;
    lp = rem / 9u;
    lc = rem % 9u;
    return lc + lp <= LZMA_LCLP_MAX && pb <= LZMA_PB_MAX;
}

bool decode_lzip_ds(std::uint8_t ds, std::uint32_t& dict_size) {
    const std::uint32_t bits = ds & 0x1Fu;
    const std::uint32_t frac = (ds >> 5) & 7u;
    if (bits < 12 || bits > 28)
        return false;
    if (bits == 12 && frac != 0)
        return false;
    const std::uint32_t base = std::uint32_t{1} << bits;
    const std::uint64_t sub = static_cast<std::uint64_t>(base >> 4) * frac;
    const std::uint64_t d = base - sub;
    if (d < LZMA_DICT_SIZE_MIN || d > kMaxDecoderMem)
        return false;
    dict_size = static_cast<std::uint32_t>(d);
    return true;
}

std::optional<std::uint8_t> encode_lzip_ds(std::uint32_t dict_size) {
    for (unsigned ds = 12; ds < 256; ++ds) {
        std::uint32_t d = 0;
        if (decode_lzip_ds(static_cast<std::uint8_t>(ds), d) && d == dict_size)
            return static_cast<std::uint8_t>(ds);
    }
    return std::nullopt;
}

struct LzmaStreamParams {
    std::uint8_t flavor = 0;
    std::uint8_t preset_code = 6;
    std::uint8_t ds_byte = 23;      // flavor 0
    std::uint8_t props_byte = 0x5D; // flavors 1, 2, 3
    std::uint8_t ver_major = 9;     // flavor 3
    std::uint8_t ver_minor = 20;    // flavor 3
    std::uint32_t dict_size = 1u << 23;
};

bool valid_stream_params(const LzmaStreamParams& p) {
    if (!valid_preset_code(p.preset_code))
        return false;
    if (p.flavor == 0x00) {
        std::uint32_t d = 0;
        return decode_lzip_ds(p.ds_byte, d);
    }
    const std::uint8_t base_f = static_cast<std::uint8_t>(p.flavor & 0x7Fu);
    if (base_f != 1 && base_f != 2 && base_f != 3)
        return false;
    if (base_f == 1 && (p.flavor & 0x80u) != 0)
        return false;
    std::uint32_t lc = 0, lp = 0, pb = 0;
    if (!decode_props_byte(p.props_byte, lc, lp, pb))
        return false;
    return p.dict_size >= LZMA_DICT_SIZE_MIN && p.dict_size <= kMaxDecoderMem;
}

std::uint64_t lzma_dict_budget(std::uint64_t total_data) {
    const std::uint64_t scaled = total_data <= (~0ull / 16) ? total_data * 16 : ~0ull;
    return std::max<std::uint64_t>(512ull << 20, scaled);
}

std::uint64_t lzma_encoder_mem(const LzmaStreamParams& p) {
    if (!valid_stream_params(p))
        return UINT64_MAX;
    lzma_options_lzma opt;
    std::memset(&opt, 0, sizeof(opt));
    if (lzma_lzma_preset(&opt, to_lzma_preset(p.preset_code)))
        return UINT64_MAX;
    if (p.flavor == 0x00) {
        std::uint32_t d = 0;
        if (!decode_lzip_ds(p.ds_byte, d))
            return UINT64_MAX;
        opt.dict_size = d;
        opt.lc = 3;
        opt.lp = 0;
        opt.pb = 2;
        const lzma_filter filters[] = {{LZMA_FILTER_LZMA1, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
        return lzma_raw_encoder_memusage(filters);
    }
    std::uint32_t lc = 0, lp = 0, pb = 0;
    if (!decode_props_byte(p.props_byte, lc, lp, pb))
        return UINT64_MAX;
    opt.lc = lc;
    opt.lp = lp;
    opt.pb = pb;
    opt.dict_size = p.dict_size;
    const std::uint8_t base_f = static_cast<std::uint8_t>(p.flavor & 0x7Fu);
    opt.ext_flags = (base_f == 1 || (p.flavor & 0x80u) != 0) ? LZMA_LZMA1EXT_ALLOW_EOPM : 0;
    const lzma_filter filters[] = {{LZMA_FILTER_LZMA1EXT, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
    return lzma_raw_encoder_memusage(filters);
}

template <typename Sink>
bool run_lzma_stream(ByteSpan data, const LzmaStreamParams& p, Sink&& sink) {
    if (!valid_stream_params(p))
        return false;
    lzma_options_lzma opt;
    std::memset(&opt, 0, sizeof(opt));
    if (lzma_lzma_preset(&opt, to_lzma_preset(p.preset_code)))
        return false;

    if (p.flavor == 0x00) {
        std::uint32_t d = 0;
        if (!decode_lzip_ds(p.ds_byte, d))
            return false;
        opt.dict_size = d;
        opt.lc = 3;
        opt.lp = 0;
        opt.pb = 2;
        const std::uint8_t hdr[6] = {'L', 'Z', 'I', 'P', 0x01, p.ds_byte};
        const lzma_filter filters[] = {{LZMA_FILTER_LZMA1, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
        const std::uint64_t mem = lzma_raw_encoder_memusage(filters);
        if (mem == UINT64_MAX || mem > kMaxEncoderMem)
            return false;
        if (!sink(ByteSpan(hdr, 6)))
            return false;
        lzma_stream s = LZMA_STREAM_INIT;
        if (lzma_raw_encoder(&s, filters) != LZMA_OK)
            return false;
        std::array<std::uint8_t, kChunk> buf{};
        std::size_t fed = 0;
        std::uint64_t comp_written = 0;
        bool ok = false;
        for (;;) {
            if (s.avail_in == 0 && fed < data.size()) {
                const std::size_t n = std::min(data.size() - fed, kFeed);
                s.next_in = data.data() + fed;
                s.avail_in = n;
                fed += n;
            }
            s.next_out = buf.data();
            s.avail_out = buf.size();
            const lzma_ret ret = lzma_code(&s, fed == data.size() ? LZMA_FINISH : LZMA_RUN);
            const std::size_t got = buf.size() - s.avail_out;
            if (ret != LZMA_OK && ret != LZMA_STREAM_END)
                break;
            if (got) {
                if (!sink(ByteSpan(buf.data(), got)))
                    break;
                comp_written += got;
            }
            if (ret == LZMA_STREAM_END) {
                ok = true;
                break;
            }
        }
        lzma_end(&s);
        if (!ok)
            return false;
        std::uint32_t crc = 0;
        for (std::size_t off = 0; off < data.size();) {
            const std::size_t n = std::min(data.size() - off, kFeed);
            crc = lzma_crc32(data.data() + off, n, crc);
            off += n;
        }
        std::uint8_t tail[20];
        put_le32(tail, crc);
        put_le64(tail + 4, data.size());
        put_le64(tail + 12, 6ull + comp_written + 20ull);
        return sink(ByteSpan(tail, 20));
    }

    std::uint32_t lc = 0, lp = 0, pb = 0;
    if (!decode_props_byte(p.props_byte, lc, lp, pb))
        return false;
    opt.lc = lc;
    opt.lp = lp;
    opt.pb = pb;
    opt.dict_size = p.dict_size;

    const std::uint8_t base_f = static_cast<std::uint8_t>(p.flavor & 0x7Fu);
    const bool has_eopm = base_f == 1 || (p.flavor & 0x80u) != 0;
    opt.ext_flags = has_eopm ? LZMA_LZMA1EXT_ALLOW_EOPM : 0;

    const lzma_filter filters[] = {{LZMA_FILTER_LZMA1EXT, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
    const std::uint64_t mem = lzma_raw_encoder_memusage(filters);
    if (mem == UINT64_MAX || mem > kMaxEncoderMem)
        return false;

    if (base_f == 1 || base_f == 2) {
        std::uint8_t hdr[13];
        hdr[0] = p.props_byte;
        put_le32(hdr + 1, p.dict_size);
        put_le64(hdr + 5, base_f == 1 ? ~0ull : static_cast<std::uint64_t>(data.size()));
        if (!sink(ByteSpan(hdr, 13)))
            return false;
    } else {
        std::uint8_t hdr[9];
        hdr[0] = p.ver_major;
        hdr[1] = p.ver_minor;
        hdr[2] = 5;
        hdr[3] = 0;
        hdr[4] = p.props_byte;
        put_le32(hdr + 5, p.dict_size);
        if (!sink(ByteSpan(hdr, 9)))
            return false;
    }

    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_raw_encoder(&s, filters) != LZMA_OK)
        return false;
    std::array<std::uint8_t, kChunk> buf{};
    std::size_t fed = 0;
    bool ok = false;
    for (;;) {
        if (s.avail_in == 0 && fed < data.size()) {
            const std::size_t n = std::min(data.size() - fed, kFeed);
            s.next_in = data.data() + fed;
            s.avail_in = n;
            fed += n;
        }
        s.next_out = buf.data();
        s.avail_out = buf.size();
        const lzma_ret ret = lzma_code(&s, fed == data.size() ? LZMA_FINISH : LZMA_RUN);
        const std::size_t got = buf.size() - s.avail_out;
        if (ret != LZMA_OK && ret != LZMA_STREAM_END)
            break;
        if (got && !sink(ByteSpan(buf.data(), got)))
            break;
        if (ret == LZMA_STREAM_END) {
            ok = true;
            break;
        }
    }
    lzma_end(&s);
    return ok;
}

bool reproduces(ByteSpan data, ByteSpan body, const LzmaStreamParams& p, const TransformContext& ctx) {
    std::size_t pos = 0;
    const bool done = run_lzma_stream(data, p, [&](ByteSpan out) {
        if (ctx.expired())
            return false;
        if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0)
            return false;
        pos += out.size();
        return true;
    });
    return done && pos == body.size();
}

struct Stream {
    std::uint64_t offset = 0, length = 0;
    LzmaStreamParams p;
    Bytes data;
};

struct UnpackedLzip {
    std::size_t body = 0;
    std::uint8_t ds_byte = 0;
    Bytes data;
};

std::optional<UnpackedLzip> decompress_lzip_one(ByteSpan in, std::uint64_t max_out, std::uint64_t& produced,
                                                const TransformContext& ctx) {
    if (in.size() < 36 || std::memcmp(in.data(), "LZIP\x01", 5) != 0)
        return std::nullopt;
    std::uint32_t dict_size = 0;
    if (!decode_lzip_ds(in[5], dict_size))
        return std::nullopt;
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_lzip_decoder(&s, kMaxDecoderMem, 0) != LZMA_OK)
        return std::nullopt;
    UnpackedLzip r;
    r.ds_byte = in[5];
    std::array<std::uint8_t, kChunk> buf{};
    std::size_t fed = 0;
    lzma_ret ret = LZMA_OK;
    for (;;) {
        if (ctx.expired()) {
            ret = LZMA_DATA_ERROR;
            break;
        }
        if (s.avail_in == 0 && fed < in.size()) {
            const std::size_t n = std::min(in.size() - fed, kFeed);
            s.next_in = in.data() + fed;
            s.avail_in = n;
            fed += n;
        }
        const std::size_t in_before = s.avail_in;
        s.next_out = buf.data();
        s.avail_out = buf.size();
        ret = lzma_code(&s, LZMA_RUN);
        const std::size_t got = buf.size() - s.avail_out;
        if (got > max_out - r.data.size()) {
            ret = LZMA_MEMLIMIT_ERROR;
            break;
        }
        r.data.insert(r.data.end(), buf.data(), buf.data() + got);
        if (ret != LZMA_OK)
            break;
        if (got == 0 && s.avail_in == in_before && fed == in.size())
            break;
    }
    const std::size_t left = s.avail_in;
    produced = r.data.size();
    lzma_end(&s);
    if (ret != LZMA_STREAM_END)
        return std::nullopt;
    r.body = fed - left;
    if (r.body < 26 || le64(in.data() + r.body - 16) != r.data.size() ||
        le64(in.data() + r.body - 8) != r.body)
        return std::nullopt;
    return r;
}

std::optional<Bytes> decompress_raw_lzma1ext(ByteSpan comp, std::uint8_t props_byte, std::uint32_t dict_size,
                                             std::uint64_t usize, bool allow_eopm, std::uint64_t max_out,
                                             std::uint64_t& produced, const TransformContext& ctx) {
    std::uint32_t lc = 0, lp = 0, pb = 0;
    if (!decode_props_byte(props_byte, lc, lp, pb))
        return std::nullopt;
    if (dict_size < LZMA_DICT_SIZE_MIN || dict_size > kMaxDecoderMem)
        return std::nullopt;
    if (usize != ~0ull && usize > max_out)
        return std::nullopt;

    lzma_options_lzma opt;
    std::memset(&opt, 0, sizeof(opt));
    opt.lc = lc;
    opt.lp = lp;
    opt.pb = pb;
    opt.dict_size = dict_size;
    opt.ext_flags = allow_eopm ? LZMA_LZMA1EXT_ALLOW_EOPM : 0;
    lzma_set_ext_size(opt, usize);

    const lzma_filter filters[] = {{LZMA_FILTER_LZMA1EXT, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_raw_decoder(&s, filters) != LZMA_OK)
        return std::nullopt;

    Bytes out;
    if (usize != ~0ull)
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(usize, 16u << 20)));
    std::array<std::uint8_t, kChunk> buf{};
    std::size_t fed = 0;
    lzma_ret ret = LZMA_OK;
    for (;;) {
        if (ctx.expired()) {
            ret = LZMA_DATA_ERROR;
            break;
        }
        if (s.avail_in == 0 && fed < comp.size()) {
            const std::size_t n = std::min(comp.size() - fed, kFeed);
            s.next_in = comp.data() + fed;
            s.avail_in = n;
            fed += n;
        }
        const std::size_t in_before = s.avail_in;
        s.next_out = buf.data();
        s.avail_out = buf.size();
        ret = lzma_code(&s, LZMA_RUN);
        const std::size_t got = buf.size() - s.avail_out;
        if (got > max_out - out.size()) {
            ret = LZMA_MEMLIMIT_ERROR;
            break;
        }
        out.insert(out.end(), buf.data(), buf.data() + got);
        if (ret != LZMA_OK)
            break;
        if (got == 0 && s.avail_in == in_before && fed == comp.size())
            break;
    }
    const bool exact_end = ret == LZMA_STREAM_END && s.avail_in == 0 && fed == comp.size();
    produced = out.size();
    lzma_end(&s);
    if (!exact_end || (usize != ~0ull && out.size() != usize))
        return std::nullopt;
    return out;
}

class Finder {
public:
    Finder(ByteSpan in, const TransformContext& ctx) : in_(in), ctx_(ctx) {
        budget_ =
            ctx.max_expansion > in.size() ? ctx.max_expansion - in.size() : (ctx.max_expansion ? 0 : ~0ull);
    }

    void run() {
        scan_zip_method14();
        scan_lzip();
        if (streams.empty() && unmatched == 0)
            try_lzma_alone();
        std::sort(streams.begin(), streams.end(),
                  [](const Stream& a, const Stream& b) { return a.offset < b.offset; });
    }

    std::vector<Stream> streams;
    std::size_t unmatched = 0;

private:
    static constexpr std::uint8_t kPresetOrder[] = {
        6, 9, 6 | 0x80, 9 | 0x80, 0,        1,        2,        3,        4,        5,
        7, 8, 0 | 0x80, 1 | 0x80, 2 | 0x80, 3 | 0x80, 4 | 0x80, 5 | 0x80, 7 | 0x80, 8 | 0x80};

    std::vector<std::uint8_t> candidate_presets() const {
        std::vector<std::uint8_t> codes;
        if (last_preset_)
            codes.push_back(*last_preset_);
        for (const std::uint8_t c : kPresetOrder)
            if (std::find(codes.begin(), codes.end(), c) == codes.end())
                codes.push_back(c);
        return codes;
    }

    void scan_zip_method14() {
        if (in_.size() < 22)
            return;
        const std::size_t lo = in_.size() > 22 + 65535 ? in_.size() - 22 - 65535 : 0;
        std::optional<std::size_t> eocd;
        for (std::size_t p = in_.size() - 22 + 1; p-- > lo;) {
            if (le32(in_.data() + p) == 0x06054B50u && p + 22 + le16(in_.data() + p + 20) == in_.size()) {
                eocd = p;
                break;
            }
        }
        if (!eocd)
            return;
        const std::uint64_t entries = le16(in_.data() + *eocd + 10);
        const std::uint64_t cd_size = le32(in_.data() + *eocd + 12);
        const std::uint64_t cd_off = le32(in_.data() + *eocd + 16);
        if (entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu)
            return;
        if (cd_size > *eocd || cd_off > *eocd - cd_size)
            return;
        const std::uint64_t cd = *eocd - cd_size;
        const std::uint64_t base = cd - cd_off;

        struct ZipEntry {
            std::size_t offset = 0;
            std::size_t csize = 0;
            std::uint64_t usize = 0;
            std::uint32_t crc = 0;
        };
        std::vector<ZipEntry> found;
        for (std::uint64_t p = cd, n = 0; n < entries; ++n) {
            if (p + 46 > *eocd || le32(in_.data() + p) != 0x02014B50u)
                return;
            const std::uint16_t flags = le16(in_.data() + p + 8);
            const std::uint16_t method = le16(in_.data() + p + 10);
            const std::uint32_t crc = le32(in_.data() + p + 16);
            const std::uint64_t csize = le32(in_.data() + p + 20);
            const std::uint64_t usize = le32(in_.data() + p + 24);
            const std::uint64_t name = le16(in_.data() + p + 28);
            const std::uint64_t extra = le16(in_.data() + p + 30);
            const std::uint64_t comment = le16(in_.data() + p + 32);
            const std::uint64_t local = base + le32(in_.data() + p + 42);
            p += 46 + name + extra + comment;
            if (p > *eocd)
                return;
            if (method != 14 || (flags & 1u) != 0 || csize < 14 || csize == 0xFFFFFFFFu ||
                usize == 0xFFFFFFFFu)
                continue;
            if (local + 30 > cd || le32(in_.data() + local) != 0x04034B50u)
                continue;
            const std::uint64_t data_off =
                local + 30 + le16(in_.data() + local + 26) + le16(in_.data() + local + 28);
            if (data_off > cd || csize > cd - data_off)
                continue;
            found.push_back(
                {static_cast<std::size_t>(data_off), static_cast<std::size_t>(csize), usize, crc});
        }
        std::sort(found.begin(), found.end(),
                  [](const ZipEntry& a, const ZipEntry& b) { return a.offset < b.offset; });

        std::size_t prev_end = 0;
        for (const auto& ze : found) {
            if (ctx_.expired() || streams.size() >= kMaxStreams || table_bytes_ + 44 > kMaxParams)
                break;
            if (ze.offset < prev_end)
                continue;
            prev_end = ze.offset + ze.csize;
            const ByteSpan body = in_.subspan(ze.offset, ze.csize);
            if (le16(body.data() + 2) != 5)
                continue;
            const std::uint8_t vmaj = body[0], vmin = body[1], props = body[4];
            const std::uint32_t dict_size = le32(body.data() + 5);
            const ByteSpan raw = body.subspan(9);

            std::uint64_t prod_no_eopm = 0;
            bool has_eopm = false;
            auto plain =
                decompress_raw_lzma1ext(raw, props, dict_size, ze.usize, false, budget_, prod_no_eopm, ctx_);
            if (!plain) {
                std::uint64_t prod_eopm = 0;
                plain =
                    decompress_raw_lzma1ext(raw, props, dict_size, ze.usize, true, budget_, prod_eopm, ctx_);
                budget_ -= std::min(budget_, std::max(prod_no_eopm, prod_eopm));
                if (!plain)
                    continue;
                has_eopm = true;
            } else {
                budget_ -= std::min(budget_, prod_no_eopm);
            }

            std::uint32_t actual_crc = 0;
            for (std::size_t off = 0; off < plain->size();) {
                const std::size_t n = std::min(plain->size() - off, kFeed);
                actual_crc = lzma_crc32(plain->data() + off, n, actual_crc);
                off += n;
            }
            if (actual_crc != ze.crc || plain->size() <= ze.csize)
                continue;
            if (dict_size > lzma_dict_budget(total_data_ + plain->size()) - total_dict_)
                continue;

            const auto flavor = static_cast<std::uint8_t>(0x03u | (has_eopm ? 0x80u : 0u));
            bool matched = false;
            for (const std::uint8_t code : candidate_presets()) {
                if (ctx_.expired())
                    return;
                if (ctx_.deadline && dict_size > (16u << 20) &&
                    std::chrono::steady_clock::now() + std::chrono::seconds(2) >= *ctx_.deadline)
                    break;
                const LzmaStreamParams lp{flavor, code, 0, props, vmaj, vmin, dict_size};
                if (reproduces(*plain, body, lp, ctx_)) {
                    last_preset_ = code;
                    total_data_ += plain->size();
                    total_dict_ += dict_size;
                    table_bytes_ += 44;
                    covered_.push_back({ze.offset, ze.offset + ze.csize});
                    streams.push_back({ze.offset, ze.csize, lp, std::move(*plain)});
                    matched = true;
                    break;
                }
            }
            if (!matched && !ctx_.expired())
                ++unmatched;
        }
    }

    bool overlaps_covered(std::size_t off, std::size_t len) const {
        for (const auto& [b, e] : covered_)
            if (off < e && b < off + len)
                return true;
        return false;
    }

    void scan_lzip() {
        for (std::size_t pos = 0; pos + 36 <= in_.size() && streams.size() < kMaxStreams;) {
            if (ctx_.expired())
                return;
            const void* m = std::memchr(in_.data() + pos, 'L', in_.size() - pos);
            if (!m)
                return;
            pos = static_cast<std::size_t>(static_cast<const std::uint8_t*>(m) - in_.data());
            if (pos + 36 > in_.size())
                return;
            if (overlaps_covered(pos, 6) || std::memcmp(in_.data() + pos, "LZIP\x01", 5) != 0) {
                ++pos;
                continue;
            }
            std::uint64_t produced = 0;
            auto u = decompress_lzip_one(in_.subspan(pos), budget_, produced, ctx_);
            budget_ -= std::min(budget_, produced);
            if (!u || overlaps_covered(pos, u->body)) {
                ++pos;
                continue;
            }
            const ByteSpan body = in_.subspan(pos, u->body);
            std::uint32_t lzip_dict = 0;
            if (body.size() >= kMinBody && u->data.size() > body.size() && table_bytes_ + 36 <= kMaxParams &&
                decode_lzip_ds(u->ds_byte, lzip_dict) &&
                lzip_dict <= lzma_dict_budget(total_data_ + u->data.size()) - total_dict_) {
                bool matched = false;
                for (const std::uint8_t code : candidate_presets()) {
                    if (ctx_.expired())
                        return;
                    if (ctx_.deadline && lzip_dict > (16u << 20) &&
                        std::chrono::steady_clock::now() + std::chrono::seconds(2) >= *ctx_.deadline)
                        break;
                    const LzmaStreamParams lp{0x00, code, u->ds_byte, 0x5D, 0, 0, 0};
                    if (reproduces(u->data, body, lp, ctx_)) {
                        last_preset_ = code;
                        total_data_ += u->data.size();
                        total_dict_ += lzip_dict;
                        table_bytes_ += 36;
                        streams.push_back({pos, body.size(), lp, std::move(u->data)});
                        matched = true;
                        break;
                    }
                }
                if (!matched && !ctx_.expired())
                    ++unmatched;
            }
            pos += u->body;
        }
    }

    void try_lzma_alone() {
        if (in_.size() < kMinBody || table_bytes_ + 44 > kMaxParams)
            return;
        const std::uint8_t props = in_[0];
        std::uint32_t lc = 0, lp = 0, pb = 0;
        if (!decode_props_byte(props, lc, lp, pb))
            return;
        const std::uint32_t dict_size = le32(in_.data() + 1);
        if (!is_standard_lzma_dict(dict_size) || dict_size > kMaxDecoderMem)
            return;
        const std::uint64_t hdr_usize = le64(in_.data() + 5);
        if (hdr_usize != ~0ull && (hdr_usize <= in_.size() || hdr_usize > budget_))
            return;

        const ByteSpan raw = in_.subspan(13);
        std::uint8_t flavor = 0x01;
        std::optional<Bytes> plain;
        if (hdr_usize == ~0ull) {
            std::uint64_t produced = 0;
            plain = decompress_raw_lzma1ext(raw, props, dict_size, ~0ull, true, budget_, produced, ctx_);
            budget_ -= std::min(budget_, produced);
            flavor = 0x01;
        } else {
            std::uint64_t prod_no_eopm = 0;
            plain =
                decompress_raw_lzma1ext(raw, props, dict_size, hdr_usize, false, budget_, prod_no_eopm, ctx_);
            if (plain) {
                budget_ -= std::min(budget_, prod_no_eopm);
                flavor = 0x02;
            } else {
                std::uint64_t prod_eopm = 0;
                plain =
                    decompress_raw_lzma1ext(raw, props, dict_size, hdr_usize, true, budget_, prod_eopm, ctx_);
                budget_ -= std::min(budget_, std::max(prod_no_eopm, prod_eopm));
                flavor = 0x82;
            }
        }
        if (!plain || plain->size() <= in_.size())
            return;
        if (dict_size > lzma_dict_budget(total_data_ + plain->size()) - total_dict_)
            return;

        bool matched = false;
        for (const std::uint8_t code : candidate_presets()) {
            if (ctx_.expired())
                return;
            if (ctx_.deadline && dict_size > (16u << 20) &&
                std::chrono::steady_clock::now() + std::chrono::seconds(2) >= *ctx_.deadline)
                break;
            const LzmaStreamParams p{flavor, code, 0, props, 0, 0, dict_size};
            if (reproduces(*plain, in_, p, ctx_)) {
                last_preset_ = code;
                total_data_ += plain->size();
                total_dict_ += dict_size;
                table_bytes_ += 44;
                streams.push_back({0, in_.size(), p, std::move(*plain)});
                matched = true;
                break;
            }
        }
        if (!matched && !ctx_.expired())
            ++unmatched;
    }

    ByteSpan in_;
    const TransformContext& ctx_;
    std::uint64_t budget_ = 0;
    std::uint64_t total_data_ = 0;
    std::uint64_t total_dict_ = 0;
    std::size_t table_bytes_ = 8;
    std::optional<std::uint8_t> last_preset_;
    std::vector<std::pair<std::size_t, std::size_t>> covered_;
};

class LzmaRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::lzma_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "lzma-rebuild";
            m.display_name = "LZMA1 / lzip reconstruction (liblzma " LZMA_VERSION_STRING ")";
            m.family = "precompression: decompress, then exact re-compress";
            m.library = "liblzma (XZ Utils)";
            m.library_version = LZMA_VERSION_STRING;
            m.license = "0BSD";
            m.tier = Tier::core;
            m.speed_note =
                "forward: decompress plus preset check at the header's exact lc/lp/pb and dictionary size; "
                "inverse: one LZMA1 encode per stream";
            m.memory_note =
                "whole stream in memory: input, residual, and decompressed data (decoder capped at 256 MiB)";
            m.suitable_for = ".lz (lzip), .tar.lz, .lzma (LZMA_Alone), and ZIP method 14 entries";
            m.decoder_note = "re-runs the pinned liblzma " LZMA_VERSION_STRING
                             " LZMA1 encoder; stream table in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = true;
            m.stable_public_format = false;
            m.max_input = 2ull << 30;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() < kMinBody || input.size() > info().max_input)
            return std::optional<TransformOutput>{};
        Finder f(input, ctx);
        f.run();
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (f.streams.empty())
            return std::optional<TransformOutput>{};

        TransformOutput out;
        Writer w;
        w.varint(f.streams.size());
        Bytes residual, data;
        std::vector<std::uint64_t> starts;
        std::uint64_t at = 0, body_total = 0;
        for (const auto& s : f.streams) {
            starts.push_back(data.size());
            w.u8(s.p.flavor);
            w.u8(s.p.preset_code);
            if (s.p.flavor == 0x00) {
                w.u8(s.p.ds_byte);
            } else {
                const std::uint8_t base_f = static_cast<std::uint8_t>(s.p.flavor & 0x7Fu);
                if (base_f == 3) {
                    w.u8(s.p.ver_major);
                    w.u8(s.p.ver_minor);
                }
                w.u8(s.p.props_byte);
                w.u32(s.p.dict_size);
            }
            w.varint(s.data.size());
            w.varint(s.offset - at);
            w.varint(s.length);
            residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                            input.begin() + static_cast<std::ptrdiff_t>(s.offset));
            at = s.offset + s.length;
            body_total += s.length;
            data.insert(data.end(), s.data.begin(), s.data.end());
        }
        residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at), input.end());
        out.note = std::format(
            "{} LZMA1/lzip stream{} rebuilt with liblzma {}: {} compressed bytes, {} decompressed",
            f.streams.size(), f.streams.size() == 1 ? "" : "s", LZMA_VERSION_STRING, body_total, data.size());
        if (f.unmatched)
            out.note += std::format("; {} stream{} not reproducible by liblzma {} kept as is", f.unmatched,
                                    f.unmatched == 1 ? "" : "s", LZMA_VERSION_STRING);
        out.params = w.take();
        out.parts.push_back(std::move(residual));
        out.parts.push_back(std::move(data));
        if (starts.size() > 1)
            out.part_boundaries = {{}, std::move(starts)};
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "lzma-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], data = parts[1];
        Reader r(params, "lzma-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0)
            return corrupt("empty stream table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, dp = 0, total_dict = 0;
        const std::uint64_t max_total_dict = lzma_dict_budget(data.size());
        for (std::uint64_t i = 0; i < count; ++i) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            LzmaStreamParams p{};
            PACKER_TRY_ASSIGN(p.flavor, r.u8());
            PACKER_TRY_ASSIGN(p.preset_code, r.u8());
            if (p.flavor == 0x00) {
                PACKER_TRY_ASSIGN(p.ds_byte, r.u8());
            } else {
                const std::uint8_t base_f = static_cast<std::uint8_t>(p.flavor & 0x7Fu);
                if (base_f != 1 && base_f != 2 && base_f != 3)
                    return corrupt("invalid LZMA1 stream flavor");
                if (base_f == 3) {
                    PACKER_TRY_ASSIGN(p.ver_major, r.u8());
                    PACKER_TRY_ASSIGN(p.ver_minor, r.u8());
                }
                PACKER_TRY_ASSIGN(p.props_byte, r.u8());
                PACKER_TRY_ASSIGN(p.dict_size, r.u32());
            }
            if (!valid_stream_params(p))
                return corrupt("invalid LZMA1 stream parameters");
            const std::uint64_t enc_mem = lzma_encoder_mem(p);
            if (enc_mem == UINT64_MAX || enc_mem > kMaxEncoderMem)
                return make_error(ErrorCode::limit_exceeded,
                                  "lzma-rebuild: encoder memory exceeds the 768 MiB limit");
            std::uint32_t eff_dict = p.dict_size;
            if (p.flavor == 0x00 && !decode_lzip_ds(p.ds_byte, eff_dict))
                return corrupt("invalid lzip dictionary");
            if (eff_dict > max_total_dict - total_dict)
                return make_error(ErrorCode::limit_exceeded,
                                  "lzma-rebuild: cumulative LZMA1 dictionary budget exceeded");
            total_dict += eff_dict;
            PACKER_TRY_ASSIGN(const std::uint64_t ulen, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t clen, r.varint());
            if (gap > residual.size() - rp)
                return corrupt("residual gap out of range");
            if (ulen > data.size() - dp)
                return corrupt("decompressed length out of range");
            if (clen == 0 || gap > expected_size - out.size() || clen > expected_size - out.size() - gap)
                return corrupt("rebuilt size exceeds the recorded size");
            out.insert(out.end(), residual.begin() + static_cast<std::ptrdiff_t>(rp),
                       residual.begin() + static_cast<std::ptrdiff_t>(rp + gap));
            rp += gap;
            std::uint64_t written = 0;
            const bool ok =
                run_lzma_stream(data.subspan(static_cast<std::size_t>(dp), static_cast<std::size_t>(ulen)), p,
                                [&](ByteSpan chunk) {
                                    if (ctx.stop.stop_requested() || chunk.size() > clen - written)
                                        return false;
                                    out.insert(out.end(), chunk.begin(), chunk.end());
                                    written += chunk.size();
                                    return true;
                                });
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            if (!ok || written != clen)
                return corrupt("re-compressed size differs from the recorded length");
            dp += ulen;
        }
        PACKER_TRY_STATUS(r.expect_end());
        if (dp != data.size())
            return corrupt("unused bytes in the decompressed part");
        const std::uint64_t tail = residual.size() - rp;
        if (tail != expected_size - out.size())
            return corrupt("output size differs from the recorded size");
        out.insert(out.end(), residual.begin() + static_cast<std::ptrdiff_t>(rp), residual.end());
        return out;
    }
};

} // namespace

const StreamTransform& lzma_rebuild() {
    static const LzmaRebuild t;
    return t;
}

Result<Bytes> pinned_lzip_member(ByteSpan data, int preset, bool extreme) {
    if (preset < 0 || preset > 9)
        return make_error(ErrorCode::invalid_argument, "invalid lzip preset");
    const auto code = static_cast<std::uint8_t>(preset | (extreme ? 0x80 : 0));
    lzma_options_lzma opt;
    std::memset(&opt, 0, sizeof(opt));
    if (lzma_lzma_preset(&opt, to_lzma_preset(code)))
        return make_error(ErrorCode::invalid_argument, "unsupported lzip preset");
    const auto ds =
        encode_lzip_ds(std::min<std::uint32_t>(opt.dict_size, static_cast<std::uint32_t>(kMaxDecoderMem)));
    if (!ds)
        return make_error(ErrorCode::invalid_argument, "cannot encode lzip dictionary size");
    const LzmaStreamParams p{0x00, code, *ds, 0x5D, 0, 0, 0};
    Bytes out;
    if (!run_lzma_stream(data, p, [&](ByteSpan chunk) {
            out.insert(out.end(), chunk.begin(), chunk.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "lzip member encoding failed");
    return out;
}

Result<Bytes> pinned_lzma_alone(ByteSpan data, int preset, bool extreme, bool known_size, bool with_eopm) {
    if (preset < 0 || preset > 9)
        return make_error(ErrorCode::invalid_argument, "invalid lzma preset");
    if (!known_size && !with_eopm)
        return make_error(ErrorCode::invalid_argument, "unknown-size .lzma stream requires EOPM");
    const auto code = static_cast<std::uint8_t>(preset | (extreme ? 0x80 : 0));
    lzma_options_lzma opt;
    std::memset(&opt, 0, sizeof(opt));
    if (lzma_lzma_preset(&opt, to_lzma_preset(code)))
        return make_error(ErrorCode::invalid_argument, "unsupported lzma preset");
    const std::uint8_t props = static_cast<std::uint8_t>((opt.pb * 5u + opt.lp) * 9u + opt.lc);
    const std::uint32_t dict_size =
        std::min<std::uint32_t>(opt.dict_size, static_cast<std::uint32_t>(kMaxDecoderMem));
    const std::uint8_t flavor =
        !known_size ? std::uint8_t{0x01} : static_cast<std::uint8_t>(0x02u | (with_eopm ? 0x80u : 0u));
    const LzmaStreamParams p{flavor, code, 0, props, 0, 0, dict_size};
    Bytes out;
    if (!run_lzma_stream(data, p, [&](ByteSpan chunk) {
            out.insert(out.end(), chunk.begin(), chunk.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "LZMA_Alone encoding failed");
    return out;
}

} // namespace packer::transforms
