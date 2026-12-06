// LZ4 frame reconstruction (Section 2.8, D-0085). Finds LZ4 frames (magic
// 0x184D2204, version 01, without an external dictionary) anywhere in a file
// and keeps each frame that the pinned lz4 1.10.0 re-creates byte for byte
// from its decompressed content with the frame header's block size, linkage,
// content-size, and XXH32 checksum flags at fast mode (level 0) or LZ4HC
// (levels 2..12). Method version 1 is bound to lz4 1.10.0.
#include "core/checked.hpp"
#include "core/hash.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#define LZ4_HC_STATIC_LINKING_ONLY
#include <algorithm>
#include <cstring>
#include <format>
#include <functional>
#include <lz4.h>
#include <lz4hc.h>
#include <memory>
#include <optional>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 64;
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxParams = 65536;

struct StreamDeleter {
    void operator()(LZ4_stream_t* s) const noexcept { LZ4_freeStream(s); }
};
struct StreamHCDeleter {
    void operator()(LZ4_streamHC_t* s) const noexcept { LZ4_freeStreamHC(s); }
};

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

std::size_t block_max_bytes(std::uint8_t bd) {
    switch ((bd >> 4) & 0x07) {
    case 4:
        return 64u << 10;
    case 5:
        return 256u << 10;
    case 6:
        return 1u << 20;
    case 7:
        return 4u << 20;
    default:
        return 0;
    }
}

bool valid_header_bytes(std::uint8_t flg, std::uint8_t bd) {
    return (flg >> 6) == 1 && (flg & 0x03) == 0 && (bd & 0x8F) == 0 && block_max_bytes(bd) != 0;
}

bool valid_level(int lv) {
    return lv == 0 || (lv >= 2 && lv <= LZ4HC_CLEVEL_MAX);
}

struct Lz4Params {
    int level = 0; // 0 = LZ4 fast default, 2..12 = LZ4HC
    std::uint8_t flg = 0;
    std::uint8_t bd = 0;
    bool operator==(const Lz4Params&) const = default;
};

struct Stream {
    std::uint64_t offset = 0, length = 0;
    Lz4Params p;
    Bytes data;
};

struct Unpacked {
    std::size_t body = 0;
    std::uint8_t flg = 0, bd = 0;
    Bytes data;
};

bool frame_header_ok(ByteSpan in, std::size_t pos, std::size_t& hdr_len, std::uint64_t& declared_size) {
    if (in.size() - pos < 11)
        return false;
    if (in[pos] != 0x04 || in[pos + 1] != 0x22 || in[pos + 2] != 0x4D || in[pos + 3] != 0x18)
        return false;
    const std::uint8_t flg = in[pos + 4], bd = in[pos + 5];
    if (!valid_header_bytes(flg, bd))
        return false;
    const bool has_csize = (flg & 0x08) != 0;
    const std::size_t desc_len = 2 + (has_csize ? 8 : 0);
    if (in.size() - pos < 4 + desc_len + 1 + 4)
        return false;
    const std::uint8_t hc = static_cast<std::uint8_t>((xxh32(in.subspan(pos + 4, desc_len), 0) >> 8) & 0xFF);
    if (hc != in[pos + 4 + desc_len])
        return false;
    declared_size = has_csize ? le64(in.data() + pos + 6) : ~0ull;
    hdr_len = 4 + desc_len + 1;
    return true;
}

