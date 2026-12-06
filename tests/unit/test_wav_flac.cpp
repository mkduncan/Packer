// WAVE PCM audio as FLAC (D-0060): every sample size and both PCM format
// tags are rebuilt exactly, with the samples checked against libFLAC's own
// decoding of the stored stream, also from a data chunk cut short; the
// transform leaves other audio alone;
// malformed parts and parameters fail cleanly; archives store WAVE files
// through it and extract them exactly.
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <FLAC/stream_decoder.h>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <string>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::wav_flac();
}

void le(Bytes& b, std::uint64_t v, int n) {
    for (int i = 0; i < n; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void be(Bytes& b, std::uint64_t v, int n) {
    for (int i = n - 1; i >= 0; --i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void chunk(Bytes& b, const char* id, const Bytes& body) {
    b.insert(b.end(), id, id + 4);
    le(b, body.size(), 4);
    b.insert(b.end(), body.begin(), body.end());
    if (body.size() & 1)
        b.push_back(0);
}

void aiff_chunk(Bytes& b, const char* id, const Bytes& body) {
    b.insert(b.end(), id, id + 4);
    be(b, body.size(), 4);
    b.insert(b.end(), body.begin(), body.end());
    if (body.size() & 1)
        b.push_back(0);
}

struct Wave {
    unsigned bits = 16, channels = 2;
    std::uint32_t frames = 6000;
    std::uint16_t tag = 1;      // 1 PCM, 0xFFFE extensible, others not PCM
    std::size_t partial = 0;    // bytes of an incomplete sample frame at the end of the data chunk
    bool chunks_around = false; // LIST chunks before and after the data chunk
    bool noise = false;         // full-scale random samples instead of tones
};

// The sample value of frame f, channel c for the wave's sample size.
std::int64_t value(const Wave& w, std::uint32_t f, unsigned c, std::uint32_t& rng) {
    const double full = std::ldexp(1.0, static_cast<int>(w.bits) - 1) - 1;
    if (w.noise) {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<std::int64_t>(std::llround((rng / 4294967296.0 * 2 - 1) * full));
    }
    const double t = f / 8000.0;
    const double s = 0.6 * std::sin(2 * 3.141592653589793 * (220 + 110 * c) * t) +
                     0.2 * std::sin(2 * 3.141592653589793 * 1375 * t);
    rng = rng * 1664525u + 1013904223u;
    return std::llround(s * full) + static_cast<std::int64_t>(rng >> 29) - 4;
}

struct Built {
    Bytes file, header_and_tail;
    std::vector<std::int64_t> samples; // interleaved, signed
};

Built wave(const Wave& w) {
    Built r;
    const unsigned bytes = w.bits / 8;
    Bytes fmt;
    le(fmt, w.tag, 2);
    le(fmt, w.channels, 2);
    le(fmt, 8000, 4);
    le(fmt, 8000ull * w.channels * bytes, 4);
    le(fmt, w.channels * bytes, 2);
    le(fmt, w.bits, 2);
    if (w.tag == 0xFFFE) {
        le(fmt, 22, 2);
        le(fmt, w.bits, 2);
        le(fmt, 0, 4);
        const std::uint8_t guid[] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                     0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        fmt.insert(fmt.end(), guid, guid + 16);
    }
    Bytes data;
    std::uint32_t rng = 12345;
    for (std::uint32_t f = 0; f < w.frames; ++f)
        for (unsigned c = 0; c < w.channels; ++c) {
            const std::int64_t v = value(w, f, c, rng);
            r.samples.push_back(v);
            le(data, bytes == 1 ? static_cast<std::uint64_t>(v + 128) : static_cast<std::uint64_t>(v),
               static_cast<int>(bytes));
        }
    for (std::size_t i = 0; i < w.partial; ++i)
        data.push_back(static_cast<std::uint8_t>(0xA0 + i));
    const std::string_view info = "INFOISFT\x07\0\0\0Packer\0";
    Bytes list(info.begin(), info.end());
    Bytes body{'W', 'A', 'V', 'E'};
    chunk(body, "fmt ", fmt);
    if (w.chunks_around)
        chunk(body, "LIST", list);
    const std::size_t data_at = body.size() + 8 + 8; // RIFF header, data chunk header
    chunk(body, "data", data);
    if (w.chunks_around)
        chunk(body, "LIST", list);
    r.file = {'R', 'I', 'F', 'F'};
    le(r.file, body.size(), 4);
    r.file.insert(r.file.end(), body.begin(), body.end());
    const std::size_t pcm = std::size_t(w.frames) * w.channels * bytes;
    r.header_and_tail.assign(r.file.begin(), r.file.begin() + static_cast<std::ptrdiff_t>(data_at));
    r.header_and_tail.insert(r.header_and_tail.end(),
                             r.file.begin() + static_cast<std::ptrdiff_t>(data_at + pcm), r.file.end());
    return r;
}

Built aiff_file(unsigned bits, unsigned channels, std::uint32_t frames, std::string_view comp = "") {
    Built r;
    const unsigned bytes = bits / 8;
    const bool aifc = !comp.empty();
    const bool little = comp == "sowt" || comp == "raw ";
    const bool unsigned8 = comp == "raw ";
    Bytes comm;
    be(comm, channels, 2);
    be(comm, frames, 4);
    be(comm, bits, 2);
    be(comm, 0x400B, 2);
    be(comm, 0xFA000000u, 4);
    be(comm, 0, 4);
    if (aifc) {
        comm.insert(comm.end(), comp.begin(), comp.end());
        comm.push_back(0);
        comm.push_back(0);
    }
    Bytes ssnd;
    be(ssnd, 16, 4); // non-zero SSND alignment offset
    be(ssnd, 0, 4);
    for (int i = 0; i < 16; ++i)
        ssnd.push_back(static_cast<std::uint8_t>(0x30 + i));
    Wave w;
    w.bits = bits;
    w.channels = channels;
    w.frames = frames;
    std::uint32_t rng = 54321;
    for (std::uint32_t f = 0; f < frames; ++f) {
        for (unsigned c = 0; c < channels; ++c) {
            const std::int64_t v = value(w, f, c, rng);
            r.samples.push_back(v);
            if (bytes == 1) {
                ssnd.push_back(static_cast<std::uint8_t>(unsigned8 ? (v + 128) : v));
            } else if (little) {
                le(ssnd, static_cast<std::uint64_t>(v), static_cast<int>(bytes));
            } else {
                be(ssnd, static_cast<std::uint64_t>(v), static_cast<int>(bytes));
            }
        }
    }
    Bytes body = aifc ? Bytes{'A', 'I', 'F', 'C'} : Bytes{'A', 'I', 'F', 'F'};
    if (aifc) {
        Bytes fver;
        be(fver, 0xA2805140u, 4);
        aiff_chunk(body, "FVER", fver);
    }
    aiff_chunk(body, "COMM", comm);
    const std::size_t data_at =
        body.size() + 8 + 8 + 8 + 16; // FORM header + SSND header + offset/blockSize + 16
    aiff_chunk(body, "SSND", ssnd);
    r.file = {'F', 'O', 'R', 'M'};
    be(r.file, body.size(), 4);
    r.file.insert(r.file.end(), body.begin(), body.end());
    const std::size_t pcm = std::size_t(frames) * channels * bytes;
    r.header_and_tail.assign(r.file.begin(), r.file.begin() + static_cast<std::ptrdiff_t>(data_at));
    r.header_and_tail.insert(r.header_and_tail.end(),
                             r.file.begin() + static_cast<std::ptrdiff_t>(data_at + pcm), r.file.end());
    return r;
}

Bytes params(std::uint64_t offset, std::uint64_t frames, unsigned channels, unsigned bytes) {
    Bytes p;
    for (std::uint64_t v : {offset, frames}) {
        do {
            p.push_back(static_cast<std::uint8_t>((v & 0x7F) | (v > 0x7F ? 0x80 : 0)));
            v >>= 7;
        } while (v);
    }
    p.push_back(static_cast<std::uint8_t>(channels));
    p.push_back(static_cast<std::uint8_t>(bytes));
    return p;
}

Result<std::optional<TransformOutput>> forward(const Bytes& in) {
    return tf().forward(in, {});
}

Result<Bytes> inverse(const std::vector<Bytes>& parts, const Bytes& p, std::uint64_t size) {
    std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, p, size, {});
}

// libFLAC's decoding of a stream: interleaved samples, or nothing on error.
struct Decoded {
    std::vector<std::int64_t> samples;
    unsigned channels = 0, bits = 0;
    bool error = false;
};

std::optional<Decoded> flac_decode(const Bytes& flac) {
    struct Ctx {
        const Bytes* in;
        std::size_t pos = 0;
        Decoded d;
    } ctx{&flac};
    auto read = [](const FLAC__StreamDecoder*, FLAC__byte buf[], size_t* n, void* c) {
        auto& x = *static_cast<Ctx*>(c);
        *n = std::min(*n, x.in->size() - x.pos);
        std::memcpy(buf, x.in->data() + x.pos, *n);
        x.pos += *n;
        return *n ? FLAC__STREAM_DECODER_READ_STATUS_CONTINUE
                  : FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM;
    };
    auto write = [](const FLAC__StreamDecoder*, const FLAC__Frame* f, const FLAC__int32* const b[], void* c) {
        auto& x = *static_cast<Ctx*>(c);
        x.d.channels = f->header.channels;
        x.d.bits = f->header.bits_per_sample;
        for (std::uint32_t i = 0; i < f->header.blocksize; ++i)
            for (std::uint32_t ch = 0; ch < f->header.channels; ++ch)
                x.d.samples.push_back(b[ch][i]);
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    };
    auto error = [](const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void* c) {
        static_cast<Ctx*>(c)->d.error = true;
    };
    FLAC__StreamDecoder* d = FLAC__stream_decoder_new();
    const bool ok =
        FLAC__stream_decoder_init_stream(d, read, nullptr, nullptr, nullptr, nullptr, write, nullptr, error,
                                         &ctx) == FLAC__STREAM_DECODER_INIT_STATUS_OK &&
        FLAC__stream_decoder_process_until_end_of_stream(d);
    FLAC__stream_decoder_delete(d);
    if (!ok || ctx.d.error)
        return std::nullopt;
    return ctx.d;
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const stdfs::path& p, ByteSpan b) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-wav-" + std::to_string(rd()) + std::to_string(rd()));
        stdfs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(path_, ec);
    }
    stdfs::path operator/(const char* s) const { return path_ / s; }

private:
    stdfs::path path_;
};

} // namespace

