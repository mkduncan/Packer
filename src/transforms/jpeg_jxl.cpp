// Lossless JPEG bitstream transcoding and exact reconstruction via JPEG XL
// (ISO/IEC 18181-1 / 18181-2, method 0x0083; resolves L-016).
// Forward transcodes a Huffman-coded JPEG into an ISO/IEC 18181 JPEG XL
// container carrying the standardized jBRD JPEG bitstream reconstruction box;
// inverse reconstructs the original JPEG bytes under pre-checked geometry and
// memory bounds. Because ISO/IEC 18181 is a ratified public standard with
// independent decoders, stable_public_format is true and no encoder version is
// pinned.
#include "codecs/alloc.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <format>
#include <jxl/codestream_header.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <jxl/memory_manager.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kBytesPerBlock = 130;
constexpr std::uint64_t kMaxCoefficientMemory = 512ull << 20;
constexpr std::uint64_t kMaxDecoderMemory = 768ull << 20;
constexpr std::uint64_t kMaxInput = 256ull << 20;
constexpr std::uint64_t kMaxBlocksPerByte = 8;

struct JpegGeometry {
    std::uint32_t width = 0, height = 0;
    struct Comp {
        std::uint32_t h = 1, v = 1;
    };
    std::vector<Comp> comps;
};

std::optional<std::uint64_t> coefficient_memory(const JpegGeometry& g) {
    if (g.width == 0 || g.height == 0 || g.comps.empty())
        return std::nullopt;
    std::uint32_t mh = 1, mv = 1;
    for (const auto& c : g.comps) {
        if (c.h == 0 || c.v == 0)
            return std::nullopt;
        mh = std::max(mh, c.h);
        mv = std::max(mv, c.v);
    }
    const std::uint64_t cols = (g.width + 8ull * mh - 1) / (8ull * mh);
    const std::uint64_t rows = (g.height + 8ull * mv - 1) / (8ull * mv);
    std::uint64_t blocks = 0;
    for (const auto& c : g.comps)
        blocks += cols * c.h * rows * c.v;
    // Match inverse()'s JXL_DEC_BASIC_INFO upper bound (which lacks chroma
    // subsampling factors) so forward never emits a stream inverse refuses.
    const std::uint64_t full_blocks = ((g.width + 7ull) / 8ull) * ((g.height + 7ull) / 8ull) * g.comps.size();
    return std::max(blocks, full_blocks) * kBytesPerBlock;
}

std::optional<JpegGeometry> jpeg_geometry(ByteSpan in) {
    if (in.size() < 4 || in[0] != 0xFF || in[1] != 0xD8)
        return std::nullopt;
    std::size_t pos = 2;
    while (pos + 4 <= in.size()) {
        if (in[pos] != 0xFF)
            return std::nullopt;
        const std::uint8_t m = in[pos + 1];
        if (m == 0xFF) {
            ++pos;
            continue;
        }
        if (m == 0xD8 || m == 0xD9 || m == 0xDA || (m >= 0xD0 && m <= 0xD7) || m == 0x01)
            return std::nullopt;
        const std::size_t len = (std::size_t{in[pos + 2]} << 8) | in[pos + 3];
        if (len < 2 || pos + 2 + len > in.size())
            return std::nullopt;
        const bool sof = m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC;
        if (sof) {
            const ByteSpan s = in.subspan(pos + 4, len - 2);
            if (s.size() < 6)
                return std::nullopt;
            JpegGeometry g;
            g.height = (std::uint32_t{s[1]} << 8) | s[2];
            g.width = (std::uint32_t{s[3]} << 8) | s[4];
            const std::size_t n = s[5];
            if (n == 0 || n > 4 || s.size() < 6 + 3 * n)
                return std::nullopt;
            for (std::size_t i = 0; i < n; ++i)
                g.comps.push_back({std::uint32_t{s[7 + 3 * i]} >> 4, std::uint32_t{s[7 + 3 * i]} & 15});
            return g;
        }
        pos += 2 + len;
    }
    return std::nullopt;
}

struct JxlEncDeleter {
    void operator()(JxlEncoder* e) const noexcept { JxlEncoderDestroy(e); }
};
struct JxlDecDeleter {
    void operator()(JxlDecoder* d) const noexcept { JxlDecoderDestroy(d); }
};

void* jxl_alloc_cb(void* opaque, std::size_t size) noexcept {
    return static_cast<codecs::CappedAllocator*>(opaque)->allocate(size);
}
void jxl_free_cb(void* opaque, void* address) noexcept {
    static_cast<codecs::CappedAllocator*>(opaque)->release(address);
}

