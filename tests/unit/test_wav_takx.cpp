// WAVE and AIFF PCM audio as TAK-X (D-0099): every sample format is rebuilt
// exactly, with the samples checked against TAK-X's own decoding of the stored
// stream; the stream is the same with every number of threads; malformed parts
// and parameters fail cleanly; archives use the method before wav-flac, and
// wav-flac when it is off.
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "pcm_files.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <takx/takx.h>
#include <vector>

using namespace packer;
using namespace packer::testsupport;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::wav_takx();
}

Result<std::optional<TransformOutput>> forward(const Bytes& in, unsigned threads = 1) {
    TransformContext tc;
    tc.threads = threads;
    return tf().forward(in, tc);
}

Result<Bytes> inverse(const std::vector<Bytes>& parts, const Bytes& p, std::uint64_t size) {
    std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, p, size, {});
}

// TAK-X's decoding of a stream: interleaved signed samples, or nothing on error.
std::optional<std::vector<std::int64_t>> takx_decode(const Bytes& stream, unsigned channels, unsigned bytes) {
    struct Source {
        const Bytes* in;
        std::size_t pos = 0;
    } source{&stream};
    const takx_decoder_callbacks cb{[](void* user, void* dst, std::size_t n) -> std::int64_t {
                                        auto& s = *static_cast<Source*>(user);
                                        n = std::min(n, s.in->size() - s.pos);
                                        std::memcpy(dst, s.in->data() + s.pos, n);
                                        s.pos += n;
                                        return static_cast<std::int64_t>(n);
                                    },
                                    nullptr, &source};
    takx_decoder* d = nullptr;
    if (takx_decoder_open(&cb, nullptr, &d) != TAKX_OK)
        return std::nullopt;
    takx_stream_info info{};
    Bytes pcm;
    takx_status st = takx_decoder_get_info(d, &info);
    for (std::size_t got = 1; st == TAKX_OK && got > 0;) {
        Bytes some(std::size_t{1000} * channels * bytes);
        st = info.bytes_per_frame == channels * bytes ? takx_decoder_read_frames(d, some.data(), 1000, &got)
                                                      : TAKX_ERR_FORMAT;
        pcm.insert(pcm.end(), some.begin(),
                   some.begin() + static_cast<std::ptrdiff_t>(got * channels * bytes));
    }
    takx_decoder_close(d);
    if (st != TAKX_OK)
        return std::nullopt;
    std::vector<std::int64_t> samples;
    for (std::size_t i = 0; i < pcm.size(); i += bytes) {
        std::uint64_t v = 0;
        for (unsigned b = 0; b < bytes; ++b)
            v |= std::uint64_t{pcm[i + b]} << (8 * b);
        const unsigned shift = 64 - 8 * bytes;
        samples.push_back(bytes == 1 ? static_cast<std::int64_t>(v) - 128
                                     : static_cast<std::int64_t>(v << shift) >> shift);
    }
    return samples;
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const stdfs::path& p, ByteSpan b) {
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

void expect_rebuilt(const Built& b, unsigned channels, unsigned bits) {
    const auto f = forward(b.file);
    ASSERT_TRUE(f) << f.error().message;
    ASSERT_TRUE(*f);
    const TransformOutput& o = **f;
    ASSERT_EQ(o.parts.size(), 2u);
    EXPECT_EQ(o.parts[0], b.header_and_tail);
    ASSERT_GE(o.parts[1].size(), 4u);
    EXPECT_EQ(std::memcmp(o.parts[1].data(), "TKX2", 4), 0);
    EXPECT_LT(o.parts[1].size(), b.file.size() - b.header_and_tail.size());
    const auto d = takx_decode(o.parts[1], channels, bits / 8);
    ASSERT_TRUE(d);
    EXPECT_EQ(*d, b.samples);
    const auto back = inverse(o.parts, o.params, b.file.size());
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, b.file);
}

} // namespace