TEST(WavFlac, IsRegisteredAsAStableTransform) {
    const MethodEntry* e = Registry::instance().find("wav-flac");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->transform, &tf());
    EXPECT_EQ(e->info.id, method_id::wav_flac);
    EXPECT_EQ(e->info.id, 0x008A);
    EXPECT_EQ(e->info.version, 2);
    EXPECT_TRUE(Registry::instance().can_decode(0x008A, 1));
    EXPECT_TRUE(Registry::instance().can_decode(0x008A, 2));
    EXPECT_EQ(e->info.kind, MethodKind::transform);
    EXPECT_FALSE(e->info.pinned_encoder);
    EXPECT_TRUE(e->info.safe_for_untrusted);
    EXPECT_TRUE(e->info.stable_public_format);
}

TEST(WavFlac, EverySampleFormatIsRebuiltExactly) {
    for (unsigned bits : {8u, 16u, 24u, 32u})
        for (unsigned channels : {1u, 2u, 6u})
            for (std::uint16_t tag : {std::uint16_t{1}, std::uint16_t{0xFFFE}}) {
                Wave w;
                w.bits = bits;
                w.channels = channels;
                w.tag = tag;
                w.partial = channels * bits / 8 > 1 ? 1 : 0;
                w.chunks_around = tag == 1;
                SCOPED_TRACE(std::format("{} bits, {} channels, tag {:#x}", bits, channels, tag));
                const Built b = wave(w);
                auto f = forward(b.file);
                ASSERT_TRUE(f) << f.error().message;
                ASSERT_TRUE(*f);
                const TransformOutput& o = **f;
                ASSERT_EQ(o.parts.size(), 2u);
                EXPECT_EQ(o.parts[0], b.header_and_tail);
                ASSERT_GE(o.parts[1].size(), 4u);
                EXPECT_EQ(std::memcmp(o.parts[1].data(), "fLaC", 4), 0);
                EXPECT_LT(o.parts[1].size(), b.file.size() - b.header_and_tail.size());
                const auto d = flac_decode(o.parts[1]);
                ASSERT_TRUE(d);
                EXPECT_EQ(d->channels, channels);
                EXPECT_EQ(d->bits, bits);
                EXPECT_EQ(d->samples, b.samples);
                auto back = inverse(o.parts, o.params, b.file.size());
                ASSERT_TRUE(back) << back.error().message;
                EXPECT_EQ(*back, b.file);
            }
}

