// XZ stream reconstruction (Section 2.8, D-0085). Finds .xz streams (6-byte
// header magic FD 37 7A 58 5A 00 plus CRC32-verified stream flags) anywhere in
// a file and keeps each stream that the pinned liblzma 5.8.4 re-creates byte
// for byte with `lzma_easy_encoder` at presets 0..9 (normal or extreme) and
// the stream header's check type (NONE, CRC32, CRC64, SHA256). Because the .xz
// Block Header carries the LZMA2 dictionary-size property byte at the start of
// the stream, non-matching presets fail within the first ~24 bytes without
// running match finding. Method version 1 is bound to liblzma 5.8.4.
#include "transforms/transforms.hpp"

#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"

#include <lzma.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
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

constexpr std::uint8_t kMagic[6] = {0xFD, '7', 'z', 'X', 'Z', 0x00};

std::uint32_t le32(const std::uint8_t* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) |
           (std::uint32_t{p[3]} << 24);
}

bool valid_check(std::uint8_t c) {
    return c == LZMA_CHECK_NONE || c == LZMA_CHECK_CRC32 || c == LZMA_CHECK_CRC64 || c == LZMA_CHECK_SHA256;
}

bool valid_preset_code(std::uint8_t code) { return (code & 0x7Fu) <= 9; }

std::uint32_t to_lzma_preset(std::uint8_t code) {
    return static_cast<std::uint32_t>(code & 0x7Fu) | ((code & 0x80u) ? LZMA_PRESET_EXTREME : 0u);
}

bool stream_header(ByteSpan in, std::size_t pos) {
    if (in.size() - pos < 24) return false;
    if (std::memcmp(in.data() + pos, kMagic, 6) != 0) return false;
    if (in[pos + 6] != 0 || (in[pos + 7] & 0xF0) != 0 || !valid_check(in[pos + 7] & 0x0F)) return false;
    return lzma_crc32(in.data() + pos + 6, 2, 0) == le32(in.data() + pos + 8);
}

struct Stream {
    std::uint64_t offset = 0, length = 0;
    std::uint8_t preset_code = 6;
    std::uint8_t check = LZMA_CHECK_CRC64;
    Bytes data;
};

struct Unpacked {
    std::size_t body = 0;
    std::uint8_t check = 0;
    Bytes data;
};

std::optional<Unpacked> decompress_one(ByteSpan in, std::uint64_t max_out, std::uint64_t& produced) {
    if (!stream_header(in, 0)) return std::nullopt;
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_stream_decoder(&s, kMaxDecoderMem, 0) != LZMA_OK) return std::nullopt;
    Unpacked r;
    r.check = in[7] & 0x0F;
    std::array<std::uint8_t, kChunk> buf;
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
        if (ret != LZMA_OK) break;
        if (got == 0 && s.avail_in == in_before && fed == in.size()) break; // truncated
    }
    const std::size_t left = s.avail_in;
    produced = r.data.size();
    lzma_end(&s);
    if (ret != LZMA_STREAM_END) return std::nullopt;
    r.body = fed - left;
    return r;
}

template <typename Sink>
bool run_xz(ByteSpan data, std::uint8_t preset_code, std::uint8_t check, Sink&& sink) {
    if (!valid_preset_code(preset_code) || !valid_check(check)) return false;
    lzma_stream s = LZMA_STREAM_INIT;
    if (lzma_easy_encoder(&s, to_lzma_preset(preset_code), static_cast<lzma_check>(check)) != LZMA_OK) return false;
    std::array<std::uint8_t, kChunk> buf;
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
        if (ret != LZMA_OK && ret != LZMA_STREAM_END) break;
        if (got && !sink(ByteSpan(buf.data(), got))) break;
        if (ret == LZMA_STREAM_END) {
            ok = true;
            break;
        }
    }
    lzma_end(&s);
    return ok;
}

bool reproduces(ByteSpan data, ByteSpan body, std::uint8_t preset_code, std::uint8_t check,
                const std::stop_token& stop) {
    std::size_t pos = 0;
    const bool done = run_xz(data, preset_code, check, [&](ByteSpan out) {
        if (stop.stop_requested()) return false;
        if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0) return false;
        pos += out.size();
        return true;
    });
    return done && pos == body.size();
}

class Finder {
public:
    Finder(ByteSpan in, const TransformContext& ctx) : in_(in), stop_(ctx.stop) {
        budget_ = ctx.max_expansion > in.size() ? ctx.max_expansion - in.size() : (ctx.max_expansion ? 0 : ~0ull);
    }

