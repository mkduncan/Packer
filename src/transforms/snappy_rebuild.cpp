// Snappy framed stream reconstruction (Section 2.8). Finds Snappy framed
// streams (10-byte stream identifier chunk FF 06 00 00 "sNaPpY" followed by
// CRC-32C-verified compressed 0x00 and uncompressed 0x01 chunks) anywhere in a
// file and keeps each stream whose compressed chunks match the pinned snappy
// 1.3.1 encoder at level 1 or level 2. Method version 1 is bound to snappy
// 1.3.1.
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <optional>
#include <snappy.h>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 32;
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxChunksPerStream = 16384;
constexpr std::size_t kMaxParams = 65536;
constexpr std::size_t kSnappyChunkMax = 65536; // Snappy framing spec maximum uncompressed bytes per chunk

constexpr std::uint8_t kStreamId[10] = {0xFF, 0x06, 0x00, 0x00, 's', 'N', 'a', 'P', 'p', 'Y'};

std::string snappy_version_string() {
    return std::format("{}.{}.{}", SNAPPY_MAJOR, SNAPPY_MINOR, SNAPPY_PATCHLEVEL);
}

std::uint32_t le24(const std::uint8_t* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16);
}

std::uint32_t le32(const std::uint8_t* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
           (std::uint32_t{p[3]} << 24);
}

void put_le24(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
    p[2] = static_cast<std::uint8_t>(v >> 16);
}

void put_le32(std::uint8_t* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

// Castagnoli CRC-32C (polynomial 0x82F63B78) + Snappy framing mask.
constexpr std::array<std::uint32_t, 256> kCrc32cTable = [] {
    std::array<std::uint32_t, 256> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k)
            c = (c & 1u) ? (0x82F63B78u ^ (c >> 1)) : (c >> 1);
        t[i] = c;
    }
    return t;
}();

std::uint32_t masked_crc32c(ByteSpan data) noexcept {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const std::uint8_t b : data)
        crc = kCrc32cTable[(crc ^ b) & 0xFFu] ^ (crc >> 8);
    crc ^= 0xFFFFFFFFu;
    return ((crc >> 15) | (crc << 17)) + 0xA282EAD8u;
}

struct ChunkSpec {
    std::uint8_t mode = 1; // 0 = raw (0x01), 1 = compressed level 1, 2 = compressed level 2
    std::uint32_t ulen = 0;
};

// Encoding of SnappyStreamParams::flags:
// - 0x01: uniform 64 KiB chunks at level 1, emitting 0x00 when csize < ulen else 0x01
// - 0x02: uniform 64 KiB chunks at level 2, emitting 0x00 when csize < ulen else 0x01
// - 0x41: uniform 64 KiB chunks at level 1, always emitting 0x00
// - 0x42: uniform 64 KiB chunks at level 2, always emitting 0x00
// - 0x80: explicit chunk table follows (`varint chunk_count`, then `(u8 mode, varint ulen)` per chunk)
struct SnappyStream {
    std::uint64_t offset = 0, length = 0;
    std::uint8_t flags = 0x01;
    std::vector<ChunkSpec> chunks;
    Bytes data;
};

template <typename Sink>
bool emit_chunk(ByteSpan plain, std::uint8_t mode, Bytes& scratch, Sink&& sink) {
    if (plain.size() > kSnappyChunkMax)
        return false;
    const std::uint32_t mcrc = masked_crc32c(plain);
    if (mode == 0) {
        std::uint8_t hdr[8];
        hdr[0] = 0x01;
        put_le24(hdr + 1, static_cast<std::uint32_t>(4 + plain.size()));
        put_le32(hdr + 4, mcrc);
        return sink(ByteSpan(hdr, 8)) && sink(plain);
    }
    if (mode != 1 && mode != 2)
        return false;
    const std::size_t max_c = snappy::MaxCompressedLength(plain.size());
    if (scratch.size() < 8 + max_c)
        scratch.resize(8 + max_c);
    std::size_t clen = 0;
    snappy::RawCompress(reinterpret_cast<const char*>(plain.data()), plain.size(),
                        reinterpret_cast<char*>(scratch.data() + 8), &clen, snappy::CompressionOptions{mode});
    if (clen == 0 || clen > 0xFFFFFFu - 4u)
        return false;
    scratch[0] = 0x00;
    put_le24(scratch.data() + 1, static_cast<std::uint32_t>(4 + clen));
    put_le32(scratch.data() + 4, mcrc);
    return sink(ByteSpan(scratch.data(), 8 + clen));
}

