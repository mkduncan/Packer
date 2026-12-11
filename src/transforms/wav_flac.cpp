// WAVE PCM audio as FLAC (D-0060). The sample frames of a RIFF WAVE file
// with integer PCM samples (8, 16, 24, or 32 bits, 1 to 8 channels) are
// stored as a FLAC stream (RFC 9639) written by libFLAC 1.5.0; everything
// else, headers, other chunks, and a trailing partial frame, stays in the
// first part. The inverse decodes the FLAC stream, which is lossless by
// definition, and writes the samples back in the file's byte order, so any
// FLAC encoder's stream would rebuild the same file: the method stores a
// public format and binds no encoder. libFLAC is built so that its stream
// is the same on every platform (cmake/deps/flac.cmake).
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"
#include "transforms/transforms.hpp"

#include <FLAC/stream_decoder.h>
#include <FLAC/stream_encoder.h>
#include <algorithm>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <vector>

namespace packer::transforms {
namespace {

constexpr std::uint64_t kMinData = 4096;       // smaller sample data does not repay the FLAC stream's headers
constexpr std::uint32_t kFramesPerCall = 4096; // sample frames converted per libFLAC call
constexpr unsigned kLevel = 8;                 // libFLAC's strongest preset (-8)
constexpr std::uint32_t kAnyRate = 44100;      // for files whose rate FLAC cannot record; not used to rebuild

// WAVE_FORMAT_EXTENSIBLE subformat KSDATAFORMAT_SUBTYPE_PCM after its first two bytes (1, 0).
constexpr std::uint8_t kPcmGuidTail[] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80,
                                         0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

struct Layout {
    std::uint64_t data_offset = 0; // first byte of the sample frames
    std::uint64_t frames = 0;      // whole sample frames in the audio data chunk
    unsigned channels = 0;
    unsigned bytes = 0; // per sample
    std::uint32_t rate = 0;
    bool big_endian = false;  // v2: 16/24/32-bit big-endian (AIFF / AIFC NONE/twos)
    bool signed_8bit = false; // v2: signed 8-bit two's complement (AIFF / AIFC NONE/twos/sowt)
    std::uint64_t pcm_size() const { return frames * channels * bytes; }
};

std::uint16_t le16(ByteSpan b, std::size_t i) {
    return static_cast<std::uint16_t>(b[i] | b[i + 1] << 8);
}
std::uint16_t be16(ByteSpan b, std::size_t i) {
    return static_cast<std::uint16_t>((b[i] << 8) | b[i + 1]);
}
std::uint32_t le32(ByteSpan b, std::size_t i) {
    return static_cast<std::uint32_t>(b[i]) | static_cast<std::uint32_t>(b[i + 1]) << 8 |
           static_cast<std::uint32_t>(b[i + 2]) << 16 | static_cast<std::uint32_t>(b[i + 3]) << 24;
}
std::uint32_t be32(ByteSpan b, std::size_t i) {
    return static_cast<std::uint32_t>(b[i]) << 24 | static_cast<std::uint32_t>(b[i + 1]) << 16 |
           static_cast<std::uint32_t>(b[i + 2]) << 8 | static_cast<std::uint32_t>(b[i + 3]);
}
bool tag(ByteSpan b, std::size_t i, const char (&t)[5]) {
    return std::memcmp(b.data() + i, t, 4) == 0;
}

std::uint32_t parse_ieee80_rate(ByteSpan b, std::size_t i) {
    const unsigned exp = (static_cast<unsigned>(b[i] & 0x7Fu) << 8) | b[i + 1];
    const std::uint32_t mant = be32(b, i + 2);
    if (exp < 16383 || exp > 16383 + 20 || (mant & 0x80000000u) == 0)
        return kAnyRate;
    return mant >> (31 - (exp - 16383));
}

std::optional<Layout> parse_aiff(ByteSpan in) {
    if (in.size() < 12 || !tag(in, 0, "FORM"))
        return std::nullopt;
    const bool aiff = tag(in, 8, "AIFF");
    const bool aifc = tag(in, 8, "AIFC");
    if (!aiff && !aifc)
        return std::nullopt;
    Layout l;
    bool comm = false;
    std::uint64_t comm_frames = 0;
    std::optional<std::pair<std::size_t, std::uint64_t>> ssnd;
    for (std::size_t at = 12; at + 8 <= in.size();) {
        const std::uint64_t size = be32(in, at + 4);
        const std::size_t body = at + 8;
        if (tag(in, at, "SSND")) {
            if (ssnd || in.size() - body < 8 || size < 8)
                return std::nullopt;
            ssnd = std::pair{body, size};
            if (comm)
                break;
            if (size > in.size() - body)
                return std::nullopt;
        } else {
            if (size > in.size() - body)
                return std::nullopt;
            if (tag(in, at, "COMM")) {
                if (comm || size < (aifc ? 22u : 18u))
                    return std::nullopt;
                const unsigned channels = be16(in, body);
                comm_frames = be32(in, body + 2);
                const unsigned bits = be16(in, body + 6);
                if (channels < 1 || channels > FLAC__MAX_CHANNELS)
                    return std::nullopt;
                if (bits != 8 && bits != 16 && bits != 24 && bits != 32)
                    return std::nullopt;
                bool be = true;
                bool s8 = true;
                if (aifc) {
                    if (tag(in, body + 18, "NONE") || tag(in, body + 18, "twos")) {
                        be = true;
                        s8 = true;
                    } else if (tag(in, body + 18, "sowt")) {
                        be = false;
                        s8 = true;
                    } else if (tag(in, body + 18, "raw ") && bits == 8) {
                        be = false;
                        s8 = false;
                    } else {
                        return std::nullopt;
                    }
                }
                l.channels = channels;
                l.bytes = bits / 8;
                l.rate = parse_ieee80_rate(in, body + 8);
                l.big_endian = l.bytes > 1 && be;
                l.signed_8bit = l.bytes == 1 && s8;
                comm = true;
                if (ssnd)
                    break;
            }
        }
        const std::uint64_t step = size + (size & 1u);
        if (step > in.size() - body)
            break;
        at = body + static_cast<std::size_t>(step);
    }
    if (!comm || !ssnd)
        return std::nullopt;
    const std::size_t body = ssnd->first;
    const std::uint64_t size = ssnd->second;
    const std::uint64_t ssnd_off = be32(in, body);
    if (8ull + ssnd_off > size || 8ull + ssnd_off > in.size() - body)
        return std::nullopt;
    l.data_offset = body + 8 + ssnd_off;
    const std::uint64_t avail = std::min<std::uint64_t>(size - 8 - ssnd_off, in.size() - l.data_offset);
    l.frames = std::min<std::uint64_t>(comm_frames, avail / (std::uint64_t{l.channels} * l.bytes));
    return l;
}

// The PCM layout of a RIFF WAVE or IFF AIFF/AIFC file whose chunks before the
// sample data chunk lie within the input, or nothing. A data chunk cut short
// (an interrupted recording) keeps the whole sample frames the input holds.
std::optional<Layout> parse(ByteSpan in) {
    if (auto aiff = parse_aiff(in))
        return aiff;
    if (in.size() < 12 || !tag(in, 0, "RIFF") || !tag(in, 8, "WAVE"))
        return std::nullopt;
    Layout l;
    bool fmt = false;
    for (std::size_t at = 12; at + 8 <= in.size();) {
        const std::uint64_t size = le32(in, at + 4);
        const std::size_t body = at + 8;
        if (tag(in, at, "data")) {
            if (!fmt)
                return std::nullopt;
            l.data_offset = body;
            l.frames =
                std::min<std::uint64_t>(size, in.size() - body) / (std::uint64_t{l.channels} * l.bytes);
            return l;
        }
        if (size > in.size() - body)
            return std::nullopt;
        if (tag(in, at, "fmt ")) {
            if (size < 16 || fmt)
                return std::nullopt;
            const std::uint16_t format = le16(in, body);
            const unsigned channels = le16(in, body + 2), align = le16(in, body + 12),
                           bits = le16(in, body + 14);
            if (format == 0xFFFE) {
                if (size < 40 || le16(in, body + 24) != 1 ||
                    std::memcmp(in.data() + body + 26, kPcmGuidTail, sizeof kPcmGuidTail) != 0)
                    return std::nullopt;
            } else if (format != 1) {
                return std::nullopt;
            }
            if (channels < 1 || channels > FLAC__MAX_CHANNELS)
                return std::nullopt;
            if (bits != 8 && bits != 16 && bits != 24 && bits != 32)
                return std::nullopt;
            if (align != channels * bits / 8)
                return std::nullopt;
            l.channels = channels;
            l.bytes = bits / 8;
            l.rate = le32(in, body + 4);
            fmt = true;
        }
        at = body + static_cast<std::size_t>(size) + (size & 1);
    }
    return std::nullopt;
}

// One sample as FLAC's signed value (8-bit WAVE samples are unsigned; 8-bit AIFF samples are signed).
FLAC__int32 sample(const std::uint8_t* p, const Layout& l) {
    switch (l.bytes) {
    case 1:
        return l.signed_8bit ? static_cast<FLAC__int32>(static_cast<std::int8_t>(p[0]))
                             : static_cast<FLAC__int32>(p[0]) - 128;
    case 2:
        return l.big_endian ? static_cast<std::int16_t>((p[0] << 8) | p[1])
                            : static_cast<std::int16_t>(p[0] | (p[1] << 8));
    case 3:
        return l.big_endian ? (static_cast<FLAC__int32>(static_cast<std::uint32_t>(p[0]) << 24 |
                                                        static_cast<std::uint32_t>(p[1]) << 16 |
                                                        static_cast<std::uint32_t>(p[2]) << 8) >>
                               8)
                            : (static_cast<FLAC__int32>(static_cast<std::uint32_t>(p[0]) << 8 |
                                                        static_cast<std::uint32_t>(p[1]) << 16 |
                                                        static_cast<std::uint32_t>(p[2]) << 24) >>
                               8);
    default:
        return l.big_endian ? static_cast<FLAC__int32>(be32(ByteSpan(p, 4), 0))
                            : static_cast<FLAC__int32>(le32(ByteSpan(p, 4), 0));
    }
}

void put(std::uint8_t* p, FLAC__int32 v, const Layout& l) {
    if (l.bytes == 1) {
        p[0] = l.signed_8bit ? static_cast<std::uint8_t>(v) : static_cast<std::uint8_t>(v + 128);
        return;
    }
    const auto u = static_cast<std::uint32_t>(v);
    if (l.big_endian) {
        for (unsigned i = 0; i < l.bytes; ++i)
            p[l.bytes - 1 - i] = static_cast<std::uint8_t>(u >> (8 * i));
    } else {
        for (unsigned i = 0; i < l.bytes; ++i)
            p[i] = static_cast<std::uint8_t>(u >> (8 * i));
    }
}

struct EncoderDeleter {
    void operator()(FLAC__StreamEncoder* e) const noexcept { FLAC__stream_encoder_delete(e); }
};
struct DecoderDeleter {
    void operator()(FLAC__StreamDecoder* d) const noexcept { FLAC__stream_decoder_delete(d); }
};

// The encoder's output; it seeks back to complete STREAMINFO at the end.
struct Sink {
    Bytes out;
    std::size_t pos = 0;
};

FLAC__StreamEncoderWriteStatus sink_write(const FLAC__StreamEncoder*, const FLAC__byte buffer[], size_t bytes,
                                          uint32_t, uint32_t, void* client) {
    auto& s = *static_cast<Sink*>(client);
    if (s.pos + bytes > s.out.size())
        s.out.resize(s.pos + bytes);
    std::memcpy(s.out.data() + s.pos, buffer, bytes);
    s.pos += bytes;
    return FLAC__STREAM_ENCODER_WRITE_STATUS_OK;
}
FLAC__StreamEncoderSeekStatus sink_seek(const FLAC__StreamEncoder*, FLAC__uint64 offset, void* client) {
    auto& s = *static_cast<Sink*>(client);
    if (offset > s.out.size())
        return FLAC__STREAM_ENCODER_SEEK_STATUS_ERROR;
    s.pos = static_cast<std::size_t>(offset);
    return FLAC__STREAM_ENCODER_SEEK_STATUS_OK;
}
FLAC__StreamEncoderTellStatus sink_tell(const FLAC__StreamEncoder*, FLAC__uint64* offset, void* client) {
    *offset = static_cast<const Sink*>(client)->pos;
    return FLAC__STREAM_ENCODER_TELL_STATUS_OK;
}

Result<Bytes> encode(ByteSpan pcm, const Layout& l, const std::stop_token& stop) {
    std::unique_ptr<FLAC__StreamEncoder, EncoderDeleter> e(FLAC__stream_encoder_new());
    if (!e)
        return make_error(ErrorCode::out_of_memory, "wav-flac: cannot create the FLAC encoder");
    FLAC__StreamEncoder* enc = e.get();
    const bool set = FLAC__stream_encoder_set_streamable_subset(enc, false) &&
                     FLAC__stream_encoder_set_channels(enc, l.channels) &&
                     FLAC__stream_encoder_set_bits_per_sample(enc, l.bytes * 8) &&
                     FLAC__stream_encoder_set_sample_rate(
                         enc, l.rate >= 1 && l.rate <= FLAC__MAX_SAMPLE_RATE ? l.rate : kAnyRate) &&
                     FLAC__stream_encoder_set_compression_level(enc, kLevel) &&
                     FLAC__stream_encoder_set_total_samples_estimate(enc, l.frames);
    Sink sink;
    if (!set || FLAC__stream_encoder_init_stream(enc, sink_write, sink_seek, sink_tell, nullptr, &sink) !=
                    FLAC__STREAM_ENCODER_INIT_STATUS_OK)
        return make_error(ErrorCode::internal, "wav-flac: cannot set up the FLAC encoder");
    std::vector<FLAC__int32> buf(static_cast<std::size_t>(kFramesPerCall) * l.channels);
    const std::size_t frame_bytes = static_cast<std::size_t>(l.channels) * l.bytes;
    for (std::uint64_t f = 0; f < l.frames;) {
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(kFramesPerCall, l.frames - f));
        const std::uint8_t* p = pcm.data() + f * frame_bytes;
        for (std::size_t i = 0; i < static_cast<std::size_t>(n) * l.channels; ++i, p += l.bytes)
            buf[i] = sample(p, l);
        if (!FLAC__stream_encoder_process_interleaved(enc, buf.data(), n))
            return make_error(ErrorCode::internal, "wav-flac: FLAC encoding failed");
        f += n;
    }
    if (!FLAC__stream_encoder_finish(enc))
        return make_error(ErrorCode::internal, "wav-flac: FLAC encoding failed");
    return std::move(sink.out);
}

// The decoder's input and the samples it writes back.
struct Source {
    ByteSpan in;
    std::size_t pos = 0;
    Layout l;
    std::uint8_t* pcm = nullptr;
    std::uint64_t frames = 0; // decoded so far
    bool bad = false;
};

FLAC__StreamDecoderReadStatus source_read(const FLAC__StreamDecoder*, FLAC__byte buffer[], size_t* bytes,
                                          void* client) {
    auto& s = *static_cast<Source*>(client);
    const std::size_t n = std::min(*bytes, s.in.size() - s.pos);
    if (n > 0)
        std::memcpy(buffer, s.in.data() + s.pos, n);
    s.pos += n;
    *bytes = n;
    return n ? FLAC__STREAM_DECODER_READ_STATUS_CONTINUE : FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
}

FLAC__StreamDecoderWriteStatus source_write(const FLAC__StreamDecoder*, const FLAC__Frame* frame,
                                            const FLAC__int32* const buffer[], void* client) {
    auto& s = *static_cast<Source*>(client);
    const std::uint32_t n = frame->header.blocksize;
    if (frame->header.channels != s.l.channels || frame->header.bits_per_sample != s.l.bytes * 8 ||
        n > s.l.frames - s.frames) {
        s.bad = true;
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    const std::size_t frame_bytes = static_cast<std::size_t>(s.l.channels) * s.l.bytes;
    std::uint8_t* p = s.pcm + s.frames * frame_bytes;
    for (std::uint32_t i = 0; i < n; ++i)
        for (unsigned c = 0; c < s.l.channels; ++c, p += s.l.bytes)
            put(p, buffer[c][i], s.l);
    s.frames += n;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}

void source_metadata(const FLAC__StreamDecoder*, const FLAC__StreamMetadata* m, void* client) {
    auto& s = *static_cast<Source*>(client);
    if (m->type != FLAC__METADATA_TYPE_STREAMINFO)
        return;
    const auto& i = m->data.stream_info;
    if (i.channels != s.l.channels || i.bits_per_sample != s.l.bytes * 8 || i.total_samples != s.l.frames)
        s.bad = true;
}

void source_error(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void* client) {
    static_cast<Source*>(client)->bad = true;
}

class WavFlac final : public StreamTransform {
public:
    const MethodInfo& info() const override {
        static const MethodInfo i = [] {
            MethodInfo m;
            m.id = method_id::wav_flac;
            m.version = 2;
            m.kind = MethodKind::transform;
            m.key = "wav-flac";
            m.display_name = "WAVE PCM audio as FLAC (libFLAC 1.5.0)";
            m.family = "format-specific lossless audio coding";
            m.library = "libFLAC";
            m.library_version = "1.5.0";
            m.license = "BSD-3-Clause";
            m.tier = Tier::extended;
            m.speed_note = "forward: libFLAC level 8 without SIMD (about 8 MB/s); inverse: FLAC decoding";
            m.memory_note = "whole file in memory, plus the FLAC stream and about 1 MB of libFLAC state";
            m.suitable_for = "uncompressed WAVE and AIFF/AIFC files with 8-, 16-, 24-, or 32-bit integer "
                             "samples, 1 to 8 channels";
            m.decoder_note = "any FLAC decoder (RFC 9639); parts and parameters in docs/format/methods.md";
            m.whole_buffer = true;
            m.safe_for_untrusted = true;
            m.pinned_encoder = false;
            m.stable_public_format = true;
            m.max_input = 256ull << 20;
            return m;
        }();
        return i;
    }

    Result<std::optional<TransformOutput>> forward(ByteSpan input,
                                                   const TransformContext& ctx) const override {
        if (input.size() > info().max_input)
            return std::optional<TransformOutput>{};
        const auto l = parse(input);
        if (!l || l->pcm_size() < kMinData)
            return std::optional<TransformOutput>{};
        const ByteSpan pcm =
            input.subspan(static_cast<std::size_t>(l->data_offset), static_cast<std::size_t>(l->pcm_size()));
        PACKER_TRY_ASSIGN(Bytes flac, encode(pcm, *l, ctx.stop));
        if (flac.size() >= pcm.size())
            return std::optional<TransformOutput>{};
        TransformOutput out;
        Writer w;
        w.varint(l->data_offset);
        w.varint(l->frames);
        const auto ch_flags = static_cast<std::uint8_t>(l->channels | (l->big_endian ? 0x80u : 0u) |
                                                        (l->signed_8bit ? 0x40u : 0u));
        w.u8(ch_flags);
        w.u8(static_cast<std::uint8_t>(l->bytes));
        out.params = w.take();
        Bytes rest(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(l->data_offset));
        rest.insert(rest.end(), input.begin() + static_cast<std::ptrdiff_t>(l->data_offset + l->pcm_size()),
                    input.end());
        out.note =
            std::format("{} channel{}, {}-bit, {} sample frames: {} PCM bytes as {} FLAC bytes", l->channels,
                        l->channels == 1 ? "" : "s", l->bytes * 8, l->frames, pcm.size(), flac.size());
        out.parts.push_back(std::move(rest));
        out.parts.push_back(std::move(flac));
        return std::optional<TransformOutput>(std::move(out));
    }

    Result<Bytes> inverse(std::span<const ByteSpan> parts, ByteSpan params, std::uint64_t expected_size,
                          const TransformContext& ctx) const override {
        auto corrupt = [](const std::string& what) {
            return make_error(ErrorCode::corrupt, "wav-flac: " + what);
        };
        if (parts.size() != 2)
            return corrupt("expected 2 parts");
        Reader r(params, "wav-flac parameters");
        Layout l;
        PACKER_TRY_ASSIGN(l.data_offset, r.varint());
        PACKER_TRY_ASSIGN(l.frames, r.varint());
        PACKER_TRY_ASSIGN(const std::uint8_t channels_byte, r.u8());
        PACKER_TRY_ASSIGN(const std::uint8_t bytes, r.u8());
        PACKER_TRY_STATUS(r.expect_end());
        const std::uint16_t ver = ctx.method_version == 0 ? 2 : ctx.method_version;
        if ((channels_byte & 0xC0u) != 0 && ver < 2)
            return corrupt("v2 AIFF sample flags in a v1 wav-flac stream");
        l.big_endian = (channels_byte & 0x80u) != 0;
        l.signed_8bit = (channels_byte & 0x40u) != 0;
        l.channels = channels_byte & 0x3Fu;
        l.bytes = bytes;
        if (l.channels < 1 || l.channels > FLAC__MAX_CHANNELS || l.bytes < 1 || l.bytes > 4)
            return corrupt("invalid sample format");
        if ((l.big_endian && l.bytes == 1) || (l.signed_8bit && l.bytes != 1))
            return corrupt("invalid sample byte-order or sign flags");
        const ByteSpan rest = parts[0];
        if (l.data_offset > rest.size())
            return corrupt("sample data offset out of range");
        if (l.frames > expected_size / (std::uint64_t{l.channels} * l.bytes) ||
            rest.size() + l.pcm_size() != expected_size)
            return corrupt("sizes differ from the recorded size");
        Bytes out(static_cast<std::size_t>(expected_size));
        std::memcpy(out.data(), rest.data(), static_cast<std::size_t>(l.data_offset));
        std::memcpy(out.data() + l.data_offset + l.pcm_size(), rest.data() + l.data_offset,
                    rest.size() - static_cast<std::size_t>(l.data_offset));
        std::unique_ptr<FLAC__StreamDecoder, DecoderDeleter> d(FLAC__stream_decoder_new());
        if (!d)
            return make_error(ErrorCode::out_of_memory, "wav-flac: cannot create the FLAC decoder");
        Source s{parts[1], 0, l, out.data() + l.data_offset};
        if (FLAC__stream_decoder_init_stream(d.get(), source_read, nullptr, nullptr, nullptr, nullptr,
                                             source_write, source_metadata, source_error,
                                             &s) != FLAC__STREAM_DECODER_INIT_STATUS_OK)
            return make_error(ErrorCode::internal, "wav-flac: cannot set up the FLAC decoder");
        if (ctx.stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        const bool ok = FLAC__stream_decoder_process_until_end_of_stream(d.get());
        const FLAC__StreamDecoderState state = FLAC__stream_decoder_get_state(d.get());
        if (state == FLAC__STREAM_DECODER_MEMORY_ALLOCATION_ERROR)
            return make_error(ErrorCode::out_of_memory, "wav-flac: out of memory decoding the FLAC stream");
        if (!ok || s.bad || state != FLAC__STREAM_DECODER_END_OF_STREAM)
            return corrupt("malformed FLAC stream");
        if (s.frames != l.frames)
            return corrupt("FLAC stream holds fewer sample frames than recorded");
        return out;
    }
};

} // namespace

const StreamTransform& wav_flac() {
    static const WavFlac t;
    return t;
}

} // namespace packer::transforms
