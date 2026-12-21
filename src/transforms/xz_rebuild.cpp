// XZ stream reconstruction (D-0085). Finds.xz streams (6-byte
// header magic FD 37 7A 58 5A 00 plus CRC32-verified stream flags) anywhere in
// a file and keeps each stream that the pinned liblzma 5.8.4 re-creates byte
// for byte with `lzma_easy_encoder` at presets 0..9 (normal or extreme) and
// the stream header's check type (NONE, CRC32, CRC64, SHA256). Because the .xz
// Block Header carries the LZMA2 dictionary-size property byte at the start of
// the stream, non-matching presets fail within the first ~24 bytes without
// running match finding. Method version 1 is bound to liblzma 5.8.4.
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <lzma.h>
#include <optional>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 64;
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxParams = 65536;
constexpr std::size_t kChunk = 65536;
constexpr std::size_t kFeed = 1u << 30;
constexpr std::uint64_t kMaxDecoderMem = 256ull << 20;
constexpr std::uint64_t kMaxEncoderMem = 768ull << 20;

constexpr std::uint8_t kMagic[6] = {0xFD, '7', 'z', 'X', 'Z', 0x00};

std::uint32_t le32(const std::uint8_t* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
           (std::uint32_t{p[3]} << 24);
}

bool valid_check(std::uint8_t c) {
    return c == LZMA_CHECK_NONE || c == LZMA_CHECK_CRC32 || c == LZMA_CHECK_CRC64 || c == LZMA_CHECK_SHA256;
}

bool valid_prefilter(std::uint8_t id) {
    return id == 0 || id == 0x03 || (id >= 0x04 && id <= 0x0B);
}

bool valid_preset_code(std::uint8_t code) {
    return (code & 0x7Fu) <= 9;
}

std::uint32_t to_lzma_preset(std::uint8_t code) {
    return static_cast<std::uint32_t>(code & 0x7Fu) | ((code & 0x80u) ? LZMA_PRESET_EXTREME : 0u);
}

struct XzParams {
    std::uint8_t preset_code = 6;
    std::uint8_t check = LZMA_CHECK_CRC64;
    std::uint8_t pre_filter = 0; // 0 = none, 0x03 = Delta, 0x04..0x0B = BCJ
    std::uint8_t delta_dist = 0; // 0..255 -> dist = delta_dist + 1 when pre_filter == 0x03
    std::uint32_t dict_size = 0; // 0 = preset default, else explicit LZMA2 dict_size
    bool buffered =
        false; // true = single-block buffer encoder (Compressed + Uncompressed Size in Block Header)
};

constexpr std::size_t kMaxBufferedBytes = 64u << 20;

std::uint32_t preset_dict_size(std::uint8_t code) {
    lzma_options_lzma opt;
    std::memset(&opt, 0, sizeof(opt));
    lzma_lzma_preset(&opt, to_lzma_preset(code));
    return opt.dict_size;
}

bool is_custom_chain(const XzParams& p) {
    if (p.pre_filter != 0)
        return true;
    if (p.dict_size == 0)
        return false;
    return p.dict_size != preset_dict_size(p.preset_code);
}

bool stream_header(ByteSpan in, std::size_t pos) {
    if (in.size() - pos < 24)
        return false;
    if (std::memcmp(in.data() + pos, kMagic, 6) != 0)
        return false;
    if (in[pos + 6] != 0 || (in[pos + 7] & 0xF0) != 0 || !valid_check(in[pos + 7] & 0x0F))
        return false;
    return lzma_crc32(in.data() + pos + 6, 2, 0) == le32(in.data() + pos + 8);
}

struct Stream {
    std::uint64_t offset = 0, length = 0;
    XzParams p;
    Bytes data;
};

struct Unpacked {
    std::size_t body = 0;
    std::uint8_t check = 0;
    std::uint8_t pre_filter = 0;
    std::uint8_t delta_dist = 0;
    std::uint32_t dict_size = 0;
    bool buffered = false;
    std::uint16_t header_size = 0;
    std::uint8_t block_flags = 0;
    Bytes data;
};

