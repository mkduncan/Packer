// GIF image data as pixels (D-0100): images of encoders that clear their table
// at different places, that never clear it, or write other data blocks are
// rebuilt exactly; an image with a code that is not the longest string stays as
// it is; damaged files and parameters fail cleanly; archives use the method.
#include "analysis/identify.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "gif_files.hpp"
#include "test_support.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <stop_token>
#include <string>
#include <vector>

using namespace packer;
using namespace packer::testsupport;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::gif_rebuild();
}

Result<Bytes> inverse(const std::vector<Bytes>& parts, const Bytes& p, std::uint64_t size) {
    const std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, p, size, {});
}

// The output for `file`, which it must rebuild and which holds the pixels of
// `images` in order.
TransformOutput rebuilt(const Bytes& file, const std::vector<GifImage>& images) {
    auto r = tf().forward(file, {});
    EXPECT_TRUE(r && *r);
    if (!r || !*r)
        return {};
    Bytes pixels;
    for (const GifImage& g : images)
        pixels.insert(pixels.end(), g.pixels.begin(), g.pixels.end());
    EXPECT_EQ((*r)->parts.size(), 2u);
    EXPECT_EQ((*r)->parts.back(), pixels);
    const auto back = inverse((*r)->parts, (*r)->params, file.size());
    EXPECT_TRUE(back) << (back ? "" : back.error().message);
    EXPECT_TRUE(back && *back == file);
    return std::move(**r);
}

} // namespace

TEST(GifRebuild, EveryPlaceForAClearCode) {
    const GifImage picture = gif_picture(500, 400), small = gif_picture(60, 40);
    // Never, after each code, one code before the codes grow, around the full
    // table (3839 codes for 256 colours), and long after it.
    for (const std::size_t after : {0u, 1u, 2u, 254u, 3836u, 3837u, 3838u, 3839u, 3840u, 4093u, 5000u}) {
        SCOPED_TRACE(after);
        GifImage g = after == 1 || after == 2 ? small : picture;
        if (after)
            g.clears = {after};
        const TransformOutput o = rebuilt(gif_file({g}), {g});
        EXPECT_LE(o.params.size(), 12u);
    }
    GifImage g = picture;
    g.clears = {3000, 3839, 100, 3839};
    rebuilt(gif_file({g}), {g});
    g.initial_clear = false;
    rebuilt(gif_file({g}), {g});
}

TEST(GifRebuild, EveryCodeSizeAndTheChoicesAfterTheCodes) {
    for (unsigned bits = 2; bits <= 8; ++bits) {
        SCOPED_TRACE(bits);
        GifImage g = gif_picture(300, 300, bits);
        rebuilt(gif_file({g}), {g});
        g.clears = {3839};
        rebuilt(gif_file({g}), {g});
    }
    GifImage g = gif_picture(300, 200);
    g.blocks = {254};
    EXPECT_LE(rebuilt(gif_file({g}), {g}).params.size(), 12u);
    g.blocks = {255, 3, 200};
    rebuilt(gif_file({g}), {g});
    g.tail = 5;
    rebuilt(gif_file({g}), {g});
    g.tail = 0;
    g.end_code = false;
    rebuilt(gif_file({g}), {g});
}

// The frames of an animation repeat the choices of the first, also those too
// small to show them, and take five bytes each.
TEST(GifRebuild, FramesOfAnAnimation) {
    std::vector<GifImage> frames;
    for (unsigned i = 0; i < 30; ++i) {
        frames.push_back(gif_picture(i % 3 == 1 ? 20 : 320, 200, 8, i));
        frames.back().clears = {3837};
    }
    const Bytes file = gif_file(frames, "more after the end");
    const TransformOutput o = rebuilt(file, frames);
    EXPECT_LE(o.params.size(), 11u + 30u * 6u);
    // The parameters have room for so many images; the rest stays as it is.
    const std::vector<GifImage> many(20000, gif_picture(8, 8));
    const Bytes large = gif_file(many);
    const auto r = tf().forward(large, {});
    ASSERT_TRUE(r && *r);
    EXPECT_LE((*r)->params.size(), 65536u);
    EXPECT_GT((*r)->parts[1].size(), 64u * 10000u);
    const auto back = inverse((*r)->parts, (*r)->params, large.size());
    EXPECT_TRUE(back && *back == large);
}

