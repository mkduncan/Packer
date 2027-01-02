// Zstandard (RFC 8878) block codec via the reference library (static).
// Stored parameters: level (diagnostic), window_log (bounds decoder memory),
// long-distance matching flag (diagnostic). Block-level parallelism is used
// instead of zstd worker threads so output never depends on thread count.
// Dictionaries / delta bases are
// passed as a raw-content prefix (BlockContext::dependencies[0]).
#include "codecs/alloc.hpp"
#include "codecs/codecs.hpp"
#include "registry/method_ids.hpp"

#include <algorithm>
#include <bit>
#include <memory>
#include <zstd.h> // ZSTD_STATIC_LINKING_ONLY comes from the build (ZSTD_getCParams)
#include <zstd_errors.h>

namespace packer::codecs {
namespace {

enum : std::size_t { p_level, p_window_log, p_long };

constexpr ParamSpec kParams[] = {
    {.key = "level",
     .label = "Level",
     .help = "Compression level: negative = fastest, 1-19 normal, 20-22 ultra (more memory). Higher is "
             "smaller and slower.",
     .min = -7,
     .max = 22,
     .def = 3,
     .stored = true},
    {.key = "window_log",
     .label = "Window log",
     .help = "Match window as a power of two (10-31); 0 picks it from the level and block size. Larger "
             "windows find "
             "distant matches but need more memory to decode.",
     .min = 0,
     .max = 31,
     .def = 0,
     .stored = true},
    {.key = "long",
     .label = "Long-distance matching",
     .help = "Find long repeats across large windows (useful for big blocks with distant duplicates).",
     .min = 0,
     .max = 1,
     .def = 0,
     .stored = true},
};

struct CCtxDeleter {
    void operator()(ZSTD_CCtx* c) const noexcept { ZSTD_freeCCtx(c); }
};
struct DCtxDeleter {
    void operator()(ZSTD_DCtx* d) const noexcept { ZSTD_freeDCtx(d); }
};

std::string zerr(std::size_t code) {
    return ZSTD_getErrorName(code);
}

class ZstdCodec final : public BlockMethod {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i{
            .id = method_id::zstd,
            .version = 1,
            .kind = MethodKind::codec,
            .key = "zstd",
            .display_name = "Zstandard",
            .family = "LZ77 + FSE/Huffman",
            .library = "zstd (reference implementation)",
            .library_version = ZSTD_VERSION_STRING,
            .license = "BSD-3-Clause",
            .tier = Tier::core,
            .params = kParams,
            .speed_note =
                "very fast decode (>1 GB/s); encode from >500 MB/s (level 1) to a few MB/s (level 22)",
            .memory_note = "decoder: window size (up to 2^window_log) + ~200 KiB",
            .suitable_for = "general-purpose default; text, binaries, mixed data",
            .decoder_note = "RFC 8878 frames; any conforming decoder (zstd >= 1.4) reads the payload",
            .stable_public_format = true,
            .raw_dictionary = true,
        };
        return i;
    }

    Result<Bytes> encode(ByteSpan in, const ParamValues& p, const BlockContext& ctx) const override {
        std::unique_ptr<ZSTD_CCtx, CCtxDeleter> c(ZSTD_createCCtx());
        if (!c)
            return make_error(ErrorCode::out_of_memory, "zstd: cannot create context");
        auto set = [&](ZSTD_cParameter k, int v) -> Status {
            const std::size_t r = ZSTD_CCtx_setParameter(c.get(), k, v);
            if (ZSTD_isError(r))
                return make_error(ErrorCode::invalid_argument, "zstd: " + zerr(r));
            return {};
        };
        PACKER_TRY_STATUS(set(ZSTD_c_compressionLevel, static_cast<int>(p[p_level])));
        if (p[p_window_log] != 0)
            PACKER_TRY_STATUS(set(ZSTD_c_windowLog, static_cast<int>(p[p_window_log])));
        if (p[p_long] != 0)
            PACKER_TRY_STATUS(set(ZSTD_c_enableLongDistanceMatching, 1));
        // Content size is recorded; no frame checksum (the archive carries digests).
        PACKER_TRY_STATUS(set(ZSTD_c_contentSizeFlag, 1));
        PACKER_TRY_STATUS(set(ZSTD_c_checksumFlag, 0));
        if (!ctx.dependencies.empty()) {
            const std::size_t r =
                ZSTD_CCtx_refPrefix(c.get(), ctx.dependencies[0].data(), ctx.dependencies[0].size());
            if (ZSTD_isError(r))
                return make_error(ErrorCode::invalid_argument, "zstd: " + zerr(r));
        }
        Bytes out(ZSTD_compressBound(in.size()));
        const std::size_t n = ZSTD_compress2(c.get(), out.data(), out.size(), in.data(), in.size());
        if (ZSTD_isError(n))
            return make_error(ZSTD_getErrorCode(n) == ZSTD_error_memory_allocation ? ErrorCode::out_of_memory
                                                                                   : ErrorCode::internal,
                              "zstd: " + zerr(n));
        out.resize(n);
        return out;
    }