// Reads an XZ multibyte integer (up to 9 bytes) at `pos`; returns false if truncated/invalid.
bool read_xz_vli(ByteSpan in, std::size_t& pos, std::uint64_t& out) {
    out = 0;
    for (unsigned i = 0; i < 9; ++i) {
        if (pos >= in.size())
            return false;
        const std::uint8_t b = in[pos++];
        out |= static_cast<std::uint64_t>(b & 0x7Fu) << (7u * i);
        if ((b & 0x80u) == 0)
            return true;
    }
    return false;
}

// Fast structural check before allocating any liblzma encoder: rules out .xz
// streams that liblzma's single-stream encoder with lzma_lzma_preset (0..9,
// normal/extreme, always lc=3/lp=0/pb=2 -> props 0x5D) can never emit.
bool xz_can_match_preset(ByteSpan body, const Unpacked& u) {
    if (body.size() < 32 || (body.size() & 3u) != 0)
        return false;
    // Stream Footer occupies the last 12 bytes (CRC32, backward_size, flags, "YZ").
    const std::size_t footer = body.size() - 12;
    if (body[footer + 10] != 'Y' || body[footer + 11] != 'Z')
        return false;
    const std::uint64_t bwd = (static_cast<std::uint64_t>(le32(body.data() + footer + 4)) + 1u) * 4u;
    if (bwd < 8 || bwd > footer - 12)
        return false;
    const std::size_t idx_pos = footer - static_cast<std::size_t>(bwd);
    if (body[idx_pos] != 0)
        return false;
    std::size_t p = idx_pos + 1;
    std::uint64_t nblocks = 0;
    if (!read_xz_vli(body, p, nblocks))
        return false;
    const std::uint64_t expected_blocks = u.data.empty() ? 0u : 1u;
    if (nblocks != expected_blocks)
        return false;
    if (u.data.empty())
        return body.size() == 32;
    if (u.dict_size == 0 || u.header_size < 8 || 12u + u.header_size >= idx_pos)
        return false;
    // liblzma sets neither size flag (0x00, streaming) or both (0xC0, buffered),
    // and never sets reserved bits (0x3C).
    const std::uint8_t size_bits = u.block_flags & 0xC0u;
    if ((u.block_flags & 0x3Cu) != 0 || (size_bits != 0x00u && size_bits != 0xC0u))
        return false;
    // Verify the first LZMA2 chunk's properties byte when it carries one (ctrl >= 0xC0).
    // Every lzma_lzma_preset uses lc=3, lp=0, pb=2 -> (2*5 + 0)*9 + 3 = 0x5D.
    const std::size_t lz2 = 12u + u.header_size;
    const std::uint8_t ctrl = body[lz2];
    if (ctrl >= 0xC0u && (lz2 + 5 >= idx_pos || body[lz2 + 5] != 0x5Du))
        return false;
    // Reject extra block-header padding bytes when unbuffered (exact header match).
    if (!u.buffered) {
        lzma_options_lzma lo;
        std::memset(&lo, 0, sizeof(lo));
        if (lzma_lzma_preset(&lo, 6))
            return true;
        lo.dict_size = u.dict_size;
        lzma_options_delta dop{};
        dop.type = LZMA_DELTA_TYPE_BYTE;
        dop.dist = static_cast<std::uint32_t>(u.delta_dist) + 1;
        lzma_filter filters[3]{};
        std::size_t fi = 0;
        if (u.pre_filter != 0) {
            filters[fi].id = u.pre_filter;
            filters[fi].options = u.pre_filter == LZMA_FILTER_DELTA ? static_cast<void*>(&dop) : nullptr;
            ++fi;
        }
        filters[fi++] = {LZMA_FILTER_LZMA2, &lo};
        filters[fi] = {LZMA_VLI_UNKNOWN, nullptr};
        lzma_block blk{};
        blk.version = 1;
        blk.check = static_cast<lzma_check>(u.check);
        blk.compressed_size = LZMA_VLI_UNKNOWN;
        blk.uncompressed_size = LZMA_VLI_UNKNOWN;
        blk.filters = filters;
        if (lzma_block_header_size(&blk) != LZMA_OK || blk.header_size != u.header_size)
            return false;
        std::array<std::uint8_t, LZMA_BLOCK_HEADER_SIZE_MAX> hdr{};
        if (lzma_block_header_encode(&blk, hdr.data()) != LZMA_OK)
            return false;
        if (std::memcmp(hdr.data(), body.data() + 12, blk.header_size) != 0)
            return false;
    }
    return true;
}