// Several threads rebuild the same file, and see the same damage.
TEST(GifRebuild, ThreadsRebuildTheSameFile) {
    std::vector<GifImage> frames;
    for (unsigned i = 0; i < 40; ++i) {
        frames.push_back(gif_picture(i % 5 == 1 ? 20 : 400, 200, i % 7 == 6 ? 5 : 8, i));
        if (i % 3)
            frames.back().clears = {i % 3 == 1 ? 3837u : 900u};
    }
    const Bytes file = gif_file(frames);
    const TransformOutput o = rebuilt(file, frames);
    ASSERT_GT(o.parts[1].size(), std::size_t{1} << 20);
    const std::vector<ByteSpan> parts(o.parts.begin(), o.parts.end());
    TransformContext tc;
    for (const unsigned threads : {2u, 3u, 8u, 64u}) {
        SCOPED_TRACE(threads);
        tc.threads = threads;
        const auto back = tf().inverse(parts, o.params, file.size(), tc);
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_TRUE(*back == file);
        for (const std::uint64_t size : {file.size() - 1, file.size() + 1, file.size() / 2}) {
            const auto wrong = tf().inverse(parts, o.params, size, tc);
            ASSERT_FALSE(wrong);
            EXPECT_EQ(wrong.error().code, ErrorCode::corrupt);
        }
        Bytes pixels = o.parts[1];
        pixels[pixels.size() / 2] = 255; // may be too large for the image's code size
        pixels.back() = 255;
        const std::vector<ByteSpan> changed{parts[0], ByteSpan(pixels)};
        TransformContext one;
        const auto a = tf().inverse(changed, o.params, file.size(), one);
        const auto b = tf().inverse(changed, o.params, file.size(), tc);
        ASSERT_EQ(a.has_value(), b.has_value());
        if (a) {
            EXPECT_TRUE(*a == *b);
        }
        std::stop_source stop;
        stop.request_stop();
        tc.stop = stop.get_token();
        const auto stopped = tf().inverse(parts, o.params, file.size(), tc);
        ASSERT_FALSE(stopped);
        EXPECT_EQ(stopped.error().code, ErrorCode::cancelled);
        tc.stop = {};
    }
}

TEST(GifRebuild, AnotherEncodersImageStaysAsItIs) {
    const GifImage usual = gif_picture(300, 200);
    GifImage other = usual;
    other.shorten_at = 50;
    ASSERT_NE(gif_codes(other), gif_codes(usual));
    const auto none = tf().forward(gif_file({other}), {});
    ASSERT_TRUE(none);
    EXPECT_FALSE(*none);
    for (const std::vector<GifImage>& images :
         {std::vector{other, usual}, std::vector{usual, other}, std::vector{usual, other, usual}}) {
        const Bytes file = gif_file(images);
        const auto r = tf().forward(file, {});
        ASSERT_TRUE(r && *r);
        EXPECT_NE((*r)->note.find("of another encoder"), std::string::npos) << (*r)->note;
        const auto back = inverse((*r)->parts, (*r)->params, file.size());
        EXPECT_TRUE(back && *back == file);
    }
}

TEST(GifRebuild, LimitsAndCancellation) {
    const Bytes file = gif_file({gif_picture(300, 200)});
    TransformContext tc;
    tc.max_expansion = file.size() + 59999;
    auto r = tf().forward(file, tc);
    EXPECT_TRUE(r && !*r); // 60000 pixels do not fit
    tc.max_expansion = file.size() + 60000;
    r = tf().forward(file, tc);
    EXPECT_TRUE(r && *r);
    tc.max_stream_inflation = 2;
    r = tf().forward(file, tc);
    EXPECT_TRUE(r && !*r);
    std::stop_source stop;
    stop.request_stop();
    TransformContext stopped;
    stopped.stop = stop.get_token();
    r = tf().forward(file, stopped);
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::cancelled);
}