template <typename Sink>
bool run_snappy_framed(ByteSpan data, std::uint8_t flags, std::span<const ChunkSpec> chunks, Sink&& sink) {
    if (!sink(ByteSpan(kStreamId, sizeof kStreamId)))
        return false;
    Bytes scratch;
    if (flags == 0x80u) {
        std::size_t off = 0;
        for (const auto& c : chunks) {
            if (c.ulen > kSnappyChunkMax || c.ulen > data.size() - off)
                return false;
            if (!emit_chunk(data.subspan(off, c.ulen), c.mode, scratch, sink))
                return false;
            off += c.ulen;
        }
        return off == data.size();
    }
    const int level = flags & 0x0Fu;
    const bool always_compressed = (flags & 0x40u) != 0;
    if ((flags & 0xB0u) != 0 || (level != 1 && level != 2))
        return false;
    for (std::size_t off = 0; off < data.size();) {
        const std::size_t slen = std::min(kSnappyChunkMax, data.size() - off);
        const ByteSpan plain = data.subspan(off, slen);
        const std::size_t max_c = snappy::MaxCompressedLength(slen);
        if (scratch.size() < 8 + max_c)
            scratch.resize(8 + max_c);
        std::size_t clen = 0;
        snappy::RawCompress(reinterpret_cast<const char*>(plain.data()), slen,
                            reinterpret_cast<char*>(scratch.data() + 8), &clen,
                            snappy::CompressionOptions{level});
        if (clen == 0)
            return false;
        const std::uint32_t mcrc = masked_crc32c(plain);
        if (always_compressed || clen < slen) {
            scratch[0] = 0x00;
            put_le24(scratch.data() + 1, static_cast<std::uint32_t>(4 + clen));
            put_le32(scratch.data() + 4, mcrc);
            if (!sink(ByteSpan(scratch.data(), 8 + clen)))
                return false;
        } else {
            std::uint8_t hdr[8];
            hdr[0] = 0x01;
            put_le24(hdr + 1, static_cast<std::uint32_t>(4 + slen));
            put_le32(hdr + 4, mcrc);
            if (!sink(ByteSpan(hdr, 8)) || !sink(plain))
                return false;
        }
        off += slen;
    }
    return true;
}

bool matches_compact(ByteSpan data, ByteSpan body, std::uint8_t flags, const TransformContext& ctx) {
    std::size_t pos = 0;
    const bool ok = run_snappy_framed(data, flags, {}, [&](ByteSpan out) {
        if (ctx.expired())
            return false;
        if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0)
            return false;
        pos += out.size();
        return true;
    });
    return ok && pos == body.size();
}

class SnappyRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const std::string ver = snappy_version_string();
        static const std::string disp = "Snappy framed reconstruction (snappy " + ver + ")";
        static const std::string dec_note =
            "re-runs the pinned snappy " + ver + " compressor; stream table in docs/format/methods.md";
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::snappy_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "snappy-rebuild";
            m.library_version = ver;
            m.display_name = disp;
            m.family = "precompression: decompress, then exact re-compress";
            m.library = "snappy";
            m.license = "BSD-3-Clause";
            m.tier = Tier::core;
            m.speed_note =
                "forward: fast chunk decode + CRC-32C check + level 1/2 verify; inverse: one Snappy encode";
            m.memory_note = "whole stream in memory: input, residual, and decompressed data";
            m.suitable_for =
                ".sz / .snappy framed streams, database/analytics exports, and embedded Snappy payloads";
            m.decoder_note = dec_note;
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
        std::uint64_t budget = ctx.max_expansion > input.size() ? ctx.max_expansion - input.size()
                                                                : (ctx.max_expansion ? 0 : ~0ull);

        std::vector<SnappyStream> streams;
        std::size_t unmatched = 0;
        std::size_t table_bytes = 8;
        Bytes plain_buf(kSnappyChunkMax);
        Bytes comp_buf(snappy::MaxCompressedLength(kSnappyChunkMax));

        for (std::size_t pos = 0; pos + 18 <= input.size() && streams.size() < kMaxStreams;) {
            if (ctx.expired())
                break;
            const void* m = std::memchr(input.data() + pos, 0xFF, input.size() - pos);
            if (!m)
                break;
            pos = static_cast<std::size_t>(static_cast<const std::uint8_t*>(m) - input.data());
            if (pos + 18 > input.size())
                break;
            if (std::memcmp(input.data() + pos, kStreamId, sizeof kStreamId) != 0) {
                ++pos;
                continue;
            }

            std::size_t cur = pos + sizeof kStreamId;
            std::vector<ChunkSpec> chunks;
            Bytes unpacked;
            bool reproducible = true;
            while (cur + 4 <= input.size() && chunks.size() < kMaxChunksPerStream) {
                if (ctx.expired()) {
                    reproducible = false;
                    break;
                }
                const std::uint8_t ctype = input[cur];
                const std::size_t clen = le24(input.data() + cur + 1);
                if (ctype != 0x00 && ctype != 0x01)
                    break; // stop at next stream id or non-Snappy tail
                if (clen < 4 || cur + 4 + clen > input.size())
                    break;
                const std::uint32_t expected_crc = le32(input.data() + cur + 4);
                const ByteSpan payload = input.subspan(cur + 8, clen - 4);
                if (ctype == 0x01) {
                    if (payload.size() > kSnappyChunkMax || masked_crc32c(payload) != expected_crc)
                        break;
                    if (payload.size() > budget) {
                        budget = 0;
                        reproducible = false;
                        break;
                    }
                    budget -= payload.size();
                    unpacked.insert(unpacked.end(), payload.begin(), payload.end());
                    chunks.push_back({0, static_cast<std::uint32_t>(payload.size())});
                    cur += 4 + clen;
                } else {
                    std::size_t ulen = 0;
                    if (!snappy::GetUncompressedLength(reinterpret_cast<const char*>(payload.data()),
                                                       payload.size(), &ulen) ||
                        ulen > kSnappyChunkMax)
                        break;
                    if (ulen > budget) {
                        budget = 0;
                        reproducible = false;
                        break;
                    }
                    if (!snappy::RawUncompress(reinterpret_cast<const char*>(payload.data()), payload.size(),
                                               reinterpret_cast<char*>(plain_buf.data())))
                        break;
                    budget -= ulen;
                    const ByteSpan plain(plain_buf.data(), ulen);
                    if (masked_crc32c(plain) != expected_crc)
                        break;

                    std::uint8_t matched_lv = 0;
                    for (const int lv : {1, 2}) {
                        std::size_t got = 0;
                        snappy::RawCompress(reinterpret_cast<const char*>(plain.data()), ulen,
                                            reinterpret_cast<char*>(comp_buf.data()), &got,
                                            snappy::CompressionOptions{lv});
                        if (got == payload.size() && std::memcmp(comp_buf.data(), payload.data(), got) == 0) {
                            matched_lv = static_cast<std::uint8_t>(lv);
                            break;
                        }
                    }
                    cur += 4 + clen;
                    if (matched_lv == 0) {
                        reproducible = false;
                        break;
                    }
                    unpacked.insert(unpacked.end(), plain.begin(), plain.end());
                    chunks.push_back({matched_lv, static_cast<std::uint32_t>(ulen)});
                }
            }

            const std::size_t body_len = cur - pos;
            if (chunks.empty() || body_len < kMinBody) {
                pos = std::max(pos + 1, cur);
                continue;
            }
            if (!reproducible) {
                if (!ctx.expired())
                    ++unmatched;
                pos = cur;
                continue;
            }

            const ByteSpan body = input.subspan(pos, body_len);
            std::uint8_t chosen_flags = 0x80u;
            for (const std::uint8_t fl :
                 {std::uint8_t{0x01}, std::uint8_t{0x02}, std::uint8_t{0x41}, std::uint8_t{0x42}}) {
                if (matches_compact(unpacked, body, fl, ctx)) {
                    chosen_flags = fl;
                    chunks.clear();
                    break;
                }
            }
            const std::size_t entry_cost = 32 + (chosen_flags == 0x80u ? 6 + 5 * chunks.size() : 0);
            if (table_bytes + entry_cost <= kMaxParams) {
                table_bytes += entry_cost;
                streams.push_back({pos, body_len, chosen_flags, std::move(chunks), std::move(unpacked)});
            }
            pos = cur;
        }

        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        if (streams.empty())
            return std::optional<TransformOutput>{};

        TransformOutput out;
        Writer w;
        w.varint(streams.size());
        Bytes residual, data;
        std::vector<std::uint64_t> starts;
        std::uint64_t at = 0, body_total = 0;
        for (const auto& s : streams) {
            starts.push_back(data.size());
            w.u8(s.flags);
            if (s.flags == 0x80u) {
                w.varint(s.chunks.size());
                for (const auto& c : s.chunks) {
                    w.u8(c.mode);
                    w.varint(c.ulen);
                }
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
            "{} Snappy framed stream{} rebuilt with snappy {}: {} compressed bytes, {} decompressed",
            streams.size(), streams.size() == 1 ? "" : "s", info().library_version, body_total, data.size());
        if (unmatched)
            out.note += std::format("; {} stream{} not reproducible by snappy {} kept as is", unmatched,
                                    unmatched == 1 ? "" : "s", info().library_version);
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
            return make_error(ErrorCode::corrupt, "snappy-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], data = parts[1];
        Reader r(params, "snappy-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0)
            return corrupt("empty stream table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, dp = 0;
        for (std::uint64_t i = 0; i < count; ++i) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint8_t flags, r.u8());
            std::vector<ChunkSpec> chunks;
            std::uint64_t chunk_sum = 0;
            if (flags == 0x80u) {
                PACKER_TRY_ASSIGN(const std::uint64_t ccount,
                                  r.varint_max(kMaxChunksPerStream, "chunk count"));
                if (ccount == 0)
                    return corrupt("empty Snappy chunk table");
                chunks.reserve(static_cast<std::size_t>(ccount));
                for (std::uint64_t k = 0; k < ccount; ++k) {
                    PACKER_TRY_ASSIGN(const std::uint8_t cmode, r.u8());
                    if (cmode > 2)
                        return corrupt("invalid Snappy chunk mode");
                    PACKER_TRY_ASSIGN(const std::uint64_t culen,
                                      r.varint_max(kSnappyChunkMax, "chunk length"));
                    chunk_sum += culen;
                    chunks.push_back({cmode, static_cast<std::uint32_t>(culen)});
                }
            } else if (flags != 0x01u && flags != 0x02u && flags != 0x41u && flags != 0x42u) {
                return corrupt("invalid Snappy stream flags");
            }
            PACKER_TRY_ASSIGN(const std::uint64_t ulen, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t clen, r.varint());
            if (flags == 0x80u && chunk_sum != ulen)
                return corrupt("Snappy chunk lengths do not sum to stream length");
            if (gap > residual.size() - rp)
                return corrupt("residual gap out of range");
            if (ulen > data.size() - dp)
                return corrupt("decompressed length out of range");
            if (clen < sizeof kStreamId || gap > expected_size - out.size() ||
                clen > expected_size - out.size() - gap)
                return corrupt("rebuilt size exceeds the recorded size");
            out.insert(out.end(), residual.begin() + static_cast<std::ptrdiff_t>(rp),
                       residual.begin() + static_cast<std::ptrdiff_t>(rp + gap));
            rp += gap;
            std::uint64_t written = 0;
            const bool ok =
                run_snappy_framed(data.subspan(static_cast<std::size_t>(dp), static_cast<std::size_t>(ulen)),
                                  flags, chunks, [&](ByteSpan chunk) {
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

const StreamTransform& snappy_rebuild() {
    static const SnappyRebuild t;
    return t;
}

Result<Bytes> pinned_snappy_framed(ByteSpan data, int level, bool always_compressed) {
    if (level != 1 && level != 2)
        return make_error(ErrorCode::invalid_argument, "invalid Snappy compression level");
    const auto flags = static_cast<std::uint8_t>(level | (always_compressed ? 0x40 : 0));
    Bytes out;
    if (!run_snappy_framed(data, flags, {}, [&](ByteSpan chunk) {
            out.insert(out.end(), chunk.begin(), chunk.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "Snappy framed encoding failed");
    return out;
}

} // namespace packer::transforms