void inspect_first_block_header(ByteSpan in, Unpacked& u) {
    if (in.size() < 16 || in[12] == 0)
        return;
    u.block_flags = in[13];
    u.buffered = (in[13] & 0xC0u) == 0xC0u;
    lzma_filter filters[LZMA_FILTERS_MAX + 1]{};
    lzma_block blk{};
    blk.version = 1;
    blk.check = static_cast<lzma_check>(u.check);
    blk.header_size = lzma_block_header_size_decode(in[12]);
    u.header_size = static_cast<std::uint16_t>(std::min<std::uint32_t>(blk.header_size, 1024u));
    blk.filters = filters;
    if (12 + blk.header_size > in.size())
        return;
    if (lzma_block_header_decode(&blk, nullptr, in.data() + 12) == LZMA_OK) {
        std::size_t n = 0;
        while (n < LZMA_FILTERS_MAX && filters[n].id != LZMA_VLI_UNKNOWN)
            ++n;
        if (n == 1 && filters[0].id == LZMA_FILTER_LZMA2 && filters[0].options) {
            const auto* lo = static_cast<const lzma_options_lzma*>(filters[0].options);
            if (lo->dict_size >= LZMA_DICT_SIZE_MIN && lo->dict_size <= kMaxDecoderMem)
                u.dict_size = lo->dict_size;
        } else if (n == 2 && filters[1].id == LZMA_FILTER_LZMA2 && filters[1].options &&
                   filters[0].id <= 0x0Bu && valid_prefilter(static_cast<std::uint8_t>(filters[0].id))) {
            bool ok = true;
            std::uint8_t ddist = 0;
            if (filters[0].id == LZMA_FILTER_DELTA) {
                const auto* dop = static_cast<const lzma_options_delta*>(filters[0].options);
                if (!dop || dop->type != LZMA_DELTA_TYPE_BYTE || dop->dist < 1 || dop->dist > 256)
                    ok = false;
                else
                    ddist = static_cast<std::uint8_t>(dop->dist - 1);
            } else if (filters[0].options) {
                const auto* bop = static_cast<const lzma_options_bcj*>(filters[0].options);
                if (bop->start_offset != 0)
                    ok = false;
            }
            const auto* lo = static_cast<const lzma_options_lzma*>(filters[1].options);
            if (ok && lo->dict_size >= LZMA_DICT_SIZE_MIN && lo->dict_size <= kMaxDecoderMem) {
                u.pre_filter = static_cast<std::uint8_t>(filters[0].id);
                u.delta_dist = ddist;
                u.dict_size = lo->dict_size;
            }
        }
        lzma_filters_free(filters, nullptr);
    }
}

std::optional<Unpacked> decompress_one(ByteSpan in, std::uint64_t max_out, std::uint64_t& produced) {
    if (!stream_header(in, 0))
        return std::nullopt;
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_stream_decoder(&s, kMaxDecoderMem, 0) != LZMA_OK)
        return std::nullopt;
    Unpacked r;
    r.check = in[7] & 0x0F;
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
            break; // truncated
    }
    const std::size_t left = s.avail_in;
    produced = r.data.size();
    lzma_end(&s);
    if (ret != LZMA_STREAM_END)
        return std::nullopt;
    r.body = fed - left;
    inspect_first_block_header(in.first(r.body), r);
    return r;
}

std::uint64_t xz_dict_budget(std::uint64_t total_data) {
    const std::uint64_t scaled = total_data <= (~0ull / 16) ? total_data * 16 : ~0ull;
    return std::max<std::uint64_t>(512ull << 20, scaled);
}