TEST(GifRebuild, DamagedFilesAndParameters) {
    GifImage g = gif_picture(200, 100);
    g.clears = {700};
    const Bytes file = gif_file({g, g});
    std::uint32_t seed = 7;
    auto next = [&] { return (seed = seed * 1664525u + 1013904223u) >> 8; };
    for (int i = 0; i < 2000; ++i) {
        Bytes bad = file;
        for (int k = 0; k < 3; ++k)
            bad[next() % (i % 2 ? 900 : bad.size())] ^= static_cast<std::uint8_t>(next() | 1);
        bad.resize(i % 3 ? bad.size() : next() % bad.size());
        const auto r = tf().forward(bad, {});
        ASSERT_TRUE(r);
        if (!*r)
            continue;
        const auto back = inverse((*r)->parts, (*r)->params, bad.size());
        ASSERT_TRUE(back && *back == bad) << i;
    }
    const auto r = tf().forward(file, {});
    ASSERT_TRUE(r && *r);
    const Bytes& params = (*r)->params;
    for (std::size_t i = 0; i < params.size(); ++i) {
        for (int x = 1; x < 256; ++x) {
            Bytes p = params;
            p[i] ^= static_cast<std::uint8_t>(x);
            const auto back = inverse((*r)->parts, p, file.size());
            if (back)
                EXPECT_EQ(back->size(), file.size());
            else
                EXPECT_EQ(back.error().code, ErrorCode::corrupt) << back.error().message;
        }
        EXPECT_FALSE(inverse((*r)->parts,
                             Bytes(params.begin(), params.begin() + static_cast<std::ptrdiff_t>(i)),
                             file.size()));
    }
    EXPECT_FALSE(inverse({(*r)->parts[0]}, params, file.size()));
    EXPECT_FALSE(inverse((*r)->parts, params, file.size() - 1));
    EXPECT_FALSE(inverse((*r)->parts, params, file.size() + 1));
    std::vector<Bytes> parts = (*r)->parts;
    parts[1].push_back(0);
    EXPECT_FALSE(inverse(parts, params, file.size()));
    const Bytes four = gif_file({gif_picture(100, 100, 4)});
    const auto s = tf().forward(four, {});
    ASSERT_TRUE(s && *s);
    parts = (*s)->parts;
    parts[1][5] = 16;
    EXPECT_FALSE(inverse(parts, (*s)->params, four.size()));
}