TEST(WavTakx, IsRegisteredAndOnlyInMaximumAndExtreme) {
    const MethodEntry* e = Registry::instance().find("wav-takx");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->availability, Availability::available);
    EXPECT_EQ(e->transform, &tf());
    EXPECT_EQ(e->info.id, method_id::wav_takx);
    EXPECT_EQ(e->info.version, 1);
    EXPECT_EQ(e->info.kind, MethodKind::transform);
    EXPECT_FALSE(e->info.pinned_encoder);
    EXPECT_TRUE(e->info.safe_for_untrusted);
    EXPECT_FALSE(e->info.stable_public_format);
    for (const char* name : {"Maximum", "Extreme"})
        EXPECT_TRUE(config::method_enabled(*config::find_builtin(name), "wav-takx")) << name;
    for (const char* name : {"Quick", "Balanced", "Archive Preservation", "Fast Extraction", "Custom"})
        EXPECT_FALSE(config::method_enabled(*config::find_builtin(name), "wav-takx")) << name;
}

TEST(WavTakx, EverySampleFormatIsRebuiltExactly) {
    for (unsigned bits : {8u, 16u, 24u, 32u})
        for (unsigned channels : {1u, 2u, 6u, 8u})
            for (std::uint16_t tag : {std::uint16_t{1}, std::uint16_t{0xFFFE}}) {
                SCOPED_TRACE(std::format("{} bits, {} channels, tag {:#x}", bits, channels, tag));
                Wave w;
                w.bits = bits;
                w.channels = channels;
                w.tag = tag;
                w.partial = channels * bits / 8 > 1 ? 1 : 0;
                w.chunks_around = tag == 1;
                expect_rebuilt(wave(w), channels, bits);
            }
    for (unsigned bits : {8u, 16u, 24u, 32u})
        for (unsigned channels : {1u, 2u}) {
            SCOPED_TRACE(std::format("AIFF {} bits, {} channels", bits, channels));
            expect_rebuilt(aiff_file(bits, channels, 5000), channels, bits);
        }
    for (const auto& [comp, bits] :
         {std::pair{std::string_view{"NONE"}, 16u}, std::pair{std::string_view{"twos"}, 24u},
          std::pair{std::string_view{"sowt"}, 16u}, std::pair{std::string_view{"raw "}, 8u}}) {
        SCOPED_TRACE(std::format("AIFC {} {} bits", comp, bits));
        expect_rebuilt(aiff_file(bits, 2, 5000, comp), 2, bits);
    }
}

TEST(WavTakx, TheStreamIsTheSameWithEveryNumberOfThreads) {
    Wave w;
    w.frames = 300000;
    const Bytes file = wave(w).file;
    const auto one = forward(file);
    ASSERT_TRUE(one && *one);
    for (unsigned threads : {2u, 3u, 16u, 64u}) {
        const auto many = forward(file, threads);
        ASSERT_TRUE(many && *many);
        EXPECT_EQ((*many)->parts, (*one)->parts) << threads;
        EXPECT_EQ((*many)->params, (*one)->params) << threads;
    }
}

TEST(WavTakx, LeavesOtherAudioAlone) {
    auto applies = [](const Bytes& in) {
        const auto f = forward(in);
        EXPECT_TRUE(f) << f.error().message;
        return f && *f;
    };
    Wave w;
    EXPECT_TRUE(applies(wave(w).file));
    Wave is_float = w;
    is_float.tag = 3;
    EXPECT_FALSE(applies(wave(is_float).file));
    Wave small = w;
    small.frames = 1000; // 4000 PCM bytes
    EXPECT_FALSE(applies(wave(small).file));
    Wave noise = w;
    noise.bits = 8;
    noise.noise = true;
    EXPECT_FALSE(applies(wave(noise).file)); // TAK-X does not make it smaller
    EXPECT_FALSE(applies(aiff_file(16, 2, 5000, "ulaw").file));
}