std::optional<Unpacked> decompress_one(ByteSpan in, std::uint64_t max_out, std::uint64_t& produced) {
    std::size_t pos = 0;
    std::uint64_t declared_size = ~0ull;
    if (!frame_header_ok(in, 0, pos, declared_size))
        return std::nullopt;
    const std::uint8_t flg = in[4], bd = in[5];
    const bool indep = (flg & 0x20) != 0;
    const bool bcheck = (flg & 0x10) != 0;
    const bool has_csize = (flg & 0x08) != 0;
    const bool ccheck = (flg & 0x04) != 0;
    if (has_csize && declared_size > max_out)
        return std::nullopt;

    const std::size_t max_blk = block_max_bytes(bd);
    Bytes block_out;
    Unpacked r;
    r.flg = flg;
    r.bd = bd;
    if (has_csize)
        r.data.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(declared_size, 16u << 20)));

    for (;;) {
        if (in.size() - pos < 4) {
            produced = r.data.size();
            return std::nullopt;
        }
        const std::uint32_t bhdr = le32(in.data() + pos);
        pos += 4;
        if (bhdr == 0)
            break; // EndMark
        const bool raw = (bhdr & 0x80000000u) != 0;
        const std::size_t blen = bhdr & 0x7FFFFFFFu;
        if (blen == 0 || blen > max_blk || in.size() - pos < blen + (bcheck ? 4u : 0u)) {
            produced = r.data.size();
            return std::nullopt;
        }
        const ByteSpan bspan = in.subspan(pos, blen);
        pos += blen;
        if (bcheck) {
            if (xxh32(bspan, 0) != le32(in.data() + pos)) {
                produced = r.data.size();
                return std::nullopt;
            }
            pos += 4;
        }
        if (raw) {
            if (blen > max_out - r.data.size()) {
                produced = max_out;
                return std::nullopt;
            }
            r.data.insert(r.data.end(), bspan.begin(), bspan.end());
        } else {
            if (block_out.empty())
                block_out.resize(max_blk);
            int got = 0;
            if (indep || r.data.empty()) {
                got = LZ4_decompress_safe(reinterpret_cast<const char*>(bspan.data()),
                                          reinterpret_cast<char*>(block_out.data()), static_cast<int>(blen),
                                          static_cast<int>(max_blk));
            } else {
                const std::size_t dict_len = std::min<std::size_t>(r.data.size(), 64u << 10);
                const char* dict = reinterpret_cast<const char*>(r.data.data() + (r.data.size() - dict_len));
                got = LZ4_decompress_safe_usingDict(
                    reinterpret_cast<const char*>(bspan.data()), reinterpret_cast<char*>(block_out.data()),
                    static_cast<int>(blen), static_cast<int>(max_blk), dict, static_cast<int>(dict_len));
            }
            if (got < 0) {
                produced = r.data.size();
                return std::nullopt;
            }
            const auto ugot = static_cast<std::size_t>(got);
            if (ugot > max_out - r.data.size()) {
                produced = max_out;
                return std::nullopt;
            }
            r.data.insert(r.data.end(), block_out.data(), block_out.data() + ugot);
        }
    }
    produced = r.data.size();
    if (has_csize && r.data.size() != declared_size)
        return std::nullopt;
    if (ccheck) {
        if (in.size() - pos < 4 || xxh32(r.data, 0) != le32(in.data() + pos))
            return std::nullopt;
        pos += 4;
    }
    r.body = pos;
    return r;
}

