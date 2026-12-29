// WAVE and AIFF/AIFC PCM audio as TAK-X (D-0099). The sample frames of a file
// with integer PCM samples (8, 16, 24, or 32 bits, 1 to 8 channels) are
// stored as a TKX2 stream written by TAK-X 2.16.0; everything else stays in
// the first part, as in wav-flac. The inverse decodes the stream, which is
// lossless by definition, so any TAK-X encoder's stream would rebuild the same
// file: the method binds no encoder. TAK-X writes the same bytes on every
// platform, with every number of threads, and with or without SIMD.
#include "core/serialize.hpp"
#include "core/system_info.hpp"
#include "registry/method_ids.hpp"
#include "transforms/pcm_file.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <takx/takx.h>
#include <vector>

namespace packer::transforms {
namespace {

constexpr int kPreset = 1;
constexpr std::uint32_t kMaxRate = 768000; // the highest sample rate TAK-X records
constexpr unsigned kMaxThreads = 16;
constexpr std::uint64_t kRoomyLimit = std::uint64_t{2} << 30; // of memory; the optimizer has the same
constexpr std::uint32_t kFramesPerStep = 1u << 16;            // sample frames handed to TAK-X at once

constexpr takx_sample_format kFormats[] = {TAKX_SAMPLE_INT8, TAKX_SAMPLE_INT16, TAKX_SAMPLE_INT24,
                                           TAKX_SAMPLE_INT32};

struct EncoderDeleter {
    void operator()(takx_encoder* e) const noexcept { takx_encoder_destroy(e); }
};
struct DecoderDeleter {
    void operator()(takx_decoder* d) const noexcept { takx_decoder_close(d); }
};

// Turns the file's samples into those of TAK-X (little-endian, 8 bits
// unsigned), and back.
void convert(std::uint8_t* p, std::size_t size, const PcmLayout& l) {
    if (l.signed_8bit) {
        for (std::size_t i = 0; i < size; ++i)
            p[i] ^= 0x80;
    } else if (l.big_endian) {
        for (std::size_t i = 0; i < size; i += l.bytes)
            std::reverse(p + i, p + i + l.bytes);
    }
}

struct Sink {
    Bytes out;
    bool out_of_memory = false;
};

std::int64_t sink_write(void* user, const void* src, std::size_t bytes) {
    auto& s = *static_cast<Sink*>(user);
    try {
        const std::size_t old = s.out.size();
        s.out.resize(old + bytes);
        std::memcpy(s.out.data() + old, src, bytes);
        return static_cast<std::int64_t>(bytes);
    } catch (const std::bad_alloc&) {
        s.out_of_memory = true;
        return -1;
    }
}

struct Source {
    ByteSpan in;
    std::size_t pos = 0;
};

std::int64_t source_read(void* user, void* dst, std::size_t bytes) {
    auto& s = *static_cast<Source*>(user);
    const std::size_t n = std::min(bytes, s.in.size() - s.pos);
    if (n > 0)
        std::memcpy(dst, s.in.data() + s.pos, n);
    s.pos += n;
    return static_cast<std::int64_t>(n);
}

Result<Bytes> encode(ByteSpan pcm, const PcmLayout& l, const TransformContext& ctx) {
    takx_encoder_config cfg;
    takx_encoder_config_init(&cfg);
    cfg.sample_format = kFormats[l.bytes - 1];
    cfg.channels = static_cast<std::uint16_t>(l.channels);
    cfg.sample_rate = l.rate >= 1 && l.rate <= kMaxRate ? l.rate : kDefaultRate;
    cfg.total_samples = l.frames;
    cfg.preset = kPreset;
    // Under a tight limit there may be no memory for the stacks of the library's own threads, and Windows
    // then ends the process.
    const std::uint64_t limit = sysinfo::process_memory_limit_bytes();
    cfg.threads =
        limit != 0 && limit < kRoomyLimit ? 1 : static_cast<int>(std::clamp(ctx.threads, 1u, kMaxThreads));
    cfg.write_seek_table = 0;
    cfg.write_md5 = 0; // the archive has a BLAKE3 digest of the file
    Sink sink;
    const takx_encoder_callbacks cb{sink_write, nullptr, &sink};
    takx_encoder* raw = nullptr;
    takx_status st = takx_encoder_create(&cb, &cfg, &raw);
    const std::unique_ptr<takx_encoder, EncoderDeleter> enc(raw);
    const std::size_t frame_bytes = std::size_t{l.channels} * l.bytes;
    Bytes converted;
    for (std::uint64_t f = 0; st == TAKX_OK && f < l.frames;) {
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(kFramesPerStep, l.frames - f));
        ByteSpan step = pcm.subspan(static_cast<std::size_t>(f) * frame_bytes, n * frame_bytes);
        if (l.signed_8bit || l.big_endian) {
            converted.assign(step.begin(), step.end());
            convert(converted.data(), converted.size(), l);
            step = converted;
        }
        st = takx_encoder_write_frames(enc.get(), step.data(), n);
        f += n;
    }
    if (st == TAKX_OK)
        st = takx_encoder_finish(enc.get());
    if (sink.out_of_memory || st == TAKX_ERR_NO_MEMORY)
        return make_error(ErrorCode::out_of_memory, "wav-takx: out of memory encoding the TAK-X stream");
    if (st != TAKX_OK)
        return make_error(ErrorCode::internal,
                          std::format("wav-takx: TAK-X encoding failed ({})", takx_status_string(st)));
    return std::move(sink.out);
}

class WavTakx final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::wav_takx;
            m.version = 1;
            m.kind = MethodKind::transform;
            m.key = "wav-takx";
            m.display_name = "WAVE PCM audio as TAK-X (TAK-X 2.16.0)";
            m.family = "format-specific lossless audio coding";
            m.library = "TAK-X";
            m.library_version = "2.16.0";
            m.license = "MIT";
            m.tier = Tier::extended;
            m.speed_note = "forward: TAK-X preset 1; inverse: TAK-X decoding";
            m.memory_note = "whole file in memory, plus the TAK-X stream and a few MB for each thread";
            m.suitable_for = "uncompressed WAVE and AIFF/AIFC files with 8-, 16-, 24-, or 32-bit integer "
                             "samples, 1 to 8 channels";
            m.decoder_note = "a TAK-X decoder (TKX2); parts and parameters in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = false;
            m.max_input = 256ull << 20;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() > info().max_input)
            return std::optional<TransformOutput>{};
        const auto l = parse_pcm_file(input);
        if (!l || l->pcm_size() < kMinPcmData)
            return std::optional<TransformOutput>{};
        const ByteSpan pcm =
            input.subspan(static_cast<std::size_t>(l->data_offset), static_cast<std::size_t>(l->pcm_size()));
        PACKER_TRY_ASSIGN(Bytes takx, encode(pcm, *l, ctx));
        if (takx.size() >= pcm.size())
            return std::optional<TransformOutput>{};
        TransformOutput out;
        out.params = pcm_params(*l);
        out.note =
            std::format("{} channel{}, {}-bit, {} sample frames: {} PCM bytes as {} TAK-X bytes", l->channels,
                        l->channels == 1 ? "" : "s", l->bytes * 8, l->frames, pcm.size(), takx.size());
        out.parts.push_back(without_samples(input, *l));
        out.parts.push_back(std::move(takx));
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "wav-takx: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        PACKER_TRY_ASSIGN(const PcmLayout l,
                          read_pcm_params(params, "wav-takx", true, parts[0].size(), expected_size));
        Bytes out = with_gap_for_samples(parts[0], l, expected_size);

        Source s{parts[1]};
        const takx_decoder_callbacks cb{source_read, nullptr, &s};
        takx_decoder* raw = nullptr;
        takx_status st = takx_decoder_open(&cb, nullptr, &raw);
        const std::unique_ptr<takx_decoder, DecoderDeleter> dec(raw);
        takx_stream_info info{};
        if (st == TAKX_OK)
            st = takx_decoder_get_info(dec.get(), &info);
        if (st == TAKX_OK && (info.channels != l.channels || info.sample_format != kFormats[l.bytes - 1] ||
                              info.is_lossy != 0 || info.total_samples != l.frames))
            return corrupt("the TAK-X stream has another sample format or length than recorded");
        std::uint8_t* p = out.data() + l.data_offset;
        const std::size_t frame_bytes = std::size_t{l.channels} * l.bytes;
        std::uint64_t done = 0;
        while (st == TAKX_OK && done < l.frames) {
            if (ctx.stop.stop_requested())
                return make_error(ErrorCode::cancelled, "cancelled");
            std::size_t got = 0;
            st = takx_decoder_read_frames(
                dec.get(), p,
                static_cast<std::size_t>(std::min<std::uint64_t>(kFramesPerStep, l.frames - done)), &got);
            if (st == TAKX_OK && got == 0)
                return corrupt("the TAK-X stream holds fewer sample frames than recorded");
            convert(p, got * frame_bytes, l);
            p += got * frame_bytes;
            done += got;
        }
        // The footer, which TAK-X checks, and nothing after it.
        std::uint8_t extra[std::size_t{kMaxPcmChannels} * 4];
        std::size_t more = 0;
        if (st == TAKX_OK)
            st = takx_decoder_read_frames(dec.get(), extra, 1, &more);
        if (st == TAKX_ERR_NO_MEMORY)
            return make_error(ErrorCode::out_of_memory, "wav-takx: out of memory decoding the TAK-X stream");
        if (st != TAKX_OK)
            return corrupt(std::format("malformed TAK-X stream ({})", takx_status_string(st)));
        if (more != 0 || s.pos != s.in.size())
            return corrupt("data after the end of the TAK-X stream");
        return out;
    }
};

} // namespace

const StreamTransform& wav_takx() {
    static const WavTakx t;
    return t;
}

} // namespace packer::transforms
