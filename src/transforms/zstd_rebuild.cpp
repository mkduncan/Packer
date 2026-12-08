// Zstandard frame reconstruction (D-0085). Finds Zstandard frames
// (RFC 8878 magic 0xFD2FB528, without an external dictionary) anywhere in a
// file and keeps each frame that the pinned zstd 1.6.0 re-creates byte for
// byte from its decompressed content with the frame header's content-size and
// checksum flags at some compression level (1..22). The derived stream's parts
// are the residual and the concatenated decompressed data; its parameters are
// the frame table (docs/format/methods.md). Method version 1 is bound to
// zstd 1.6.0.
#include "core/checked.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <format>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <vector>
#include <zstd.h>

namespace packer::transforms {
namespace {

constexpr std::size_t kMinBody = 64;
constexpr std::size_t kMaxStreams = 4096;
constexpr std::size_t kMaxParams = 65536;
constexpr std::size_t kChunk = 65536;
constexpr std::uint64_t kMaxWindow = 512ull << 20;

struct CCtxDeleter {
    void operator()(ZSTD_CCtx* c) const noexcept { ZSTD_freeCCtx(c); }
};
struct DCtxDeleter {
    void operator()(ZSTD_DCtx* d) const noexcept { ZSTD_freeDCtx(d); }
};

enum : std::uint8_t {
    f_checksum = 1 << 0,
    f_content_size = 1 << 1,
    f_one_shot = 1 << 2,    // ZSTD_compress2 (single-pass) vs streaming without pledged size
    f_custom_wlog = 1 << 3, // v2: explicit window_log byte follows `flags`
    f_ldm = 1 << 4,         // v2: ZSTD_c_enableLongDistanceMatching = 1
    f_known_v1_mask = f_checksum | f_content_size | f_one_shot,
    f_known_v2_mask = f_known_v1_mask | f_custom_wlog | f_ldm,
};

struct ZstdParams {
    int level = 3;
    std::uint8_t flags = f_content_size | f_one_shot;
    std::uint8_t window_log = 0; // 10..29 when f_custom_wlog is set, else 0
    bool operator==(const ZstdParams&) const = default;
};

bool valid_params(const ZstdParams& p, std::uint16_t method_version = 3) {
    if (method_version == 0 || method_version > 3)
        return false;
    const std::uint8_t mask = method_version == 1 ? f_known_v1_mask : f_known_v2_mask;
    if (p.level < 1 || p.level > 22 || (p.flags & ~mask) != 0)
        return false;
    if ((p.flags & f_one_shot) != 0 && (p.flags & f_content_size) == 0)
        return false;
    if (p.flags & f_custom_wlog)
        return p.window_log >= 10 && p.window_log <= 29;
    return p.window_log == 0;
}

struct Stream {
    std::uint64_t offset = 0, length = 0;
    ZstdParams p;
    Bytes data;
};

struct Unpacked {
    std::size_t body = 0;
    std::uint8_t hdr_flags = 0;
    std::uint8_t hdr_wlog = 0;
    Bytes data;
};

bool frame_magic(ByteSpan in, std::size_t pos) {
    return in.size() - pos >= 8 && in[pos] == 0x28 && in[pos + 1] == 0xB5 && in[pos + 2] == 0x2F &&
           in[pos + 3] == 0xFD && (in[pos + 4] & 0x0B) == 0; // reserved bit clear, no dictID
}

std::optional<Unpacked> decompress_one(ByteSpan in, std::uint64_t max_out, std::uint64_t& produced) {
    ZSTD_FrameHeader zfh{};
    const std::size_t hr =
        ZSTD_getFrameHeader(&zfh, in.data(), std::min<std::size_t>(in.size(), ZSTD_FRAMEHEADERSIZE_MAX));
    if (hr != 0 || zfh.frameType != ZSTD_frame || zfh.dictID != 0 || zfh.windowSize > kMaxWindow)
        return std::nullopt;
    if (zfh.frameContentSize != ZSTD_CONTENTSIZE_UNKNOWN && zfh.frameContentSize > max_out)
        return std::nullopt;

    std::unique_ptr<ZSTD_DCtx, DCtxDeleter> d(ZSTD_createDCtx());
    if (!d)
        return std::nullopt;
    (void)ZSTD_DCtx_setParameter(d.get(), ZSTD_d_windowLogMax, 29);

    Unpacked r;
    const std::uint8_t fhd = in[4];
    const bool has_fcs = (fhd >> 6) != 0 || ((fhd >> 5) & 1) != 0;
    r.hdr_flags =
        static_cast<std::uint8_t>((zfh.checksumFlag ? f_checksum : 0) | (has_fcs ? f_content_size : 0));
    if (zfh.windowSize >= (1ull << 10) && zfh.windowSize <= (1ull << 29))
        r.hdr_wlog = static_cast<std::uint8_t>(std::bit_width(zfh.windowSize - 1));
    if (zfh.frameContentSize != ZSTD_CONTENTSIZE_UNKNOWN)
        r.data.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(zfh.frameContentSize, 16u << 20)));