template <typename Sink>
bool run_lz4_frame(ByteSpan data, const Lz4Params& p, Sink&& sink) {
    if (!valid_level(p.level) || !valid_header_bytes(p.flg, p.bd))
        return false;
    const bool indep = (p.flg & 0x20) != 0;
    const bool bcheck = (p.flg & 0x10) != 0;
    const bool has_csize = (p.flg & 0x08) != 0;
    const bool ccheck = (p.flg & 0x04) != 0;
    const std::size_t max_blk = block_max_bytes(p.bd);

    std::uint8_t hdr[15]{0x04, 0x22, 0x4D, 0x18, p.flg, p.bd};
    std::size_t desc_len = 2;
    if (has_csize) {
        put_le64(hdr + 6, data.size());
        desc_len += 8;
    }
    hdr[4 + desc_len] = static_cast<std::uint8_t>((xxh32(ByteSpan(hdr + 4, desc_len), 0) >> 8) & 0xFF);
    if (!sink(ByteSpan(hdr, 4 + desc_len + 1)))
        return false;

    std::unique_ptr<LZ4_stream_t, StreamDeleter> fast_ctx;
    std::unique_ptr<LZ4_streamHC_t, StreamHCDeleter> hc_ctx;
    if (!indep && !data.empty()) {
        if (p.level == 0) {
            fast_ctx.reset(LZ4_createStream());
            if (!fast_ctx)
                return false;
        } else {
            hc_ctx.reset(LZ4_createStreamHC());
            if (!hc_ctx)
                return false;
            LZ4_resetStreamHC_fast(hc_ctx.get(), p.level);
        }
    }

    const std::size_t chunk_cap = std::min(max_blk, data.size());
    Bytes cbuf(chunk_cap ? static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(chunk_cap))) + 8 : 0);
    for (std::size_t off = 0; off < data.size();) {
        const std::size_t slen = std::min(max_blk, data.size() - off);
        const char* src = reinterpret_cast<const char*>(data.data() + off);
        char* dst = reinterpret_cast<char*>(cbuf.data() + 4);
        int csize = 0;
        if (indep) {
            csize =
                p.level == 0
                    ? LZ4_compress_default(src, dst, static_cast<int>(slen), static_cast<int>(slen) - 1)
                    : LZ4_compress_HC(src, dst, static_cast<int>(slen), static_cast<int>(slen) - 1, p.level);
        } else {
            const int cap = LZ4_compressBound(static_cast<int>(slen));
            csize = p.level == 0
                        ? LZ4_compress_fast_continue(fast_ctx.get(), src, dst, static_cast<int>(slen), cap, 1)
                        : LZ4_compress_HC_continue(hc_ctx.get(), src, dst, static_cast<int>(slen), cap);
            if (csize >= static_cast<int>(slen)) {
                csize = 0;
                const std::size_t dict_len = std::min<std::size_t>(off + slen, 64u << 10);
                const char* dict = reinterpret_cast<const char*>(data.data() + (off + slen - dict_len));
                if (p.level == 0)
                    LZ4_loadDict(fast_ctx.get(), dict, static_cast<int>(dict_len));
                else
                    LZ4_loadDictHC(hc_ctx.get(), dict, static_cast<int>(dict_len));
            }
        }
        if (csize > 0 && static_cast<std::size_t>(csize) < slen) {
            const auto ulen = static_cast<std::size_t>(csize);
            put_le32(cbuf.data(), static_cast<std::uint32_t>(ulen));
            std::size_t total = 4 + ulen;
            if (bcheck) {
                put_le32(cbuf.data() + total, xxh32(ByteSpan(cbuf.data() + 4, ulen), 0));
                total += 4;
            }
            if (!sink(ByteSpan(cbuf.data(), total)))
                return false;
        } else {
            std::uint8_t bh[4];
            put_le32(bh, 0x80000000u | static_cast<std::uint32_t>(slen));
            if (!sink(ByteSpan(bh, 4)))
                return false;
            const ByteSpan raw = data.subspan(off, slen);
            if (!sink(raw))
                return false;
            if (bcheck) {
                std::uint8_t bc[4];
                put_le32(bc, xxh32(raw, 0));
                if (!sink(ByteSpan(bc, 4)))
                    return false;
            }
        }
        off += slen;
    }

    std::uint8_t tail[8]{0, 0, 0, 0};
    std::size_t tail_len = 4;
    if (ccheck) {
        put_le32(tail + 4, xxh32(data, 0));
        tail_len += 4;
    }
    return sink(ByteSpan(tail, tail_len));
}