std::uint64_t xz_encoder_mem(const XzParams& p) {
    if (!p.buffered && !is_custom_chain(p))
        return lzma_easy_encoder_memusage(to_lzma_preset(p.preset_code));
    lzma_options_lzma lo;
    std::memset(&lo, 0, sizeof(lo));
    if (lzma_lzma_preset(&lo, to_lzma_preset(p.preset_code)))
        return UINT64_MAX;
    if (p.dict_size != 0)
        lo.dict_size = p.dict_size;
    lzma_options_delta dop{};
    dop.type = LZMA_DELTA_TYPE_BYTE;
    dop.dist = static_cast<std::uint32_t>(p.delta_dist) + 1;
    lzma_filter filters[3]{};
    std::size_t fi = 0;
    if (p.pre_filter != 0) {
        filters[fi].id = p.pre_filter;
        filters[fi].options = p.pre_filter == LZMA_FILTER_DELTA ? static_cast<void*>(&dop) : nullptr;
        ++fi;
    }
    filters[fi++] = {LZMA_FILTER_LZMA2, &lo};
    filters[fi] = {LZMA_VLI_UNKNOWN, nullptr};
    return lzma_raw_encoder_memusage(filters);
}

template <typename Sink>
bool run_xz(ByteSpan data, const XzParams& p, Sink&& sink) {
    if (!valid_preset_code(p.preset_code) || !valid_check(p.check) || !valid_prefilter(p.pre_filter))
        return false;
    if (p.dict_size != 0 && (p.dict_size < LZMA_DICT_SIZE_MIN || p.dict_size > kMaxDecoderMem))
        return false;
    if (p.buffered) {
        if (data.size() > kMaxBufferedBytes)
            return false;
        lzma_options_lzma lo;
        std::memset(&lo, 0, sizeof(lo));
        if (lzma_lzma_preset(&lo, to_lzma_preset(p.preset_code)))
            return false;
        if (p.dict_size != 0)
            lo.dict_size = p.dict_size;
        lzma_options_delta dop{};
        dop.type = LZMA_DELTA_TYPE_BYTE;
        dop.dist = static_cast<std::uint32_t>(p.delta_dist) + 1;
        lzma_filter filters[3]{};
        std::size_t fi = 0;
        if (p.pre_filter != 0) {
            filters[fi].id = p.pre_filter;
            filters[fi].options = p.pre_filter == LZMA_FILTER_DELTA ? static_cast<void*>(&dop) : nullptr;
            ++fi;
        }
        filters[fi++] = {LZMA_FILTER_LZMA2, &lo};
        filters[fi] = {LZMA_VLI_UNKNOWN, nullptr};
        const std::uint64_t mem = lzma_raw_encoder_memusage(filters);
        if (mem == UINT64_MAX || mem > kMaxEncoderMem)
            return false;
        const std::size_t bound = lzma_stream_buffer_bound(data.size());
        if (bound == 0)
            return false;
        Bytes out(bound);
        std::size_t out_pos = 0;
        if (lzma_stream_buffer_encode(filters, static_cast<lzma_check>(p.check), nullptr, data.data(),
                                      data.size(), out.data(), &out_pos, out.size()) != LZMA_OK)
            return false;
        return sink(ByteSpan(out.data(), out_pos));
    }
    lzma_stream s = LZMA_STREAM_INIT;
    if (!is_custom_chain(p)) {
        const std::uint64_t mem = lzma_easy_encoder_memusage(to_lzma_preset(p.preset_code));
        if (mem == UINT64_MAX || mem > kMaxEncoderMem)
            return false;
        if (lzma_easy_encoder(&s, to_lzma_preset(p.preset_code), static_cast<lzma_check>(p.check)) != LZMA_OK)
            return false;
    } else {
        lzma_options_lzma lo;
        std::memset(&lo, 0, sizeof(lo));
        if (lzma_lzma_preset(&lo, to_lzma_preset(p.preset_code)))
            return false;
        if (p.dict_size != 0)
            lo.dict_size = p.dict_size;
        lzma_options_delta dop{};
        dop.type = LZMA_DELTA_TYPE_BYTE;
        dop.dist = static_cast<std::uint32_t>(p.delta_dist) + 1;
        lzma_filter filters[3]{};
        std::size_t fi = 0;
        if (p.pre_filter != 0) {
            filters[fi].id = p.pre_filter;
            filters[fi].options = p.pre_filter == LZMA_FILTER_DELTA ? static_cast<void*>(&dop) : nullptr;
            ++fi;
        }
        filters[fi++] = {LZMA_FILTER_LZMA2, &lo};
        filters[fi] = {LZMA_VLI_UNKNOWN, nullptr};
        const std::uint64_t mem = lzma_raw_encoder_memusage(filters);
        if (mem == UINT64_MAX || mem > kMaxEncoderMem)
            return false;
        if (lzma_stream_encoder(&s, filters, static_cast<lzma_check>(p.check)) != LZMA_OK)
            return false;
    }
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

bool reproduces(ByteSpan data, ByteSpan body, const XzParams& p, const TransformContext& ctx) {
    std::size_t pos = 0;
    const bool done = run_xz(data, p, [&](ByteSpan out) {
        if (ctx.expired())
            return false;
        if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0)
            return false;
        pos += out.size();
        return true;
    });
    return done && pos == body.size();
}