class JpegJxl final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const std::string ver = [] {
            const std::uint32_t v = JxlDecoderVersion();
            return std::to_string(v / 1000000) + "." + std::to_string((v / 1000) % 1000) + "." +
                   std::to_string(v % 1000);
        }();
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::jpeg_jxl;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "jpeg-jxl";
            m.display_name = "JPEG XL lossless JPEG transcoding";
            m.family = "repacking: JPEG DCT coefficients + jBRD reconstruction box in ISO/IEC 18181 JPEG XL";
            m.library = "libjxl";
            m.library_version = ver;
            m.license = "BSD-3-Clause";
            m.tier = Tier::core;
            m.speed_note =
                "forward and inverse: several to tens of MB/s (VarDCT ANS + jBRD bitstream reconstruction)";
            m.memory_note =
                "whole JPEG in memory; coefficient arrays up to 512 MiB under a bounded decoder allocator";
            m.suitable_for = "baseline and progressive Huffman-coded JPEG (JFIF, Exif, ICC), including "
                             "preservation profiles";
            m.decoder_note =
                "any ISO/IEC 18181 JPEG XL decoder supporting jBRD JPEG bitstream reconstruction";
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
        if (input.size() > kMaxInput || ctx.expired())
            return std::optional<TransformOutput>{};
        const auto g = jpeg_geometry(input);
        if (!g)
            return std::optional<TransformOutput>{};
        const auto mem = coefficient_memory(*g);
        if (!mem || *mem > kMaxCoefficientMemory || *mem / kBytesPerBlock > kMaxBlocksPerByte * input.size())
            return std::optional<TransformOutput>{};
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        codecs::CappedAllocator cap(kMaxDecoderMemory);
        const JxlMemoryManager mm{&cap, &jxl_alloc_cb, &jxl_free_cb};
        std::unique_ptr<JxlEncoder, JxlEncDeleter> enc(JxlEncoderCreate(&mm));
        if (!enc)
            return make_error(ErrorCode::out_of_memory, "jpeg-jxl: out of memory");

        if (JxlEncoderUseContainer(enc.get(), JXL_TRUE) != JXL_ENC_SUCCESS ||
            JxlEncoderStoreJPEGMetadata(enc.get(), JXL_TRUE) != JXL_ENC_SUCCESS)
            return std::optional<TransformOutput>{};

        JxlEncoderFrameSettings* fs = JxlEncoderFrameSettingsCreate(enc.get(), nullptr);
        if (!fs)
            return std::optional<TransformOutput>{};
        (void)JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT, 7);
        (void)JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_BROTLI_EFFORT, 9);
        (void)JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_JPEG_COMPRESS_BOXES, 1);

        if (JxlEncoderAddJPEGFrame(fs, input.data(), input.size()) != JXL_ENC_SUCCESS) {
            if (cap.out_of_memory())
                return make_error(ErrorCode::out_of_memory, "jpeg-jxl: out of memory");
            return std::optional<TransformOutput>{};
        }
        JxlEncoderCloseInput(enc.get());

        const std::uint64_t limit =
            ctx.max_expansion ? std::min<std::uint64_t>(ctx.max_expansion, input.size()) : input.size();
        Bytes jxl;
        jxl.reserve(input.size());
        std::array<std::uint8_t, 65536> buf{};
        for (;;) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            if (ctx.expired())
                return std::optional<TransformOutput>{};
            std::uint8_t* next_out = buf.data();
            std::size_t avail_out = buf.size();
            const JxlEncoderStatus st = JxlEncoderProcessOutput(enc.get(), &next_out, &avail_out);
            if (cap.out_of_memory())
                return make_error(ErrorCode::out_of_memory, "jpeg-jxl: out of memory");
            const std::size_t written = buf.size() - avail_out;
            if (written >= limit - jxl.size())
                return std::optional<TransformOutput>{};
            jxl.insert(jxl.end(), buf.data(), buf.data() + written);
            if (st == JXL_ENC_SUCCESS)
                break;
            if (st != JXL_ENC_NEED_MORE_OUTPUT)
                return std::optional<TransformOutput>{};
        }
        if (jxl.size() >= input.size())
            return std::optional<TransformOutput>{};

        TransformOutput out;
        out.note =
            std::format("JPEG XL: {}x{} JPEG, {} -> {} bytes", g->width, g->height, input.size(), jxl.size());
        out.parts.push_back(std::move(jxl));
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "jpeg-jxl: " + what);
        };
        if (parts.size() != 1)
            return corrupt("expected 1 part");
        if (!params.empty())
            return corrupt("unexpected parameters");
        if (expected_size == 0 || expected_size > kMaxInput)
            return corrupt("recorded size exceeds the method's limit");
        if (parts[0].size() < 12)
            return corrupt("truncated JPEG XL container");
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");

        codecs::CappedAllocator cap(kMaxDecoderMemory);
        const JxlMemoryManager mm{&cap, &jxl_alloc_cb, &jxl_free_cb};
        std::unique_ptr<JxlDecoder, JxlDecDeleter> dec(JxlDecoderCreate(&mm));
        if (!dec)
            return make_error(ErrorCode::out_of_memory, "jpeg-jxl: out of memory");

        if (JxlDecoderSubscribeEvents(dec.get(), JXL_DEC_BASIC_INFO | JXL_DEC_JPEG_RECONSTRUCTION |
                                                     JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS)
            return corrupt("cannot initialize JPEG XL decoder");

        if (JxlDecoderSetInput(dec.get(), parts[0].data(), parts[0].size()) != JXL_DEC_SUCCESS)
            return corrupt("cannot set JPEG XL input");
        JxlDecoderCloseInput(dec.get());

        // One extra byte catches any stream that attempts to reconstruct more than expected_size.
        Bytes out(static_cast<std::size_t>(expected_size) + 1);
        bool saw_recon = false, saw_full = false;
        std::size_t written = 0;

        for (;;) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            const JxlDecoderStatus st = JxlDecoderProcessInput(dec.get());
            if (cap.exceeded())
                return make_error(ErrorCode::limit_exceeded,
                                  "jpeg-jxl: stream exceeded decoder memory budget");
            if (cap.out_of_memory())
                return make_error(ErrorCode::out_of_memory, "jpeg-jxl: out of memory");

            if (st == JXL_DEC_JPEG_RECONSTRUCTION) {
                if (saw_recon)
                    return corrupt("duplicate JPEG reconstruction box");
                if (JxlDecoderSetJPEGBuffer(dec.get(), out.data(), out.size()) != JXL_DEC_SUCCESS)
                    return corrupt("cannot set JPEG reconstruction buffer");
                saw_recon = true;
            } else if (st == JXL_DEC_BASIC_INFO) {
                JxlBasicInfo bi;
                std::memset(&bi, 0, sizeof(bi));
                if (JxlDecoderGetBasicInfo(dec.get(), &bi) != JXL_DEC_SUCCESS)
                    return corrupt("invalid JPEG XL basic info");
                if (bi.xsize == 0 || bi.ysize == 0 || bi.xsize > 65535 || bi.ysize > 65535 ||
                    bi.have_animation != JXL_FALSE || bi.num_color_channels == 0 || bi.num_color_channels > 4)
                    return corrupt("invalid reconstructed JPEG geometry");
                const std::uint64_t blocks =
                    ((bi.xsize + 7ull) / 8ull) * ((bi.ysize + 7ull) / 8ull) * bi.num_color_channels;
                if (blocks * kBytesPerBlock > kMaxCoefficientMemory)
                    return make_error(ErrorCode::limit_exceeded,
                                      "jpeg-jxl: image exceeds coefficient memory limit");
                if (blocks > kMaxBlocksPerByte * expected_size)
                    return corrupt("image has more blocks than a JPEG of the recorded size can hold");
            } else if (st == JXL_DEC_JPEG_NEED_MORE_OUTPUT) {
                return corrupt("reconstructed JPEG exceeds recorded size");
            } else if (st == JXL_DEC_FULL_IMAGE) {
                if (!saw_recon)
                    return corrupt("JPEG XL stream carries no JPEG reconstruction metadata");
                const std::size_t rem = JxlDecoderReleaseJPEGBuffer(dec.get());
                written = out.size() - rem;
                saw_full = true;
            } else if (st == JXL_DEC_SUCCESS) {
                break;
            } else {
                return corrupt("JPEG XL decoding failed");
            }
        }
        if (!saw_recon || !saw_full)
            return corrupt("incomplete JPEG XL reconstruction stream");
        if (written != expected_size)
            return corrupt("reconstructed JPEG size differs from the recorded size");
        if (JxlDecoderReleaseInput(dec.get()) != 0)
            return corrupt("trailing data after JPEG XL container");
        out.resize(static_cast<std::size_t>(expected_size));
        return out;
    }

    std::optional<std::uint64_t> working_memory(std::span<const ByteSpan>) const override {
        return std::nullopt; // the size of the image is inside the codestream
    }
};

} // namespace

const StreamTransform& jpeg_jxl() {
    static const JpegJxl t;
    return t;
}

} // namespace packer::transforms