    void run() {
        static constexpr std::uint8_t kOrder[] = {6,        9,        6 | 0x80, 9 | 0x80, 0,        1,        2,
                                                  3,        4,        5,        7,        8,        0 | 0x80, 1 | 0x80,
                                                  2 | 0x80, 3 | 0x80, 4 | 0x80, 5 | 0x80, 7 | 0x80, 8 | 0x80};
        for (std::size_t pos = 0; pos + 24 <= in_.size() && streams.size() < kMaxStreams;) {
            if (stop_.stop_requested()) return;
            const void* m = std::memchr(in_.data() + pos, 0xFD, in_.size() - pos);
            if (!m) return;
            pos = static_cast<std::size_t>(static_cast<const std::uint8_t*>(m) - in_.data());
            if (pos + 24 > in_.size()) return;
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
            if (body.size() >= kMinBody && table_bytes_ + 36 <= kMaxParams) {
                std::vector<std::uint8_t> codes;
                if (last_preset_) codes.push_back(*last_preset_);
                for (const std::uint8_t c : kOrder)
                    if (std::find(codes.begin(), codes.end(), c) == codes.end()) codes.push_back(c);
                bool matched = false;
                for (const std::uint8_t code : codes) {
                    if (stop_.stop_requested()) return;
                    if (reproduces(u->data, body, code, u->check, stop_)) {
                        last_preset_ = code;
                        table_bytes_ += 36;
                        streams.push_back({pos, body.size(), code, u->check, std::move(u->data)});
                        matched = true;
                        break;
                    }
                }
                if (!matched && !stop_.stop_requested()) ++unmatched;
            }
            pos += u->body;
        }
    }

    std::vector<Stream> streams;
    std::size_t unmatched = 0;

private:
    ByteSpan in_;
    std::stop_token stop_;
    std::uint64_t budget_ = 0;
    std::size_t table_bytes_ = 8;
    std::optional<std::uint8_t> last_preset_;
};

class XzRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::xz_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "xz-rebuild";
            m.display_name = "XZ reconstruction (liblzma " LZMA_VERSION_STRING ")";
            m.family = "precompression: decompress, then exact re-compress";
            m.library = "liblzma (XZ Utils)";
            m.library_version = LZMA_VERSION_STRING;
            m.license = "0BSD";
            m.tier = Tier::core;
            m.speed_note = "forward: decompress plus preset check stopping at the block header or first differing "
                           "chunk; inverse: one xz encode per stream";
            m.memory_note = "whole stream in memory: input, residual, and decompressed data (decoder capped at 256 MiB)";
            m.suitable_for = ".xz, .tar.xz, .deb packages, ZIP method 95, and embedded xz payloads";
            m.decoder_note = "re-runs the pinned liblzma " LZMA_VERSION_STRING " encoder; stream table in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = true;
            m.stable_public_format = false;
            m.max_input = 2ull << 30;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input, const TransformContext& ctx) const override {
        if (input.size() > info().max_input) return std::optional<TransformOutput>{};
        Finder f(input, ctx);
        f.run();
        if (ctx.stop.stop_requested()) return make_error(ErrorCode::cancelled, "cancelled");
        if (f.streams.empty()) return std::optional<TransformOutput>{};
        TransformOutput out;
        Writer w;
        w.varint(f.streams.size());
        Bytes residual, data;
        std::vector<std::uint64_t> starts;
        std::uint64_t at = 0, body = 0;
        for (const auto& s : f.streams) {
            starts.push_back(data.size());
            w.u8(s.preset_code);
            w.u8(s.check);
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
        if (starts.size() > 1) out.part_boundaries = {{}, std::move(starts)};
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](std::string what) { return make_error(ErrorCode::corrupt, "xz-rebuild: " + what); };
        if (parts.size() != 2) return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], data = parts[1];
        Reader r(params, "xz-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0) return corrupt("empty stream table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, dp = 0;
        for (std::uint64_t i = 0; i < count; ++i) {
            if (ctx.stop.stop_requested()) return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint8_t preset_code, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t check, r.u8());
            PACKER_TRY_ASSIGN(const std::uint64_t ulen, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t clen, r.varint());
            if (!valid_preset_code(preset_code) || !valid_check(check)) return corrupt("invalid xz parameters");
            if (gap > residual.size() - rp) return corrupt("residual gap out of range");
            if (ulen > data.size() - dp) return corrupt("decompressed length out of range");
            if (clen == 0 || gap > expected_size - out.size() || clen > expected_size - out.size() - gap)
                return corrupt("rebuilt size exceeds the recorded size");
            out.insert(out.end(), residual.begin() + static_cast<std::ptrdiff_t>(rp),
                       residual.begin() + static_cast<std::ptrdiff_t>(rp + gap));
            rp += gap;
            std::uint64_t written = 0;
            const bool ok =
                run_xz(data.subspan(static_cast<std::size_t>(dp), static_cast<std::size_t>(ulen)), preset_code, check,
                       [&](ByteSpan chunk) {
                           if (ctx.stop.stop_requested() || chunk.size() > clen - written) return false;
                           out.insert(out.end(), chunk.begin(), chunk.end());
                           written += chunk.size();
                           return true;
                       });
            if (ctx.stop.stop_requested()) return make_error(ErrorCode::cancelled, "cancelled");
            if (!ok || written != clen) return corrupt("re-compressed size differs from the recorded length");
            dp += ulen;
        }
        PACKER_TRY_STATUS(r.expect_end());
        if (dp != data.size()) return corrupt("unused bytes in the decompressed part");
        const std::uint64_t tail = residual.size() - rp;
        if (tail != expected_size - out.size()) return corrupt("output size differs from the recorded size");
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
    const std::uint8_t code = static_cast<std::uint8_t>(preset | (extreme ? 0x80 : 0));
    Bytes out;
    if (!run_xz(data, code, check, [&](ByteSpan chunk) {
            out.insert(out.end(), chunk.begin(), chunk.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "xz stream encoding failed");
    return out;
}

} // namespace packer::transforms