class Finder {
public:
    Finder(ByteSpan in, const TransformContext& ctx) : in_(in), ctx_(ctx) {
        budget_ =
            ctx.max_expansion > in.size() ? ctx.max_expansion - in.size() : (ctx.max_expansion ? 0 : ~0ull);
    }

    void run() {
        static constexpr std::uint8_t kOrder[] = {
            6, 9, 6 | 0x80, 9 | 0x80, 0,        1,        2,        3,        4,        5,
            7, 8, 0 | 0x80, 1 | 0x80, 2 | 0x80, 3 | 0x80, 4 | 0x80, 5 | 0x80, 7 | 0x80, 8 | 0x80};
        for (std::size_t pos = 0; pos + 24 <= in_.size() && streams.size() < kMaxStreams;) {
            if (ctx_.expired())
                return;
            const void* m = std::memchr(in_.data() + pos, 0xFD, in_.size() - pos);
            if (!m)
                return;
            pos = static_cast<std::size_t>(static_cast<const std::uint8_t*>(m) - in_.data());
            if (pos + 24 > in_.size())
                return;
            if (!stream_header(in_, pos)) {
                ++pos;
                continue;
            }
            std::uint64_t produced = 0;
            auto u = decompress_one(in_.subspan(pos), budget_, produced);
            budget_ -= std::min(budget_, produced);
            if (!u) {
                ++pos;
                continue;
            }
            const ByteSpan body = in_.subspan(pos, u->body);
            if (body.size() >= kMinBody && table_bytes_ + 44 <= kMaxParams) {
                std::vector<std::uint8_t> codes;
                if (last_preset_)
                    codes.push_back(*last_preset_);
                for (const std::uint8_t c : kOrder)
                    if (std::find(codes.begin(), codes.end(), c) == codes.end())
                        codes.push_back(c);
                bool matched = false;
                if (!xz_can_match_preset(body, *u)) {
                    if (!ctx_.expired())
                        ++unmatched;
                    pos += u->body;
                    continue;
                }
                if (u->pre_filter == 0) {
                    for (const std::uint8_t code : codes) {
                        if (ctx_.expired())
                            return;
                        const std::uint32_t d = preset_dict_size(code);
                        if (u->dict_size != 0 && d != u->dict_size)
                            continue;
                        if (d > xz_dict_budget(total_data_ + u->data.size()) - total_dict_)
                            continue;
                        if (ctx_.deadline && d > (16u << 20) &&
                            std::chrono::steady_clock::now() + std::chrono::seconds(2) >= *ctx_.deadline)
                            continue;
                        const XzParams p{code, u->check, 0, 0, 0, u->buffered};
                        if (reproduces(u->data, body, p, ctx_)) {
                            last_preset_ = code;
                            total_data_ += u->data.size();
                            total_dict_ += d;
                            table_bytes_ += 36;
                            streams.push_back({pos, body.size(), p, std::move(u->data)});
                            matched = true;
                            break;
                        }
                    }
                }
                if (!matched && (u->pre_filter != 0 || u->dict_size != 0)) {
                    // With dict_size fixed to u->dict_size, several preset codes in
                    // lzma_lzma_preset share identical (mode, mf, nice_len, depth)
                    // (e.g. 6..9 normal, and 0|x,1|x,2|x,4|x,6|x..9|x extreme).
                    // Skip exact duplicates while preserving first-match order.
                    std::vector<std::uint64_t> seen_cfg;
                    seen_cfg.reserve(20);
                    for (const std::uint8_t code : codes) {
                        if (ctx_.expired())
                            return;
                        const std::uint32_t d = u->dict_size != 0 ? u->dict_size : preset_dict_size(code);
                        if (d > xz_dict_budget(total_data_ + u->data.size()) - total_dict_)
                            continue;
                        if (ctx_.deadline && d > (16u << 20) &&
                            std::chrono::steady_clock::now() + std::chrono::seconds(2) >= *ctx_.deadline)
                            break;
                        const XzParams p{code,          u->check,     u->pre_filter,
                                         u->delta_dist, u->dict_size, u->buffered};
                        if (!is_custom_chain(p))
                            continue;
                        if (u->dict_size != 0) {
                            lzma_options_lzma lo;
                            std::memset(&lo, 0, sizeof(lo));
                            if (lzma_lzma_preset(&lo, to_lzma_preset(code)))
                                continue;
                            const std::uint64_t key = (static_cast<std::uint64_t>(lo.mode) << 48) |
                                                      (static_cast<std::uint64_t>(lo.mf) << 32) |
                                                      (static_cast<std::uint64_t>(lo.nice_len) << 16) |
                                                      static_cast<std::uint64_t>(lo.depth & 0xFFFFu);
                            if (std::find(seen_cfg.begin(), seen_cfg.end(), key) != seen_cfg.end())
                                continue;
                            seen_cfg.push_back(key);
                        }
                        if (reproduces(u->data, body, p, ctx_)) {
                            last_preset_ = code;
                            total_data_ += u->data.size();
                            total_dict_ += d;
                            table_bytes_ += 44;
                            streams.push_back({pos, body.size(), p, std::move(u->data)});
                            matched = true;
                            break;
                        }
                    }
                }
                if (!matched && !ctx_.expired())
                    ++unmatched;
            }
            pos += u->body;
        }
    }

