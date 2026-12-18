// Brotli stream reconstruction (pinned encoder). Decodes Brotli streams (RFC 7932
// and Large Window Brotli) starting at the beginning of an input stream and
// keeps each concatenated stream that the pinned reference Brotli 1.2.1
// encoder reproduces byte for byte from its decompressed content at the
// header's exact window bits (lgwin 10..30), across qualities 0..11, modes
// GENERIC/TEXT/FONT, and one-shot vs streaming size-hint modes. Method
// version 1 is bound to reference brotli 1.2.1.
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <brotli/decode.h>
#include <brotli/encode.h>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 8;
constexpr std::size_t kMinUnpacked = 32;
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxParams = 65536;
constexpr std::size_t kStreamChunk = 65536;

struct EncoderDeleter {
    void operator()(BrotliEncoderState* s) const noexcept { BrotliEncoderDestroyInstance(s); }
};
struct DecoderDeleter {
    void operator()(BrotliDecoderState* s) const noexcept { BrotliDecoderDestroyInstance(s); }
};

std::string brotli_version_string() {
    const std::uint32_t v = BrotliEncoderVersion();
    return std::format("{}.{}.{}", v >> 24, (v >> 12) & 0xFFFu, v & 0xFFFu);
}

// Reads exact WBITS (10..24 standard, or 10..30 Large Window Brotli) from the
// first 1-2 bytes of a Brotli stream header (EncodeWindowBits / DecodeWindowBits).
bool parse_brotli_header(ByteSpan in, std::uint8_t& lgwin, bool& large_window) {
    if (in.empty())
        return false;
    const std::uint8_t b0 = in[0];
    large_window = false;
    if ((b0 & 1u) == 0) {
        lgwin = 16;
        return true;
    }
    const std::uint8_t n = static_cast<std::uint8_t>((b0 >> 1) & 7u);
    if (n != 0) {
        lgwin = static_cast<std::uint8_t>(17u + n); // 18..24
        return true;
    }
    const std::uint8_t m = static_cast<std::uint8_t>((b0 >> 4) & 7u);
    if (m == 1) {
        if ((b0 >> 7) != 0 || in.size() < 2)
            return false;
        const std::uint8_t w = static_cast<std::uint8_t>(in[1] & 0x3Fu);
        if (w < BROTLI_MIN_WINDOW_BITS || w > BROTLI_LARGE_MAX_WINDOW_BITS)
            return false;
        lgwin = w;
        large_window = true;
        return true;
    }
    if (m != 0) {
        lgwin = static_cast<std::uint8_t>(8u + m); // 10..15
        return lgwin >= BROTLI_MIN_WINDOW_BITS;
    }
    lgwin = 17;
    return true;
}

struct BrotliParams {
    int quality = 11;        // 0..11
    std::uint8_t lgwin = 22; // 10..30
    std::uint8_t mode = 0;   // 0 = GENERIC, 1 = TEXT, 2 = FONT
    bool large_window = false;
    bool streamed =
        false; // false = SIZE_HINT set to ulen (one-shot), true = streamed 64 KiB chunks without SIZE_HINT
    bool operator==(const BrotliParams&) const = default;
};

bool valid_params(const BrotliParams& p) {
    if (p.quality < BROTLI_MIN_QUALITY || p.quality > BROTLI_MAX_QUALITY)
        return false;
    if (p.mode > 2)
        return false;
    if (p.large_window) {
        if (p.quality <= 2)
            return false; // Brotli SanitizeParams disables large_window at quality <= 2
        return p.lgwin >= BROTLI_MIN_WINDOW_BITS && p.lgwin <= BROTLI_LARGE_MAX_WINDOW_BITS;
    }
    return p.lgwin >= BROTLI_MIN_WINDOW_BITS && p.lgwin <= BROTLI_MAX_WINDOW_BITS;
}

struct Unpacked {
    std::size_t body = 0;
    std::uint8_t lgwin = 22;
    bool large_window = false;
    Bytes data;
};