TEST(WavFlac, ADataChunkCutShortKeepsItsWholeFrames) {
    Wave w;
    w.channels = 1;
    Bytes cut = wave(w).file;
    cut.resize(cut.size() - 2001); // 1000 sample frames and one byte of the next
    auto f = forward(cut);
    ASSERT_TRUE(f) << f.error().message;
    ASSERT_TRUE(*f);
    const TransformOutput& o = **f;
    EXPECT_EQ(o.params, params(44, w.frames - 1001, 1, 2));
    EXPECT_EQ(o.parts[0].size(), 45u); // the header and the partial sample
    auto back = inverse(o.parts, o.params, cut.size());
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, cut);
}

TEST(WavFlac, LeavesOtherAudioAlone) {
    auto applies = [](const Bytes& in) {
        auto f = forward(in);
        EXPECT_TRUE(f) << f.error().message;
        return f && *f;
    };
    Wave w;
    EXPECT_TRUE(applies(wave(w).file));
    for (std::uint16_t tag : {std::uint16_t{2}, std::uint16_t{3}, std::uint16_t{0x55}}) {
        Wave t = w;
        t.tag = tag;
        EXPECT_FALSE(applies(wave(t).file)) << tag;
    }
    Wave small = w;
    small.frames = 1000; // 4000 PCM bytes
    EXPECT_FALSE(applies(wave(small).file));
    Wave noise = w;
    noise.bits = 8;
    noise.noise = true;
    EXPECT_FALSE(applies(wave(noise).file)); // FLAC does not make it smaller
    Bytes odd = wave(w).file;
    odd[34] = 12; // 12 bits per sample
    EXPECT_FALSE(applies(odd));
    Bytes riff = wave(w).file;
    std::memcpy(riff.data() + 8, "AVI ", 4);
    EXPECT_FALSE(applies(riff));
}