    std::array<std::uint8_t, kChunk> buf;
    ZSTD_inBuffer ib{in.data(), in.size(), 0};
    std::size_t ret = 1;
    while (ret != 0) {
        const std::size_t in_before = ib.pos;
        ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
        ret = ZSTD_decompressStream(d.get(), &ob, &ib);
        if (ZSTD_isError(ret)) {
            produced = r.data.size();
            return std::nullopt;
        }
        if (ob.pos > max_out - r.data.size()) {
            produced = max_out;
            return std::nullopt;
        }
        r.data.insert(r.data.end(), buf.data(), buf.data() + ob.pos);
        if (ret != 0 && ib.pos == in_before && ob.pos == 0) {
            produced = r.data.size();
            return std::nullopt; // truncated frame
        }
    }
    produced = r.data.size();
    r.body = ib.pos;
    return r;
}

template <typename Sink>
bool run_zstd(ByteSpan data, const ZstdParams& p, Sink&& sink) {
    if (!valid_params(p))
        return false;
    std::unique_ptr<ZSTD_CCtx, CCtxDeleter> c(ZSTD_createCCtx());
    if (!c)
        return false;
    if (ZSTD_isError(ZSTD_CCtx_setParameter(c.get(), ZSTD_c_compressionLevel, p.level)))
        return false;
    if ((p.flags & f_custom_wlog) &&
        ZSTD_isError(ZSTD_CCtx_setParameter(c.get(), ZSTD_c_windowLog, static_cast<int>(p.window_log))))
        return false;
    if ((p.flags & f_ldm) &&
        ZSTD_isError(ZSTD_CCtx_setParameter(c.get(), ZSTD_c_enableLongDistanceMatching, 1)))
        return false;
    if (ZSTD_isError(ZSTD_CCtx_setParameter(c.get(), ZSTD_c_checksumFlag, (p.flags & f_checksum) ? 1 : 0)))
        return false;
    if (ZSTD_isError(
            ZSTD_CCtx_setParameter(c.get(), ZSTD_c_contentSizeFlag, (p.flags & f_content_size) ? 1 : 0)))
        return false;
    if (p.flags & (f_one_shot | f_content_size)) {
        if (ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(c.get(), data.size())))
            return false;
    }

    std::array<std::uint8_t, kChunk> buf;
    ZSTD_inBuffer ib{data.data(), data.size(), 0};
    for (;;) {
        ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
        const ZSTD_EndDirective mode =
            ((p.flags & f_one_shot) || ib.pos == ib.size) ? ZSTD_e_end : ZSTD_e_continue;
        // Feed in 128 KiB steps when streaming without one-shot pledged mode,
        // matching ZSTD_compressStream / CLI streaming chunking; one-shot feeds all at once.
        ZSTD_inBuffer step = ib;
        if (!(p.flags & f_one_shot) && step.size - step.pos > (128u << 10))
            step.size = step.pos + (128u << 10);
        const ZSTD_EndDirective step_mode = (step.size == ib.size) ? ZSTD_e_end : mode;
        const std::size_t rem = ZSTD_compressStream2(c.get(), &ob, &step, step_mode);
        ib.pos = step.pos;
        if (ZSTD_isError(rem))
            return false;
        if (ob.pos && !sink(ByteSpan(buf.data(), ob.pos)))
            return false;
        if (step_mode == ZSTD_e_end && rem == 0)
            return true;
    }
}

bool reproduces(ByteSpan data, ByteSpan body, const ZstdParams& p,
                const std::function<bool()>& give_up = {}) {
    if (give_up && give_up())
        return false;
    std::size_t pos = 0;
    const bool done = run_zstd(data, p, [&](ByteSpan out) {
        if (give_up && give_up())
            return false;
        if (out.size() > body.size() - pos || std::memcmp(out.data(), body.data() + pos, out.size()) != 0)
            return false;
        pos += out.size();
        return true;
    });
    return done && pos == body.size();
}