TEST(GifRebuild, ArchiveUsesIt) {
    TempDir t;
    std::vector<GifImage> frames;
    for (unsigned i = 0; i < 6; ++i) {
        frames.push_back(gif_picture(320, 200, 8, i));
        frames.back().clears = {3839};
    }
    const Bytes file = gif_file(frames);
    const auto c = analysis::classify(file, file.size(), "a.gif");
    EXPECT_EQ(c.recommended_transforms, std::vector<std::string>{"gif-recompress"});
    stdfs::create_directories(t / "in");
    std::ofstream(t / "in" / "a.gif", std::ios::binary)
        .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    std::uint64_t size[2] = {};
    for (const bool on : {false, true}) {
        SCOPED_TRACE(on);
        engine::CreateOptions o;
        o.inputs = {t / "in"};
        o.output = t / "x.pkra";
        o.profile = *config::find_builtin("Balanced");
        o.profile.transforms["gif-rebuild"] = on;
        o.deterministic = true;
        o.overwrite = true;
        engine::Progress pr;
        const auto r = engine::create_archive(o, pr);
        ASSERT_TRUE(r) << r.error().message;
        EXPECT_EQ(std::count_if(r->transforms.begin(), r->transforms.end(),
                                [](const auto& x) { return x.method == "gif-rebuild" && x.applied; }),
                  on ? 1 : 0);
        size[on] = stdfs::file_size(t / "x.pkra");
        engine::ExtractOptions e;
        e.archive = t / "x.pkra";
        e.destination = t / (on ? "with" : "without");
        engine::Progress ep;
        const auto x = engine::extract_archive(e, ep);
        ASSERT_TRUE(x) << x.error().message;
        std::ifstream f(e.destination / "in" / "a.gif", std::ios::binary);
        const Bytes back{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        EXPECT_TRUE(back == file);
    }
    EXPECT_LT(size[1], size[0]);
}

// Pixels have a lane of their own, where Brotli is not tried, and the guard
// that weighs them comes to the same result with any number of threads.
TEST(GifRebuild, PixelsAreALaneOfTheirOwn) {
    EXPECT_EQ(analysis::content_group(analysis::pixel_classification()), "pixels");
    TempDir t;
    stdfs::create_directories(t / "in");
    for (unsigned n = 0; n < 3; ++n) {
        std::vector<GifImage> frames;
        for (unsigned i = 0; i < 6; ++i) {
            frames.push_back(gif_picture(320, 200, 8, 10 * n + i));
            frames.back().clears = {3839};
        }
        const Bytes file = gif_file(frames);
        std::ofstream(t / "in" / (std::to_string(n) + ".gif"), std::ios::binary)
            .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    }
    for (const char* profile : {"Balanced", "Maximum"}) {
        SCOPED_TRACE(profile);
        std::vector<Bytes> archives;
        for (const unsigned threads : {1u, 2u, 8u}) {
            engine::CreateOptions o;
            o.inputs = {t / "in"};
            o.output = t / "x.pkra";
            o.profile = *config::find_builtin(profile);
            o.threads = threads;
            o.deterministic = true;
            o.overwrite = true;
            engine::Progress pr;
            const auto r = engine::create_archive(o, pr);
            ASSERT_TRUE(r) << r.error().message;
            EXPECT_EQ(
                std::ranges::count_if(r->transforms,
                                      [](const auto& x) { return x.method == "gif-rebuild" && x.applied; }),
                3);
            const auto pixels = std::ranges::find(r->decisions, "pixels", &engine::BlockDecision::lane);
            ASSERT_NE(pixels, r->decisions.end());
            EXPECT_FALSE(pixels->chosen.starts_with("brotli")) << pixels->chosen;
            // 7-Zip's encoder runs without its slowest setting.
            EXPECT_TRUE(std::ranges::none_of(pixels->candidates,
                                             [](const auto& c) { return c.method.contains("extreme=1"); }));
            std::ifstream f(o.output, std::ios::binary);
            archives.emplace_back(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }
        EXPECT_TRUE(archives[0] == archives[1]);
        EXPECT_TRUE(archives[0] == archives[2]);
    }
}

// A megabyte of these two is measured, and it is noise. The guard does not take
// the other half for noise as well.
TEST(GifRebuild, ASampleOfNoiseIsNotTheWholePicture) {
    GifImage g;
    g.width = 1024;
    g.height = 2048;
    g.clears = {3839};
    const std::size_t total = std::size_t{g.width} * g.height, window = 256u << 10;
    std::mt19937 noise(7);
    for (std::size_t i = 0; i < total; ++i) {
        bool measured = false;
        for (std::size_t k = 0; k < 4; ++k)
            measured |= i - k * (total - window) / 3 < window;
        g.pixels.push_back(static_cast<std::uint8_t>(measured ? noise() : i % 1024 / 16));
    }
    const Bytes file = gif_file({g});
    TempDir t;
    stdfs::create_directories(t / "in");
    std::ofstream(t / "in" / "a.gif", std::ios::binary)
        .write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    engine::CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "x.pkra";
    o.profile = *config::find_builtin("Balanced");
    engine::Progress pr;
    const auto r = engine::create_archive(o, pr);
    ASSERT_TRUE(r) << r.error().message;
    const auto rebuilt = std::ranges::find(r->transforms, "gif-rebuild", &engine::TransformRecord::method);
    ASSERT_NE(rebuilt, r->transforms.end());
    EXPECT_TRUE(rebuilt->applied) << rebuilt->note;
    EXPECT_LT(stdfs::file_size(o.output), std::uint64_t{5} * total / 8);
}