TEST(WavFlac, MalformedPartsAndParametersFailCleanly) {
    Wave w;
    w.partial = 3;
    const Built b = wave(w);
    auto f = forward(b.file);
    ASSERT_TRUE(f && *f);
    const TransformOutput o = std::move(**f);
    const std::uint64_t size = b.file.size(), offset = 44, frames = w.frames;
    ASSERT_EQ(o.params, params(offset, frames, 2, 2));
    ASSERT_TRUE(inverse(o.parts, o.params, size));
    auto fails = [&](const std::vector<Bytes>& parts, const Bytes& p, std::uint64_t n) {
        auto r = inverse(parts, p, n);
        return !r && r.error().code == ErrorCode::corrupt;
    };
    EXPECT_TRUE(fails({o.parts[0]}, o.params, size));
    Bytes trailing = o.params;
    trailing.push_back(0);
    EXPECT_TRUE(fails(o.parts, trailing, size));
    EXPECT_TRUE(fails(o.parts, params(offset, frames, 0, 2), size));
    EXPECT_TRUE(fails(o.parts, params(offset, frames, 9, 2), size));
    EXPECT_TRUE(fails(o.parts, params(offset, frames, 2, 5), size));
    EXPECT_TRUE(fails(o.parts, params(o.parts[0].size() + 1, frames, 2, 2), size));
    EXPECT_TRUE(fails(o.parts, params(offset, frames + 1, 2, 2), size));
    EXPECT_TRUE(fails(o.parts, params(offset, frames, 2, 2), size + 1));
    EXPECT_TRUE(fails(o.parts, params(offset, frames * 2, 1, 2), size)); // the stream holds two channels
    EXPECT_TRUE(fails(o.parts, params(offset, frames * 2, 2, 1), size)); // and 16-bit samples
    Bytes cut = o.parts[1];
    cut.resize(cut.size() / 2);
    EXPECT_TRUE(fails({o.parts[0], cut}, o.params, size));
    Bytes garbage = o.parts[1];
    garbage.insert(garbage.end(), {0x12, 0x34, 0x56, 0x78, 0x9A});
    EXPECT_TRUE(fails({o.parts[0], garbage}, o.params, size));
    // STREAMINFO's channel count and sample count, a frame in the middle,
    // and the last frame's CRC.
    for (const auto& [at, bit] :
         {std::pair{std::size_t{20}, 0x02}, std::pair{std::size_t{25}, 0x01},
          std::pair{o.parts[1].size() / 2, 0x10}, std::pair{o.parts[1].size() - 1, 0x10}}) {
        Bytes flipped = o.parts[1];
        flipped[at] ^= static_cast<std::uint8_t>(bit);
        EXPECT_TRUE(fails({o.parts[0], flipped}, o.params, size)) << at;
    }
    EXPECT_TRUE(fails({o.parts[0], {}}, o.params, size));
}