    Status decode(ByteSpan in, MutableByteSpan out, const ParamValues& p,
                  const BlockContext& ctx) const override {
        if (auto st = check_params(p); !st)
            return make_error(ErrorCode::corrupt, st.error().message);
        ZSTD_FrameHeader fh{};
        const std::size_t hr = ZSTD_getFrameHeader(&fh, in.data(), in.size());
        if (hr != 0)
            return make_error(ErrorCode::corrupt,
                              ZSTD_isError(hr) ? "zstd: " + zerr(hr) : "zstd: truncated frame header");
        if (fh.frameType != ZSTD_frame)
            return make_error(ErrorCode::corrupt, "zstd: skippable frame is not allowed");
        if (fh.frameContentSize == ZSTD_CONTENTSIZE_UNKNOWN)
            return make_error(ErrorCode::corrupt, "zstd: frame content size is required");
        if (fh.frameContentSize != out.size())
            return make_error(ErrorCode::corrupt, "zstd: frame size differs from the recorded size");
        if (fh.checksumFlag != 0)
            return make_error(ErrorCode::corrupt, "zstd: unexpected frame checksum");
        if (fh.dictID != 0)
            return make_error(ErrorCode::corrupt, "zstd: unexpected dictionary identifier");
        // Bound decoder memory by the recorded window (or the format maximum).
        const int wmax = p[p_window_log] != 0 ? static_cast<int>(p[p_window_log]) : ZSTD_WINDOWLOG_MAX_64;
        if (fh.windowSize > (1ull << wmax))
            return make_error(ErrorCode::corrupt, "zstd: frame window exceeds stored window_log");
        CappedAllocator cap(decode_memory(p, out.size()));
        const ZSTD_customMem cmem{&CappedAllocator::alloc_cb, &CappedAllocator::free_cb, &cap};
        std::unique_ptr<ZSTD_DCtx, DCtxDeleter> d(ZSTD_createDCtx_advanced(cmem));
        if (!d)
            return make_error(cap.exceeded() ? ErrorCode::corrupt : ErrorCode::out_of_memory,
                              cap.exceeded() ? "zstd: frame needs more memory than recorded"
                                             : "zstd: cannot create context");
        auto set = [&](ZSTD_dParameter k, int v) -> Status {
            const std::size_t r = ZSTD_DCtx_setParameter(d.get(), k, v);
            if (ZSTD_isError(r))
                return make_error(ErrorCode::corrupt, "zstd: " + zerr(r));
            return {};
        };
        PACKER_TRY_STATUS(set(ZSTD_d_windowLogMax, std::min(wmax, ZSTD_WINDOWLOG_MAX)));
        PACKER_TRY_STATUS(set(ZSTD_d_stableOutBuffer, 1));
        if (!ctx.dependencies.empty()) {
            const std::size_t r =
                ZSTD_DCtx_refPrefix(d.get(), ctx.dependencies[0].data(), ctx.dependencies[0].size());
            if (ZSTD_isError(r))
                return make_error(cap.out_of_memory() ? ErrorCode::out_of_memory : ErrorCode::corrupt,
                                  "zstd: " + zerr(r));
        }
        ZSTD_inBuffer ib{in.data(), in.size(), 0};
        ZSTD_outBuffer ob{out.data(), out.size(), 0};
        for (;;) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const std::size_t in_before = ib.pos, out_before = ob.pos;
            const std::size_t r = ZSTD_decompressStream(d.get(), &ob, &ib);
            if (ZSTD_isError(r)) {
                if (cap.exceeded())
                    return make_error(ErrorCode::corrupt, "zstd: frame needs more memory than recorded");
                if (cap.out_of_memory())
                    return make_error(ErrorCode::out_of_memory, "zstd: out of memory");
                return make_error(ErrorCode::corrupt, "zstd: " + zerr(r));
            }
            if (r == 0)
                break; // frame complete and flushed
            if (ib.pos == ib.size && ob.pos < ob.size)
                return make_error(ErrorCode::corrupt, "zstd: truncated frame");
            if (ib.pos == in_before && ob.pos == out_before)
                return make_error(ErrorCode::corrupt, "zstd: frame larger than the recorded size");
        }
        if (ob.pos != out.size())
            return make_error(ErrorCode::corrupt, "zstd: frame smaller than the recorded size");
        if (ib.pos != ib.size)
            return make_error(ErrorCode::corrupt, "zstd: trailing data after the frame");
        return {};
    }

    Status check_params(const ParamValues& p) const override {
        if (p[p_window_log] != 0 &&
            (p[p_window_log] < ZSTD_WINDOWLOG_MIN || p[p_window_log] > ZSTD_WINDOWLOG_MAX_64))
            return make_error(ErrorCode::invalid_argument, "window_log must be 0 (automatic) or " +
                                                               std::to_string(ZSTD_WINDOWLOG_MIN) + ".." +
                                                               std::to_string(ZSTD_WINDOWLOG_MAX_64));
        return {};
    }