    std::vector<Stream> streams;
    std::size_t unmatched = 0;

private:
    ByteSpan in_;
    const TransformContext& ctx_;
    std::uint64_t budget_ = 0;
    std::uint64_t total_data_ = 0;
    std::uint64_t total_dict_ = 0;
    std::size_t table_bytes_ = 8;
    std::optional<std::uint8_t> last_preset_;
};

class XzRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::xz_rebuild;
            m.version = 2;
            m.kind = MethodKind::transform;
            m.key = "xz-rebuild";
            m.display_name = "XZ reconstruction (liblzma " LZMA_VERSION_STRING ")";
            m.family = "precompression: decompress, then exact re-compress";
            m.library = "liblzma (XZ Utils)";
            m.library_version = LZMA_VERSION_STRING;
            m.license = "0BSD";
            m.tier = Tier::core;
            m.speed_note =
                "forward: decompress plus preset check stopping at the block header or first differing "
                "chunk; inverse: one xz encode per stream";
            m.memory_note =
                "whole stream in memory: input, residual, and decompressed data (decoder capped at 256 MiB)";
            m.suitable_for = ".xz, .tar.xz, .deb packages, ZIP method 95, and embedded xz payloads";
            m.decoder_note = "re-runs the pinned liblzma " LZMA_VERSION_STRING
                             " encoder; stream table in docs/format/methods.md";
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
        if (input.size() > info().max_input)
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
        std::uint64_t at = 0, body = 0;
        for (const auto& s : f.streams) {
            starts.push_back(data.size());
            const bool custom = is_custom_chain(s.p);
            w.u8(s.p.preset_code);
            w.u8(static_cast<std::uint8_t>(s.p.check | (custom ? 0x80u : 0u) | (s.p.buffered ? 0x40u : 0u)));
            if (custom) {
                w.u8(s.p.pre_filter);
                if (s.p.pre_filter == LZMA_FILTER_DELTA)
                    w.u8(s.p.delta_dist);
                w.u32(s.p.dict_size);
            }
            w.varint(s.data.size());
            w.varint(s.offset - at);
            w.varint(s.length);
            residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at),
                            input.begin() + static_cast<std::ptrdiff_t>(s.offset));
            at = s.offset + s.length;
            body += s.length;
            data.insert(data.end(), s.data.begin(), s.data.end());
        }
        residual.insert(residual.end(), input.begin() + static_cast<std::ptrdiff_t>(at), input.end());
        out.note = std::format("{} xz stream{} rebuilt with liblzma {}: {} compressed bytes, {} decompressed",
                               f.streams.size(), f.streams.size() == 1 ? "" : "s", LZMA_VERSION_STRING, body,
                               data.size());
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
            return make_error(ErrorCode::corrupt, "xz-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], data = parts[1];
        Reader r(params, "xz-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0)
            return corrupt("empty stream table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, dp = 0, total_dict = 0;
        const std::uint64_t max_total_dict = xz_dict_budget(data.size());
        const std::uint16_t ver = ctx.method_version == 0 ? 2 : ctx.method_version;
        for (std::uint64_t i = 0; i < count; ++i) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint8_t preset_code, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t check_byte, r.u8());
            const bool custom = (check_byte & 0x80u) != 0;
            const bool buffered = (check_byte & 0x40u) != 0;
            if ((custom || buffered) && ver < 2)
                return corrupt("v2 flags in a v1 xz-rebuild stream");
            const std::uint8_t check = static_cast<std::uint8_t>(check_byte & 0x3Fu);
            XzParams xp{preset_code, check, 0, 0, 0, buffered};
            if (custom) {
                PACKER_TRY_ASSIGN(xp.pre_filter, r.u8());
                if (!valid_prefilter(xp.pre_filter))
                    return corrupt("invalid xz pre-filter");
                if (xp.pre_filter == LZMA_FILTER_DELTA) {
                    PACKER_TRY_ASSIGN(xp.delta_dist, r.u8());
                }
                PACKER_TRY_ASSIGN(xp.dict_size, r.u32());
                if (xp.dict_size < LZMA_DICT_SIZE_MIN || xp.dict_size > kMaxDecoderMem)
                    return corrupt("invalid xz dictionary size");
            }
            PACKER_TRY_ASSIGN(const std::uint64_t ulen, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t clen, r.varint());
            if (!valid_preset_code(preset_code) || !valid_check(check))
                return corrupt("invalid xz parameters");
            if (xp.buffered && ulen > kMaxBufferedBytes)
                return make_error(ErrorCode::limit_exceeded,
                                  "xz-rebuild: buffered stream exceeds the size limit");
            const std::uint64_t enc_mem = xz_encoder_mem(xp);
            if (enc_mem == UINT64_MAX || enc_mem > kMaxEncoderMem)
                return make_error(ErrorCode::limit_exceeded,
                                  "xz-rebuild: encoder memory exceeds the 768 MiB limit");
            if (ver >= 2) {
                const std::uint32_t eff_dict =
                    xp.dict_size != 0 ? xp.dict_size : preset_dict_size(preset_code);
                if (eff_dict > max_total_dict - total_dict)
                    return make_error(ErrorCode::limit_exceeded,
                                      "xz-rebuild: cumulative xz dictionary budget exceeded");
                total_dict += eff_dict;
            }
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
            const bool ok = run_xz(data.subspan(static_cast<std::size_t>(dp), static_cast<std::size_t>(ulen)),
                                   xp, [&](ByteSpan chunk) {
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

const StreamTransform& xz_rebuild() {
    static const XzRebuild t;
    return t;
}

Result<Bytes> pinned_xz_stream(ByteSpan data, int preset, bool extreme, std::uint8_t check) {
    if (preset < 0 || preset > 9 || !valid_check(check))
        return make_error(ErrorCode::invalid_argument, "invalid xz stream parameters");
    const XzParams xp{static_cast<std::uint8_t>(preset | (extreme ? 0x80 : 0)), check, 0, 0, 0};
    Bytes out;
    if (!run_xz(data, xp, [&](ByteSpan chunk) {
            out.insert(out.end(), chunk.begin(), chunk.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "xz stream encoding failed");
    return out;
}

} // namespace packer::transforms