TEST(WavFlac, ArchivesWaveFilesAndExtractThemExactly) {
    TempDir t;
    stdfs::create_directories(t / "in");
    Wave a, c;
    a.frames = 20000;
    c.bits = 24;
    c.channels = 1;
    c.frames = 15000;
    c.chunks_around = true;
    write_file(t / "in/a.wav", wave(a).file);
    write_file(t / "in/c.wav", wave(c).file);
    for (bool on : {true, false}) {
        SCOPED_TRACE(on);
        engine::CreateOptions o;
        o.inputs = {t / "in"};
        o.output = t / "x.pkra";
        o.profile = *config::find_builtin("Maximum");
        // The synthetic tones compress well generically; the guard (D-0061)
        // would keep some of them as they are.
        o.profile.optimization.transform_guard = false;
        o.profile.transforms["wav-flac"] = on;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        auto r = engine::create_archive(o, pr);
        ASSERT_TRUE(r) << r.error().message;
        std::size_t applied = 0;
        std::string notes;
        for (const auto& x : r->transforms) {
            if (x.method == "wav-flac" && x.applied)
                ++applied;
            notes += x.item + " " + x.method + ": " + x.note + "\n";
        }
        EXPECT_EQ(applied, on ? 2u : 0u) << notes;
        stdfs::remove_all(t / "out");
        engine::ExtractOptions eo;
        eo.archive = t / "x.pkra";
        eo.destination = t / "out";
        auto x = engine::extract_archive(eo, pr);
        ASSERT_TRUE(x) << x.error().message;
        EXPECT_EQ(read_file(t / "out/in/a.wav"), read_file(t / "in/a.wav"));
        EXPECT_EQ(read_file(t / "out/in/c.wav"), read_file(t / "in/c.wav"));
    }
}

TEST(WavFlac, AiffAndAifcPcmFormatsAreRebuiltBitExactly) {
    for (unsigned bits : {8u, 16u, 24u, 32u}) {
        for (unsigned channels : {1u, 2u}) {
            SCOPED_TRACE(std::format("AIFF {} bits, {} channels", bits, channels));
            const Built b = aiff_file(bits, channels, 5000);
            auto f = forward(b.file);
            ASSERT_TRUE(f) << f.error().message;
            ASSERT_TRUE(*f);
            const TransformOutput& o = **f;
            EXPECT_EQ(o.parts[0], b.header_and_tail);
            const auto d = flac_decode(o.parts[1]);
            ASSERT_TRUE(d);
            EXPECT_EQ(d->samples, b.samples);
            auto back = inverse(o.parts, o.params, b.file.size());
            ASSERT_TRUE(back) << back.error().message;
            EXPECT_EQ(*back, b.file);

            // Version 1 decoder rejects AIFF/AIFC big-endian / signed-8 flag bits.
            TransformContext v1;
            v1.method_version = 1;
            std::vector<ByteSpan> spans(o.parts.begin(), o.parts.end());
            auto v1_back = tf().inverse(spans, o.params, b.file.size(), v1);
            EXPECT_FALSE(v1_back);
        }
    }

    for (const auto& [comp, bits] :
         {std::pair{std::string_view{"NONE"}, 16u}, std::pair{std::string_view{"twos"}, 24u},
          std::pair{std::string_view{"sowt"}, 16u}, std::pair{std::string_view{"raw "}, 8u}}) {
        SCOPED_TRACE(std::format("AIFC {} {} bits", comp, bits));
        const Built b = aiff_file(bits, 2, 5000, comp);
        auto f = forward(b.file);
        ASSERT_TRUE(f && *f);
        auto back = inverse((*f)->parts, (*f)->params, b.file.size());
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, b.file);
    }

    // Compressed AIFC ("ulaw") is left untouched.
    const Built ulaw = aiff_file(16, 2, 5000, "ulaw");
    auto uf = forward(ulaw.file);
    ASSERT_TRUE(uf);
    EXPECT_FALSE(*uf);

    // End-to-end archive creation and extraction of AIFF/AIFC files.
    TempDir t;
    stdfs::create_directories(t / "in");
    const Bytes aiff16 = aiff_file(16, 2, 12000).file;
    const Bytes aifc24 = aiff_file(24, 1, 12000, "sowt").file;
    write_file(t / "in/lead.aiff", aiff16);
    write_file(t / "in/voice.aifc", aifc24);
    engine::CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "audio.pkra";
    co.profile = *config::find_builtin("Maximum");
    co.profile.optimization.transform_guard = false;
    co.deterministic = true;
    co.overwrite = true;
    engine::Progress pr;
    auto cr = engine::create_archive(co, pr);
    ASSERT_TRUE(cr) << cr.error().message;
    std::size_t applied = 0;
    for (const auto& x : cr->transforms)
        if (x.method == "wav-flac" && x.applied)
            ++applied;
    EXPECT_EQ(applied, 2u);
    engine::ExtractOptions eo;
    eo.archive = co.output;
    eo.destination = t / "out";
    ASSERT_TRUE(engine::extract_archive(eo, pr));
    EXPECT_EQ(read_file(t / "out/in/lead.aiff"), aiff16);
    EXPECT_EQ(read_file(t / "out/in/voice.aifc"), aifc24);
}