TEST(WavTakx, MalformedPartsAndParametersFailCleanly) {
    Wave w;
    w.partial = 3;
    const Built b = wave(w);
    const auto f = forward(b.file);
    ASSERT_TRUE(f && *f);
    const TransformOutput& o = **f;
    const std::uint64_t size = b.file.size(), offset = 44, frames = w.frames;
    ASSERT_EQ(o.params, pcm_file_params(offset, frames, 2, 2));
    ASSERT_TRUE(inverse(o.parts, o.params, size));
    auto fails = [&](const std::vector<Bytes>& parts, const Bytes& p, std::uint64_t n) {
        const auto r = inverse(parts, p, n);
        return !r && r.error().code == ErrorCode::corrupt;
    };
    EXPECT_TRUE(fails({o.parts[0]}, o.params, size));
    Bytes trailing = o.params;
    trailing.push_back(0);
    EXPECT_TRUE(fails(o.parts, trailing, size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 0, 2), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 9, 2), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 2, 5), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 0x80 | 2, 1), size)); // big-endian bytes
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 0x40 | 2, 2), size)); // signed 16-bit flag
    EXPECT_TRUE(fails(o.parts, pcm_file_params(o.parts[0].size() + 1, frames, 2, 2), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames + 1, 2, 2), size));
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames, 2, 2), size + 1));
    EXPECT_TRUE(
        fails(o.parts, pcm_file_params(offset, frames * 2, 1, 2), size)); // the stream has two channels
    EXPECT_TRUE(fails(o.parts, pcm_file_params(offset, frames * 2, 2, 1), size)); // and 16-bit samples
    EXPECT_TRUE(fails({o.parts[0], {}}, o.params, size));
    for (const std::size_t cut : {o.parts[1].size() / 2, o.parts[1].size() - 1}) {
        Bytes part = o.parts[1];
        part.resize(cut);
        EXPECT_TRUE(fails({o.parts[0], part}, o.params, size)) << cut;
    }
    Bytes garbage = o.parts[1];
    garbage.push_back(0x12);
    EXPECT_TRUE(fails({o.parts[0], garbage}, o.params, size));
    // The header, a frame in the middle, and the footer have checksums.
    for (const std::size_t at : {std::size_t{12}, o.parts[1].size() / 2, o.parts[1].size() - 10}) {
        Bytes flipped = o.parts[1];
        flipped[at] ^= 0x10;
        EXPECT_TRUE(fails({o.parts[0], flipped}, o.params, size)) << at;
    }
}

TEST(WavTakx, MaximumUsesItBeforeFlacAndExtractsExactly) {
    TempDir t;
    Wave a, c;
    a.frames = 20000;
    c.bits = 24;
    c.channels = 1;
    c.frames = 15000;
    c.chunks_around = true;
    const std::pair<const char*, Bytes> files[] = {
        {"a.wav", wave(a).file}, {"c.wav", wave(c).file}, {"lead.aiff", aiff_file(16, 2, 12000).file}};
    stdfs::create_directories(t / "in");
    for (const auto& [name, data] : files)
        write_file(t / "in" / name, data);
    for (const bool on : {true, false}) {
        SCOPED_TRACE(on);
        engine::CreateOptions o;
        o.inputs = {t / "in"};
        o.output = t / "x.pkra";
        o.profile = *config::find_builtin("Maximum");
        // The synthetic tones compress well generically; the guard (D-0061)
        // would keep some of them as they are.
        o.profile.optimization.transform_guard = false;
        o.profile.transforms["wav-takx"] = on;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        const auto r = engine::create_archive(o, pr);
        ASSERT_TRUE(r) << r.error().message;
        const auto applied = [&](std::string_view method) {
            return std::count_if(r->transforms.begin(), r->transforms.end(),
                                 [&](const auto& x) { return x.method == method && x.applied; });
        };
        EXPECT_EQ(applied("wav-takx"), on ? 3 : 0);
        EXPECT_EQ(applied("wav-flac"), on ? 0 : 3);
        stdfs::remove_all(t / "out");
        engine::ExtractOptions eo;
        eo.archive = o.output;
        eo.destination = t / "out";
        const auto x = engine::extract_archive(eo, pr);
        ASSERT_TRUE(x) << x.error().message;
        for (const auto& [name, data] : files)
            EXPECT_EQ(read_file(t / "out" / "in" / name), data) << name;
    }
}