std::optional<Unpacked> decompress_one(ByteSpan in, std::uint64_t max_out, std::uint64_t& produced,
                                       const TransformContext& ctx) {
    std::uint8_t lgwin = 0;
    bool large_window = false;
    if (!parse_brotli_header(in, lgwin, large_window))
        return std::nullopt;
    std::unique_ptr<BrotliDecoderState, DecoderDeleter> dec(
        BrotliDecoderCreateInstance(nullptr, nullptr, nullptr));
    if (!dec)
        return std::nullopt;
    if (large_window && !BrotliDecoderSetParameter(dec.get(), BROTLI_DECODER_PARAM_LARGE_WINDOW, 1u))
        return std::nullopt;

    Unpacked r;
    r.lgwin = lgwin;
    r.large_window = large_window;
    std::size_t avail_in = in.size();
    const std::uint8_t* next_in = in.data();
    std::array<std::uint8_t, kStreamChunk> buf{};
    for (;;) {
        if (ctx.expired()) {
            produced = r.data.size();
            return std::nullopt;
        }
        std::size_t avail_out = buf.size();
        std::uint8_t* next_out = buf.data();
        const BrotliDecoderResult res =
            BrotliDecoderDecompressStream(dec.get(), &avail_in, &next_in, &avail_out, &next_out, nullptr);
        const std::size_t got = buf.size() - avail_out;
        if (got > max_out - r.data.size()) {
            produced = max_out;
            return std::nullopt;
        }
        r.data.insert(r.data.end(), buf.data(), buf.data() + got);
        if (res == BROTLI_DECODER_RESULT_SUCCESS)
            break;
        if (res != BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
            produced = r.data.size();
            return std::nullopt;
        }
    }
    produced = r.data.size();
    r.body = in.size() - avail_in;
    return r;
}

template <typename Sink>
bool run_brotli(ByteSpan data, const BrotliParams& p, Sink&& sink) {
    if (!valid_params(p))
        return false;
    if (!p.streamed && data.empty()) {
        // BrotliEncoderCompress special-cases empty input to 1 byte {0x06} regardless of lgwin,
        // whereas BrotliEncoderCompressStream writes the lgwin header + empty last block.
        if (p.lgwin == 16 && !p.large_window) {
            const std::uint8_t b = 6;
            return sink(ByteSpan(&b, 1));
        }
    }
    std::unique_ptr<BrotliEncoderState, EncoderDeleter> enc(
        BrotliEncoderCreateInstance(nullptr, nullptr, nullptr));
    if (!enc)
        return false;
    if (!BrotliEncoderSetParameter(enc.get(), BROTLI_PARAM_QUALITY, static_cast<std::uint32_t>(p.quality)) ||
        !BrotliEncoderSetParameter(enc.get(), BROTLI_PARAM_LGWIN, static_cast<std::uint32_t>(p.lgwin)) ||
        !BrotliEncoderSetParameter(enc.get(), BROTLI_PARAM_MODE, static_cast<std::uint32_t>(p.mode)))
        return false;
    if (p.large_window && !BrotliEncoderSetParameter(enc.get(), BROTLI_PARAM_LARGE_WINDOW, 1u))
        return false;
    if (!p.streamed) {
        const auto hint = static_cast<std::uint32_t>(std::min<std::size_t>(data.size(), 1u << 30));
        BrotliEncoderSetParameter(enc.get(), BROTLI_PARAM_SIZE_HINT, hint);
    }

    std::array<std::uint8_t, kStreamChunk> buf{};
    std::size_t off = 0;
    while (!BrotliEncoderIsFinished(enc.get())) {
        const std::size_t step = p.streamed ? std::min(kStreamChunk, data.size() - off) : (data.size() - off);
        std::size_t avail_in = step;
        const std::uint8_t* next_in = data.data() + off;
        off += step;
        const BrotliEncoderOperation op =
            (off == data.size()) ? BROTLI_OPERATION_FINISH : BROTLI_OPERATION_PROCESS;
        do {
            std::size_t avail_out = buf.size();
            std::uint8_t* next_out = buf.data();
            if (!BrotliEncoderCompressStream(enc.get(), op, &avail_in, &next_in, &avail_out, &next_out,
                                             nullptr))
                return false;
            const std::size_t got = buf.size() - avail_out;
            if (got && !sink(ByteSpan(buf.data(), got)))
                return false;
        } while (avail_in > 0 || BrotliEncoderHasMoreOutput(enc.get()));
    }
    return true;
}