    std::uint64_t decode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        const std::uint64_t window = p[p_window_log] != 0 ? (1ull << p[p_window_log]) : raw_size;
        return std::min(window, std::max<std::uint64_t>(raw_size, 1)) + (256u << 10);
    }

    std::uint64_t encode_memory(const ParamValues& p, std::uint64_t raw_size) const override {
        ZSTD_compressionParameters cp =
            ZSTD_getCParams(static_cast<int>(p[p_level]), raw_size ? raw_size : 1, 0);
        if (p[p_window_log] != 0)
            cp.windowLog = static_cast<unsigned>(p[p_window_log]);
        else if (p[p_long] != 0 && cp.windowLog < 27u)
            cp.windowLog = 27u;
        const std::size_t est = ZSTD_estimateCCtxSize_usingCParams(cp);
        std::uint64_t cctx = ZSTD_isError(est) ? ((std::uint64_t{1} << std::min(cp.windowLog, 30u)) * 4)
                                               : static_cast<std::uint64_t>(est);
        if (p[p_long] != 0)
            cctx += std::uint64_t{1} << 22;
        return cctx + raw_size + ZSTD_compressBound(raw_size);
    }

    std::uint64_t dictionary_size(const ParamValues& p, std::uint64_t raw_size) const override {
        // Automatic: the window zstd picks for the level and input size
        // (long-distance matching raises it to 2^27).
        unsigned log = static_cast<unsigned>(p[p_window_log]);
        if (log == 0)
            log = p[p_long] ? 27u : ZSTD_getCParams(static_cast<int>(p[p_level]), raw_size, 0).windowLog;
        return std::min<std::uint64_t>(std::uint64_t{1} << log, std::max<std::uint64_t>(raw_size, 1));
    }

    std::optional<ParamValues> limit_dictionary(const ParamValues& p, std::uint64_t raw_size,
                                                std::uint64_t max_bytes) const override {
        if (dictionary_size(p, raw_size) <= max_bytes)
            return p;
        ParamValues q = p;
        q[p_window_log] = std::clamp<std::int64_t>(std::bit_width(max_bytes) - 1, ZSTD_WINDOWLOG_MIN,
                                                   ZSTD_WINDOWLOG_MAX_64);
        return q;
    }

    std::optional<ParamValues> fit_memory(const ParamValues& p, std::uint64_t raw_size,
                                          std::uint64_t max_bytes) const override {
        if (encode_memory(p, raw_size) <= max_bytes)
            return p;
        const std::uint64_t probe_size = raw_size ? raw_size : 1;
        const std::int64_t cur_w =
            p[p_window_log] != 0
                ? p[p_window_log]
                : (p[p_long] != 0
                       ? 27
                       : static_cast<std::int64_t>(
                             ZSTD_getCParams(static_cast<int>(p[p_level]), probe_size, 0).windowLog));
        const std::int64_t w_start =
            std::clamp<std::int64_t>(cur_w, ZSTD_WINDOWLOG_MIN, ZSTD_WINDOWLOG_MAX_64);
        auto try_windows = [&](ParamValues q, bool keep_orig_window) -> std::optional<ParamValues> {
            if (keep_orig_window && check_params(q) && encode_memory(q, raw_size) <= max_bytes)
                return q;
            for (std::int64_t w = w_start; w >= ZSTD_WINDOWLOG_MIN; --w) {
                q[p_window_log] = w;
                if (check_params(q) && encode_memory(q, raw_size) <= max_bytes)
                    return q;
            }
            return std::nullopt;
        };
        if (auto q = try_windows(p, false))
            return q;
        if (p[p_long] != 0) {
            ParamValues nol = p;
            nol[p_long] = 0;
            if (auto q = try_windows(nol, true))
                return q;
        }
        constexpr std::int64_t kLevels[] = {18, 15, 12, 9, 6, 3, 1};
        for (const std::int64_t lv : kLevels) {
            if (lv >= p[p_level])
                continue;
            ParamValues q = p;
            q[p_level] = lv;
            q[p_long] = 0;
            if (auto r = try_windows(q, true))
                return r;
        }
        return std::nullopt;
    }

    // Matches reach back into the prefix only within the window, and the
    // level's hash tables keep too few positions of a prefix of megabytes:
    // long-distance matching finds them (as zstd's --patch-from does).
    ParamValues reach_dependency(const ParamValues& p, std::uint64_t raw_size,
                                 std::uint64_t dependency_size) const override {
        const std::uint64_t need = raw_size + dependency_size;
        ParamValues q = p;
        if (need > (1u << 20))
            q[p_long] = 1;
        unsigned log = static_cast<unsigned>(q[p_window_log]);
        if (log == 0)
            log = q[p_long] ? 27u
                            : ZSTD_getCParams(static_cast<int>(q[p_level]), raw_size,
                                              static_cast<std::size_t>(dependency_size))
                                  .windowLog;
        if (need > (1ull << log) && log < ZSTD_WINDOWLOG_MAX_64)
            q[p_window_log] = std::min<std::int64_t>(std::bit_width(need - 1), ZSTD_WINDOWLOG_MAX_64);
        return q;
    }
};

} // namespace

const BlockMethod& zstd() {
    static const ZstdCodec c;
    return c;
}

} // namespace packer::codecs