bool reproduces(ByteSpan data, ByteSpan body, const Lz4Params& p, const TransformContext& ctx) {
    std::size_t pos = 0;
    const bool done = run_lz4_frame(data, p, [&](ByteSpan out) {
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
        static constexpr int kLevels[] = {0, 9, 12, 3, 6, 2, 4, 5, 7, 8, 10, 11};
        for (std::size_t pos = 0; pos + 11 <= in_.size() && streams.size() < kMaxStreams;) {
            if (ctx_.expired())
                return;
            const void* m = std::memchr(in_.data() + pos, 0x04, in_.size() - pos);
            if (!m)
                return;
            pos = static_cast<std::size_t>(static_cast<const std::uint8_t*>(m) - in_.data());
            if (pos + 11 > in_.size())
                return;
            std::size_t hdr_len = 0;
            std::uint64_t decl = 0;
            if (!frame_header_ok(in_, pos, hdr_len, decl)) {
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
            if (body.size() >= kMinBody && table_bytes_ + 36 <= kMaxParams) {
                std::vector<int> order;
                if (last_level_)
                    order.push_back(*last_level_);
                for (const int lv : kLevels)
                    if (std::find(order.begin(), order.end(), lv) == order.end())
                        order.push_back(lv);
                bool matched = false;
                for (const int lv : order) {
                    if (ctx_.expired())
                        return;
                    const Lz4Params p{lv, u->flg, u->bd};
                    if (reproduces(u->data, body, p, ctx_)) {
                        last_level_ = lv;
                        table_bytes_ += 36;
                        streams.push_back({pos, body.size(), p, std::move(u->data)});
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

    std::vector<Stream> streams;
    std::size_t unmatched = 0;

private:
    ByteSpan in_;
    const TransformContext& ctx_;
    std::uint64_t budget_ = 0;
    std::size_t table_bytes_ = 8;
    std::optional<int> last_level_;
};

class Lz4Rebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::lz4_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "lz4-rebuild";
            m.display_name = "LZ4 frame reconstruction (lz4 " LZ4_VERSION_STRING ")";
            m.family = "precompression: decompress, then exact re-compress";
            m.library = "lz4 (reference implementation)";
            m.library_version = LZ4_VERSION_STRING;
            m.license = "BSD-2-Clause";
            m.tier = Tier::core;
            m.speed_note = "forward: fast decode plus level check stopping at the first differing block; "
                           "inverse: one LZ4 frame encode per stream";
            m.memory_note = "whole stream in memory: input, residual, and decompressed data";
            m.suitable_for = ".lz4, .tar.lz4, Arrow/SquashFS, and fast-load game or asset LZ4 frames";
            m.decoder_note = "re-runs the pinned lz4 " LZ4_VERSION_STRING
                             " compressor; frame table in docs/format/methods.md";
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
            w.u8(static_cast<std::uint8_t>(s.p.level));
            w.u8(s.p.flg);
            w.u8(s.p.bd);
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
        out.note = std::format("{} LZ4 frame{} rebuilt with lz4 {}: {} compressed bytes, {} decompressed",
                               f.streams.size(), f.streams.size() == 1 ? "" : "s", LZ4_VERSION_STRING, body,
                               data.size());
        if (f.unmatched)
            out.note += std::format("; {} frame{} not reproducible by lz4 {} kept as is", f.unmatched,
                                    f.unmatched == 1 ? "" : "s", LZ4_VERSION_STRING);
        out.params = w.take();
        out.parts.push_back(std::move(residual));
        out.parts.push_back(std::move(data));
        if (starts.size() > 1)
            out.part_boundaries = {{}, std::move(starts)};
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](std::string what) {
            return make_error(ErrorCode::corrupt, "lz4-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], data = parts[1];
        Reader r(params, "lz4-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "frame count"));
        if (count == 0)
            return corrupt("empty frame table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, dp = 0, total_work = 0;
        const std::uint64_t max_total_work = std::max<std::uint64_t>(128ull << 20, data.size() * 16);
        for (std::uint64_t i = 0; i < count; ++i) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint8_t level, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t flg, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t bd, r.u8());
            PACKER_TRY_ASSIGN(const std::uint64_t ulen, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t clen, r.varint());
            const Lz4Params p{level, flg, bd};
            if (!valid_level(p.level) || !valid_header_bytes(p.flg, p.bd))
                return corrupt("invalid LZ4 frame parameters");
            const bool linked_hc = ((p.flg & 0x20u) == 0) && p.level > 0 && ulen > 0;
            const std::uint64_t work_cost = ulen + (linked_hc ? 262144ull : 1024ull);
            if (work_cost > max_total_work - total_work)
                return corrupt("cumulative LZ4 work budget exceeded");
            total_work += work_cost;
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
                run_lz4_frame(data.subspan(static_cast<std::size_t>(dp), static_cast<std::size_t>(ulen)), p,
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

const StreamTransform& lz4_rebuild() {
    static const Lz4Rebuild t;
    return t;
}

Result<Bytes> pinned_lz4_frame(ByteSpan data, int level, std::uint8_t bd, bool linked, bool block_checksum,
                               bool content_size, bool content_checksum) {
    const std::uint8_t flg =
        static_cast<std::uint8_t>(0x40u | (linked ? 0u : 0x20u) | (block_checksum ? 0x10u : 0u) |
                                  (content_size ? 0x08u : 0u) | (content_checksum ? 0x04u : 0u));
    const Lz4Params p{level, flg, bd};
    if (!valid_level(p.level) || !valid_header_bytes(p.flg, p.bd))
        return make_error(ErrorCode::invalid_argument, "invalid LZ4 frame parameters");
    Bytes out;
    if (!run_lz4_frame(data, p, [&](ByteSpan chunk) {
            out.insert(out.end(), chunk.begin(), chunk.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "LZ4 frame encoding failed");
    return out;
}

} // namespace packer::transforms