bool reproduces(ByteSpan data, ByteSpan body, const BrotliParams& p, const TransformContext& ctx) {
    std::size_t pos = 0;
    const bool done = run_brotli(data, p, [&](ByteSpan out) {
        if (ctx.expired())
            return false;
        if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0)
            return false;
        pos += out.size();
        return true;
    });
    return done && pos == body.size();
}

std::uint64_t brotli_window_budget(std::uint64_t total_data) {
    const std::uint64_t scaled = total_data <= (~0ull / 64) ? total_data * 64 : ~0ull;
    return std::max<std::uint64_t>(1ull << 30, scaled);
}

struct Stream {
    std::uint64_t offset = 0, length = 0;
    BrotliParams p;
    Bytes data;
};

class BrotliRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const std::string ver = brotli_version_string();
        static const std::string disp = "Brotli reconstruction (brotli " + ver + ")";
        static const std::string dec_note =
            "re-runs the pinned brotli " + ver + " encoder; stream table in docs/format/methods.md";
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::brotli_rebuild;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "brotli-rebuild";
            m.library_version = ver;
            m.display_name = disp;
            m.family = "precompression: decompress, then exact re-compress";
            m.library = "brotli (reference implementation)";
            m.license = "MIT";
            m.tier = Tier::core;
            m.speed_note = "forward: fast decode plus quality/mode check at the stream's exact window bits; "
                           "inverse: one Brotli encode per stream";
            m.memory_note = "whole stream in memory: input, residual, and decompressed data";
            m.suitable_for = ".br, .tar.br, compressed web assets, and Brotli payloads";
            m.decoder_note = dec_note;
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = true;
            m.stable_public_format = false;
            m.max_input = 512ull << 20;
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

        static constexpr int kQualities[] = {11, 6, 9, 4, 5, 1, 0, 2, 3, 7, 8, 10};
        static constexpr std::uint8_t kModes[] = {0, 1, 2};

        std::vector<Stream> streams;
        std::size_t unmatched = 0;
        std::size_t table_bytes = 8;
        std::uint64_t total_data = 0;
        std::uint64_t total_win = 0;
        std::optional<BrotliParams> last;

        // Brotli has no framing magic, so streams are decoded back-to-back starting at offset 0.
        std::size_t pos = 0;
        while (pos + kMinBody <= input.size() && streams.size() < kMaxStreams) {
            if (ctx.expired())
                break;
            std::uint64_t produced = 0;
            auto u = decompress_one(input.subspan(pos), budget, produced, ctx);
            budget -= std::min(budget, produced);
            if (!u || u->body < kMinBody)
                break;
            const std::uint64_t win_cost = 1ull << std::min<std::uint8_t>(u->lgwin, 30);
            const std::uint64_t new_data = total_data + u->data.size();
            if (u->data.size() < kMinUnpacked || table_bytes + 36 > kMaxParams ||
                win_cost > brotli_window_budget(new_data) - total_win) {
                pos += u->body;
                continue;
            }
            const ByteSpan body = input.subspan(pos, u->body);
            std::vector<BrotliParams> candidates;
            if (last && last->lgwin == u->lgwin && last->large_window == u->large_window)
                candidates.push_back(*last);
            for (const bool streamed : {false, true}) {
                if (streamed && u->data.size() <= kStreamChunk && u->data.size() < (1u << 20)) {
                    // For inputs <= 64 KiB, UpdateSizeHint in BrotliEncoderCompressStream sets size_hint =
                    // data.size(), producing the exact same output as one-shot unless data.size() == 0.
                    continue;
                }
                for (const std::uint8_t mode : kModes) {
                    for (const int q : kQualities) {
                        if ((q == 0 || q == 1) && u->lgwin < 18)
                            continue; // fast qualities clamp header lgwin >= 18
                        if (u->large_window && q <= 2)
                            continue;
                        const BrotliParams cand{q, u->lgwin, mode, u->large_window, streamed};
                        if (std::find(candidates.begin(), candidates.end(), cand) == candidates.end())
                            candidates.push_back(cand);
                    }
                }
            }
            bool matched = false;
            for (const auto& cand : candidates) {
                if (ctx.expired())
                    break;
                if (reproduces(u->data, body, cand, ctx)) {
                    last = cand;
                    total_data = new_data;
                    total_win += win_cost;
                    table_bytes += 36;
                    streams.push_back({pos, body.size(), cand, std::move(u->data)});
                    matched = true;
                    break;
                }
            }
            if (!matched && !ctx.expired())
                ++unmatched;
            pos += u->body;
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
            const auto flags = static_cast<std::uint8_t>(s.p.mode | (s.p.large_window ? 0x04u : 0u) |
                                                         (s.p.streamed ? 0x08u : 0u));
            w.u8(static_cast<std::uint8_t>(s.p.quality));
            w.u8(s.p.lgwin);
            w.u8(flags);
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
            "{} Brotli stream{} rebuilt with brotli {}: {} compressed bytes, {} decompressed", streams.size(),
            streams.size() == 1 ? "" : "s", info().library_version, body_total, data.size());
        if (unmatched)
            out.note += std::format("; {} stream{} not reproducible by brotli {} kept as is", unmatched,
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
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "brotli-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], data = parts[1];
        Reader r(params, "brotli-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "stream count"));
        if (count == 0)
            return corrupt("empty stream table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 512ull << 20)));
        std::uint64_t rp = 0, dp = 0, total_win = 0;
        const std::uint64_t max_total_win = brotli_window_budget(data.size());
        for (std::uint64_t i = 0; i < count; ++i) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint8_t quality, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t lgwin, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t flags, r.u8());
            if ((flags & 0xF0u) != 0)
                return corrupt("reserved Brotli flag bits set");
            const BrotliParams p{static_cast<int>(quality), lgwin, static_cast<std::uint8_t>(flags & 0x03u),
                                 (flags & 0x04u) != 0, (flags & 0x08u) != 0};
            if (!valid_params(p))
                return corrupt("invalid Brotli stream parameters");
            const std::uint64_t win_cost = 1ull << std::min<std::uint8_t>(lgwin, 30);
            if (win_cost > max_total_win - total_win)
                return make_error(ErrorCode::limit_exceeded,
                                  "brotli-rebuild: cumulative Brotli window budget exceeded");
            total_win += win_cost;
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
                run_brotli(data.subspan(static_cast<std::size_t>(dp), static_cast<std::size_t>(ulen)), p,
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

const StreamTransform& brotli_rebuild() {
    static const BrotliRebuild t;
    return t;
}

Result<Bytes> pinned_brotli_stream(ByteSpan data, int quality, std::uint8_t lgwin, std::uint8_t mode,
                                   bool large_window, bool streamed) {
    const BrotliParams p{quality, lgwin, mode, large_window || lgwin > BROTLI_MAX_WINDOW_BITS, streamed};
    if (!valid_params(p))
        return make_error(ErrorCode::invalid_argument, "invalid Brotli stream parameters");
    Bytes out;
    if (!run_brotli(data, p, [&](ByteSpan chunk) {
            out.insert(out.end(), chunk.begin(), chunk.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "Brotli stream encoding failed");
    return out;
}

} // namespace packer::transforms
