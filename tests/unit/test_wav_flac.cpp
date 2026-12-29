// WAVE PCM audio as FLAC (D-0060): every sample size and both PCM format
// tags are rebuilt exactly, with the samples checked against libFLAC's own
// decoding of the stored stream, also from a data chunk cut short; the
// transform leaves other audio alone;
// malformed parts and parameters fail cleanly; archives store WAVE files
// through it and extract them exactly.
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "pcm_files.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"
#include "transforms/transforms.hpp"

#include <FLAC/stream_decoder.h>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <string>

using namespace packer;
using namespace packer::testsupport;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::wav_flac();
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
    EXPECT_EQ(o.params, pcm_file_params(44, w.frames - 1001, 1, 2));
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
    ASSERT_EQ(o.params, pcm_file_params(offset, frames, 2, 2));
    ASSERT_TRUE(inverse(o.parts, o.params, size));
    auto fails = [&](const std::vector<Bytes>& parts, const Bytes& p, std::uint64_t n) {
        auto r = inverse(parts, p, n);
        return !r && r.error().code == ErrorCode::corrupt;
    };
    EXPECT_TRUE(fails({o.parts[0]}, o.params, size));
    Bytes trailing = o.params;
    trailing.push_back(0);
    EXPECT_TRUE(fails(o.parts, trailing, size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 0, 2), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 9, 2), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 2, 5), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(o.parts[0].size() + 1, frames, 2, 2), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames + 1, 2, 2), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 2, 2), size + 1));
    EXPECT_TRUE(
        fails(o.parts, pcm_file_params(offset, frames * 2, 1, 2), size)); // the stream holds two channels
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames * 2, 2, 1), size)); // and 16-bit samples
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
        o.profile.transforms["wav-takx"] = false; // it goes before wav-flac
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
    co.profile.transforms["wav-takx"] = false; // it goes before wav-flac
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