// Bounds custom windowLog against the frame's uncompressed size so an untrusted
// archive cannot ask the inverse to allocate a 512 MiB window for a tiny frame.
bool custom_window_within_limit(const ZstdParams& p, std::uint64_t ulen) {
    if ((p.flags & f_custom_wlog) == 0)
        return true;
    const std::uint64_t win = std::uint64_t{1} << p.window_log;
    const std::uint64_t cap = std::max<std::uint64_t>(8ull << 20, ulen <= (~0ull / 4) ? ulen * 4 : ~0ull);
    return win <= cap;
}

std::uint64_t frame_win_cost(const ZstdParams& p, std::uint64_t ulen, std::uint16_t ver = 3) {
    if (ver <= 2) {
        // Method versions 1 and 2 (0.2.0 / 0.2.1) capped the accounted window at 2^27
        // without clamping pledged frames or rejecting custom windows above 4x frame size.
        return std::uint64_t{1} << (p.window_log ? std::min<std::uint8_t>(p.window_log, 27)
                                                 : (p.level >= 20 ? 25u : 23u));
    }
    const std::uint64_t raw_win = std::uint64_t{1} << (p.window_log ? std::min<std::uint8_t>(p.window_log, 29)
                                                                    : (p.level >= 20 ? 25u : 23u));
    // Pledged frames clamp zstd's working window to the frame size.
    if (p.flags & (f_one_shot | f_content_size))
        return std::min(raw_win, std::max<std::uint64_t>(ulen, 64ull << 10));
    return raw_win;
}

std::uint64_t zstd_window_budget(std::uint64_t total_data) {
    const std::uint64_t scaled = total_data <= (~0ull / 64) ? total_data * 64 : ~0ull;
    return std::max<std::uint64_t>(512ull << 20, scaled);
}

std::vector<ZstdParams> search_order(std::uint8_t hdr_flags, std::uint8_t hdr_wlog, std::uint64_t ulen,
                                     const std::optional<ZstdParams>& last) {
    static constexpr int kLevels[] = {3, 1,  6,  9,  19, 5,  12, 15, 2,  4,  7,
                                      8, 10, 11, 13, 14, 16, 17, 18, 20, 21, 22};
    std::vector<ZstdParams> v;
    const bool has_fcs = (hdr_flags & f_content_size) != 0;
    auto push = [&](ZstdParams p) {
        if (std::find_if(v.begin(), v.end(), [&](const ZstdParams& q) { return q == p; }) == v.end())
            v.push_back(p);
    };
    if (last && (last->flags & (f_checksum | f_content_size)) == hdr_flags &&
        custom_window_within_limit(*last, ulen))
        push(*last);
    for (const int lv : kLevels) {
        if (has_fcs) {
            push({lv, static_cast<std::uint8_t>(hdr_flags | f_one_shot), 0});
            push({lv, hdr_flags, 0});
        } else {
            push({lv, hdr_flags, 0});
        }
    }
    if (hdr_wlog >= 10 && hdr_wlog <= 29 &&
        custom_window_within_limit({1, static_cast<std::uint8_t>(hdr_flags | f_custom_wlog), hdr_wlog},
                                   ulen)) {
        const std::uint8_t wflags = static_cast<std::uint8_t>(hdr_flags | f_custom_wlog);
        for (const int lv : kLevels) {
            if (has_fcs) {
                push({lv, static_cast<std::uint8_t>(wflags | f_one_shot), hdr_wlog});
                push({lv, wflags, hdr_wlog});
            } else {
                push({lv, wflags, hdr_wlog});
            }
            if (hdr_wlog >= 27) {
                if (has_fcs) {
                    push({lv, static_cast<std::uint8_t>(hdr_flags | f_ldm | f_one_shot), 0});
                    push({lv, static_cast<std::uint8_t>(wflags | f_ldm | f_one_shot), hdr_wlog});
                }
                push({lv, static_cast<std::uint8_t>(hdr_flags | f_ldm), 0});
                push({lv, static_cast<std::uint8_t>(wflags | f_ldm), hdr_wlog});
            }
        }
    }
    return v;
}

class Finder {
public:
    Finder(ByteSpan in, const TransformContext& ctx)
        : in_(in), ctx_(ctx), threads_(std::max(1u, ctx.threads)) {
        budget_ =
            ctx.max_expansion > in.size() ? ctx.max_expansion - in.size() : (ctx.max_expansion ? 0 : ~0ull);
    }

    void run() {
        for (std::size_t pos = 0; pos + 8 <= in_.size() && streams.size() < kMaxStreams;) {
            if (ctx_.expired())
                return;
            const void* m = std::memchr(in_.data() + pos, 0x28, in_.size() - pos);
            if (!m)
                return;
            pos = static_cast<std::size_t>(static_cast<const std::uint8_t*>(m) - in_.data());
            if (pos + 8 > in_.size())
                return;
            if (!frame_magic(in_, pos)) {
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
            if (body.size() >= kMinBody && table_bytes_ + 38 <= kMaxParams) {
                if (const auto p = first_match(search_order(u->hdr_flags, u->hdr_wlog, u->data.size(), last_),
                                               u->data, body)) {
                    const std::uint64_t wc = frame_win_cost(*p, u->data.size());
                    const std::uint64_t new_data = total_data_ + u->data.size();
                    if (wc <= zstd_window_budget(new_data) - total_win_) {
                        last_ = *p;
                        total_data_ = new_data;
                        total_win_ += wc;
                        table_bytes_ += 38;
                        streams.push_back({pos, body.size(), *p, std::move(u->data)});
                        pos += u->body;
                        continue;
                    }
                }
                if (!ctx_.expired())
                    ++unmatched;
            }
            pos += u->body;
        }
    }

    std::vector<Stream> streams;
    std::size_t unmatched = 0;

private:
    std::optional<ZstdParams> first_match(const std::vector<ZstdParams>& order, ByteSpan data,
                                          ByteSpan body) const {
        if (order.empty() || ctx_.expired())
            return std::nullopt;
        if (reproduces(data, body, order[0], [&] { return ctx_.expired(); }))
            return order[0];
        std::atomic<std::size_t> found = order.size();
        for (std::size_t next = 1; next < order.size() && found == order.size();) {
            if (ctx_.expired())
                return std::nullopt;
            const std::size_t n = std::min<std::size_t>(threads_, order.size() - next);
            auto try_one = [&, next](std::size_t k) {
                const std::size_t i = next + k;
                if (!reproduces(data, body, order[i], [&] { return found < i || ctx_.expired(); }))
                    return;
                std::size_t f = found;
                while (i < f && !found.compare_exchange_weak(f, i)) {
                }
            };
            std::vector<std::future<void>> fs;
            for (std::size_t k = 1; k < n; ++k)
                fs.push_back(std::async(std::launch::async, try_one, k));
            try_one(0);
            for (auto& f : fs)
                f.get();
            next += n;
        }
        if (found == order.size() || ctx_.expired())
            return std::nullopt;
        return order[found];
    }

    ByteSpan in_;
    const TransformContext& ctx_;
    unsigned threads_;
    std::uint64_t budget_ = 0;
    std::uint64_t total_data_ = 0;
    std::uint64_t total_win_ = 0;
    std::size_t table_bytes_ = 8;
    std::optional<ZstdParams> last_;
};

class ZstdRebuild final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::zstd_rebuild;
            m.version = 3;
            m.kind = MethodKind::transform;
            m.key = "zstd-rebuild";
            m.display_name = "Zstandard reconstruction (zstd " ZSTD_VERSION_STRING ")";
            m.family = "precompression: decompress, then exact re-compress";
            m.library = "zstd (reference implementation)";
            m.library_version = ZSTD_VERSION_STRING;
            m.license = "BSD-3-Clause";
            m.tier = Tier::core;
            m.speed_note = "forward: decompress plus level search stopping at the first differing chunk; "
                           "inverse: one zstd encode per frame";
            m.memory_note = "whole stream in memory: input, residual, and decompressed data";
            m.suitable_for = ".zst, .tar.zst, ZIP method 93, Parquet/Arrow, and embedded zstd asset frames";
            m.decoder_note = "re-runs the pinned zstd " ZSTD_VERSION_STRING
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
            w.u8(s.p.flags);
            if (s.p.flags & f_custom_wlog)
                w.u8(s.p.window_log);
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
        out.note = std::format("{} zstd frame{} rebuilt with zstd {}: {} compressed bytes, {} decompressed",
                               f.streams.size(), f.streams.size() == 1 ? "" : "s", ZSTD_VERSION_STRING, body,
                               data.size());
        if (f.unmatched)
            out.note += std::format("; {} frame{} not reproducible by zstd {} kept as is", f.unmatched,
                                    f.unmatched == 1 ? "" : "s", ZSTD_VERSION_STRING);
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
            return make_error(ErrorCode::corrupt, "zstd-rebuild: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        const ByteSpan residual = parts[0], data = parts[1];
        Reader r(params, "zstd-rebuild parameters");
        PACKER_TRY_ASSIGN(const std::uint64_t count, r.varint_max(kMaxStreams, "frame count"));
        if (count == 0)
            return corrupt("empty frame table");
        Bytes out;
        out.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(expected_size, 1ull << 30)));
        std::uint64_t rp = 0, dp = 0, total_win = 0;
        const std::uint64_t max_total_win = zstd_window_budget(data.size());
        const std::uint16_t ver = ctx.method_version == 0 ? 3 : ctx.method_version;
        if (ver > 3)
            return make_error(ErrorCode::unsupported, "zstd-rebuild: unsupported method version");
        for (std::uint64_t i = 0; i < count; ++i) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            PACKER_TRY_ASSIGN(const std::uint8_t level, r.u8());
            PACKER_TRY_ASSIGN(const std::uint8_t flags, r.u8());
            std::uint8_t wlog = 0;
            if (ver >= 2 && (flags & f_custom_wlog)) {
                PACKER_TRY_ASSIGN(wlog, r.u8());
            }
            PACKER_TRY_ASSIGN(const std::uint64_t ulen, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t gap, r.varint());
            PACKER_TRY_ASSIGN(const std::uint64_t clen, r.varint());
            const ZstdParams p{level, flags, wlog};
            if (!valid_params(p, ver))
                return corrupt("invalid zstd parameters");
            if (ver >= 3 && !custom_window_within_limit(p, ulen))
                return make_error(ErrorCode::limit_exceeded,
                                  "zstd-rebuild: custom window exceeds the frame size limit");
            const std::uint64_t win_cost = frame_win_cost(p, ulen, ver);
            if (win_cost > max_total_win - total_win)
                return make_error(ErrorCode::limit_exceeded,
                                  "zstd-rebuild: cumulative zstd window budget exceeded");
            total_win += win_cost;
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
                run_zstd(data.subspan(static_cast<std::size_t>(dp), static_cast<std::size_t>(ulen)), p,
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

const StreamTransform& zstd_rebuild() {
    static const ZstdRebuild t;
    return t;
}

Result<Bytes> pinned_zstd_frame(ByteSpan data, int level, bool content_size, bool checksum, bool one_shot) {
    const ZstdParams p{level, static_cast<std::uint8_t>((checksum ? f_checksum : 0) |
                                                        (content_size ? f_content_size : 0) |
                                                        (one_shot && content_size ? f_one_shot : 0))};
    if (!valid_params(p))
        return make_error(ErrorCode::invalid_argument, "invalid zstd frame parameters");
    Bytes out;
    out.reserve(ZSTD_compressBound(data.size()));
    if (!run_zstd(data, p, [&](ByteSpan chunk) {
            out.insert(out.end(), chunk.begin(), chunk.end());
            return true;
        }))
        return make_error(ErrorCode::internal, "zstd frame encoding failed");
    return out;
}

std::optional<Bytes> zstd_reencode(ByteSpan input, std::uint64_t max_decompressed) {
    if (!frame_magic(input, 0))
        return std::nullopt;
    std::uint64_t produced = 0;
    const auto u = decompress_one(input, max_decompressed, produced);
    if (!u || u->body != input.size())
        return std::nullopt; // must be a single complete frame with no trailing bytes
    const ZstdParams p{3,
                       static_cast<std::uint8_t>((u->hdr_flags & f_checksum) | f_content_size | f_one_shot)};
    Bytes out;
    out.reserve(ZSTD_compressBound(u->data.size()));
    const bool ok = run_zstd(u->data, p, [&](ByteSpan chunk) {
        out.insert(out.end(), chunk.begin(), chunk.end());
        return true;
    });
    if (!ok)
        return std::nullopt;
    if (out.size() == input.size() && std::memcmp(out.data(), input.data(), out.size()) == 0)
        return std::nullopt;
    std::uint64_t check_prod = 0;
    const auto again = decompress_one(out, max_decompressed, check_prod);
    if (!again || again->body != out.size() || again->data != u->data)
        return std::nullopt;
    return out;
}

} // namespace packer::transforms
