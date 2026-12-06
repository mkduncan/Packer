// Unit tests for WebP and JPEG XL support:
//   - jpeg-jxl (0x0083, ISO/IEC 18181 lossless JPEG transcoding + jBRD, L-016)
//   - webp-rebuild (0x0092, bit-exact lossless VP8L stream reconstruction)
//   - jxl-rebuild (0x0093, bit-exact lossless JPEG XL stream reconstruction)
//   - image-filter v2 (0x0091, WebP VP8L & JPEG XL Modular 8/16-bit predictors + hinted rasters)
//   - webp_reencode (ContentOrigin kind 7) and jxl_reencode (ContentOrigin kind 8)
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "engine/content_map.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/selftest.hpp"
#include "engine/verify.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "transforms/pixel_codecs.hpp"
#include "transforms/transforms.hpp"

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <jxl/decode.h>
#include <jxl/encode.h>
#include <random>
#include <string>
#include <vector>
#include <webp/decode.h>
#include <webp/encode.h>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ =
            stdfs::temp_directory_path() / ("packer-webp-jxl-" + std::to_string(rd()) + std::to_string(rd()));
        stdfs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(path_, ec);
    }
    const stdfs::path& path() const { return path_; }
    stdfs::path operator/(const char* s) const { return path_ / s; }

private:
    stdfs::path path_;
};

void write_bytes(const stdfs::path& p, ByteSpan b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes read_bytes(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

Bytes make_sprite_rgba(std::uint32_t w, std::uint32_t h, bool transparent_hidden_rgb = false) {
    Bytes rgba;
    rgba.reserve(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t cell = ((x / 8) * 3 + (y / 8)) % 5;
            const bool edge = (x % 8 == 0) || (y % 8 == 0);
            if (transparent_hidden_rgb && cell == 4 && !edge) {
                rgba.insert(rgba.end(), {0xCA, 0xFE, 0x42, 0x00});
            } else {
                const auto r = static_cast<std::uint8_t>(edge ? 0xF0 : (20 + cell * 45 + (x & 7) * 3));
                const auto g = static_cast<std::uint8_t>(edge ? 0xE0 : (40 + cell * 35 + (y & 7) * 3));
                const auto b = static_cast<std::uint8_t>(edge ? 0x20 : (60 + cell * 25));
                rgba.insert(rgba.end(), {r, g, b, 0xFF});
            }
        }
    }
    return rgba;
}

Bytes custom_webp_non_preset(ByteSpan rgba, std::uint32_t w, std::uint32_t h) {
    WebPConfig cfg{};
    if (!WebPConfigInit(&cfg))
        return {};
    cfg.lossless = 1;
    cfg.method = 1;
    cfg.quality = 37.0f; // non-preset method/quality combination
    cfg.exact = 1;
    if (!WebPValidateConfig(&cfg))
        return {};

    WebPPicture pic{};
    if (!WebPPictureInit(&pic))
        return {};
    pic.use_argb = 1;
    pic.width = static_cast<int>(w);
    pic.height = static_cast<int>(h);
    if (!WebPPictureImportRGBA(&pic, rgba.data(), static_cast<int>(w * 4u))) {
        WebPPictureFree(&pic);
        return {};
    }
    WebPMemoryWriter mw{};
    WebPMemoryWriterInit(&mw);
    pic.writer = WebPMemoryWrite;
    pic.custom_ptr = &mw;
    const int ok = WebPEncode(&cfg, &pic);
    Bytes out;
    if (ok && mw.mem && mw.size > 0)
        out.assign(mw.mem, mw.mem + mw.size);
    WebPMemoryWriterClear(&mw);
    WebPPictureFree(&pic);
    return out;
}

} // namespace

TEST(JpegJxl, TranscodesAndReconstructsJpegBitExactlyAndWorksInPreservation) {
    const MethodEntry* entry = Registry::instance().find("jpeg-jxl");
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->availability, Availability::available);
    EXPECT_EQ(entry->info.id, method_id::jpeg_jxl);
    EXPECT_TRUE(entry->info.stable_public_format);
    EXPECT_FALSE(entry->info.pinned_encoder);

    const stdfs::path jpeg_dir = stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg";
    const Bytes jpg = read_bytes(jpeg_dir / "baseline-444.jpg");
    ASSERT_FALSE(jpg.empty());

    TransformContext tc;
    auto fwd = entry->transform->forward(jpg, tc);
    ASSERT_TRUE(fwd.has_value()) << fwd.error().message;
    ASSERT_TRUE(fwd->has_value());
    ASSERT_EQ((*fwd)->parts.size(), 1u);
    EXPECT_LT((*fwd)->parts[0].size(), jpg.size());

    const ByteSpan part0 = (*fwd)->parts[0];
    auto inv = entry->transform->inverse(std::span(&part0, 1), (*fwd)->params, jpg.size(), tc);
    ASSERT_TRUE(inv.has_value()) << inv.error().message;
    EXPECT_EQ(*inv, jpg);

    // Rejects wrong expected size, extra params, and non-JPEG inputs.
    EXPECT_FALSE(
        entry->transform->inverse(std::span(&part0, 1), (*fwd)->params, jpg.size() + 1, tc).has_value());
    const std::uint8_t extra_param = 1;
    EXPECT_FALSE(entry->transform->inverse(std::span(&part0, 1), ByteSpan(&extra_param, 1), jpg.size(), tc)
                     .has_value());
    const Bytes not_jpeg{'R', 'I', 'F', 'F', 4, 0, 0, 0, 'W', 'E', 'B', 'P'};
    auto skipped = entry->transform->forward(not_jpeg, tc);
    ASSERT_TRUE(skipped.has_value());
    EXPECT_FALSE(skipped->has_value());

    // Archive Preservation allows enabling jpeg-jxl (L-016 resolved) and restores JPEGs bit-exactly.
    TempDir t;
    write_bytes(t / "in/photo.jpg", jpg);
    config::Profile p = *config::find_builtin("Archive Preservation");
    p.transforms["jpeg-jxl"] = true;
    const std::vector<config::Issue> issues = config::validate_profile(p);
    EXPECT_FALSE(config::has_errors(issues)) << config::format_issues(issues);

    engine::CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "pres.pkra";
    co.profile = p;
    co.deterministic = true;
    engine::Progress pr;
    auto cr = engine::create_archive(co, pr);
    ASSERT_TRUE(cr.has_value()) << cr.error().message;
    ASSERT_EQ(cr->transforms.size(), 1u);
    EXPECT_EQ(cr->transforms[0].method, "jpeg-jxl");
    EXPECT_TRUE(cr->transforms[0].applied) << cr->transforms[0].note;

    engine::ExtractOptions eo;
    eo.archive = co.output;
    eo.destination = t / "out";
    ASSERT_TRUE(engine::extract_archive(eo, pr).has_value());
    EXPECT_EQ(read_bytes(t / "out/in/photo.jpg"), jpg);
}

TEST(WebpRebuild, ReconstructsPresetsExactAlphaMetadataAndShrinksFastWebp) {
    const StreamTransform& tf = transforms::webp_rebuild();
    TransformContext tc;

    // Simple lossless WebP across presets and exact=false/true (including transparent non-zero RGB).
    const Bytes rgba = make_sprite_rgba(48, 40, true);
    for (const int preset : {0, 4, 6, 9, 10}) {
        auto webp = transforms::pinned_webp_lossless(rgba, 48, 40, 4, preset, true);
        ASSERT_TRUE(webp.has_value()) << webp.error().message;
        auto fwd = tf.forward(*webp, tc);
        ASSERT_TRUE(fwd.has_value()) << fwd.error().message;
        ASSERT_TRUE(fwd->has_value()) << "preset " << preset;
        ASSERT_EQ((*fwd)->parts.size(), 2u);
        EXPECT_EQ((*fwd)->parts[1], rgba);
        const std::array<ByteSpan, 2> parts{(*fwd)->parts[0], (*fwd)->parts[1]};
        auto inv = tf.inverse(parts, (*fwd)->params, webp->size(), tc);
        ASSERT_TRUE(inv.has_value()) << inv.error().message;
        EXPECT_EQ(*inv, *webp);
    }

    // Extended VP8X container with EXIF chunk preserved verbatim.
    auto kat_webp = engine::webp_rebuild_kat_input();
    ASSERT_TRUE(kat_webp.has_value());
    auto fwd_ext = tf.forward(*kat_webp, tc);
    ASSERT_TRUE(fwd_ext.has_value() && fwd_ext->has_value());
    const std::array<ByteSpan, 2> ext_parts{(*fwd_ext)->parts[0], (*fwd_ext)->parts[1]};
    auto inv_ext = tf.inverse(ext_parts, (*fwd_ext)->params, kat_webp->size(), tc);
    ASSERT_TRUE(inv_ext.has_value());
    EXPECT_EQ(*inv_ext, *kat_webp);

    // End-to-end archive: a fast preset-0 lossless WebP on a smooth 2D radial gradient
    // shrinks via webp-rebuild + image-filter v2 and extracts byte-for-byte identically.
    TempDir t;
    Bytes big_rgba;
    big_rgba.reserve(256 * 192 * 4);
    for (std::uint32_t y = 0; y < 192; ++y) {
        for (std::uint32_t x = 0; x < 256; ++x) {
            const int dx = static_cast<int>(x) - 128;
            const int dy = static_cast<int>(y) - 96;
            const auto dist = static_cast<std::uint32_t>(dx * dx + dy * dy);
            const auto g = static_cast<std::uint8_t>((x * 193u + y * 131u + (dist >> 4)) >> 6);
            const auto r = static_cast<std::uint8_t>(g + ((x * 5u + y * 3u) >> 4));
            const auto b = static_cast<std::uint8_t>(g - ((x * 3u + y * 7u) >> 4));
            big_rgba.insert(big_rgba.end(), {r, g, b, 0xFF});
        }
    }
    auto fast_webp = transforms::pinned_webp_lossless(big_rgba, 256, 192, 4, 0, false);
    ASSERT_TRUE(fast_webp.has_value());
    write_bytes(t / "in/ui_fast.webp", *fast_webp);

    engine::CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "webp.pkra";
    co.profile = *config::find_builtin("Maximum");
    co.deterministic = true;
    engine::Progress pr;
    auto cr = engine::create_archive(co, pr);
    ASSERT_TRUE(cr.has_value()) << cr.error().message;
    bool saw_webp_rebuild = false;
    for (const auto& r : cr->transforms)
        if (r.method == "webp-rebuild" && r.applied)
            saw_webp_rebuild = true;
    EXPECT_TRUE(saw_webp_rebuild);
    EXPECT_LT(stdfs::file_size(co.output), fast_webp->size());

    engine::ExtractOptions eo;
    eo.archive = co.output;
    eo.destination = t / "out";
    ASSERT_TRUE(engine::extract_archive(eo, pr).has_value());
    EXPECT_EQ(read_bytes(t / "out/in/ui_fast.webp"), *fast_webp);
}

TEST(JxlRebuild, ReconstructsBareAndContainerStreams8And16BitAndShrinksFastJxl) {
    const StreamTransform& tf = transforms::jxl_rebuild();
    TransformContext tc;

    // 8-bit RGBA bare codestreams across efforts.
    const Bytes rgba8 = make_sprite_rgba(40, 32, true);
    for (const int effort : {1, 3, 7}) {
        auto jxl = transforms::pinned_jxl_lossless(rgba8, 40, 32, 4, 8, effort);
        ASSERT_TRUE(jxl.has_value()) << jxl.error().message;
        auto fwd = tf.forward(*jxl, tc);
        ASSERT_TRUE(fwd.has_value() && fwd->has_value()) << "effort " << effort;
        ASSERT_EQ((*fwd)->parts.size(), 2u);
        EXPECT_TRUE((*fwd)->parts[0].empty());
        EXPECT_EQ((*fwd)->parts[1], rgba8);
        EXPECT_EQ((*fwd)->hints.empty(), effort == 7);
        const std::array<ByteSpan, 2> parts{(*fwd)->parts[0], (*fwd)->parts[1]};
        auto inv = tf.inverse(parts, (*fwd)->params, jxl->size(), tc);
        ASSERT_TRUE(inv.has_value()) << inv.error().message;
        EXPECT_EQ(*inv, *jxl);
    }

    // 16-bit grayscale (1-channel) lossless JXL codestream.
    Bytes gray16;
    gray16.reserve(32 * 24 * 2);
    for (std::uint32_t y = 0; y < 24; ++y) {
        for (std::uint32_t x = 0; x < 32; ++x) {
            const auto v = static_cast<std::uint16_t>(1000u + x * 400u + y * 500u);
            gray16.push_back(static_cast<std::uint8_t>(v & 0xFFu));
            gray16.push_back(static_cast<std::uint8_t>(v >> 8));
        }
    }
    auto jxl16 = transforms::pinned_jxl_lossless(gray16, 32, 24, 1, 16, 3);
    ASSERT_TRUE(jxl16.has_value());
    auto fwd16 = tf.forward(*jxl16, tc);
    ASSERT_TRUE(fwd16.has_value() && fwd16->has_value());
    const std::array<ByteSpan, 2> p16{(*fwd16)->parts[0], (*fwd16)->parts[1]};
    auto inv16 = tf.inverse(p16, (*fwd16)->params, jxl16->size(), tc);
    ASSERT_TRUE(inv16.has_value());
    EXPECT_EQ(*inv16, *jxl16);

    // ISOBMFF container with metadata boxes.
    auto kat_jxl = engine::jxl_rebuild_kat_input();
    ASSERT_TRUE(kat_jxl.has_value());
    auto fwd_box = tf.forward(*kat_jxl, tc);
    ASSERT_TRUE(fwd_box.has_value() && fwd_box->has_value());
    const std::array<ByteSpan, 2> box_parts{(*fwd_box)->parts[0], (*fwd_box)->parts[1]};
    auto inv_box = tf.inverse(box_parts, (*fwd_box)->params, kat_jxl->size(), tc);
    ASSERT_TRUE(inv_box.has_value());
    EXPECT_EQ(*inv_box, *kat_jxl);

    // End-to-end archive: effort-1 JXL shrinks via jxl-rebuild + image-filter v2 and restores byte-for-byte.
    TempDir t;
    const Bytes big_rgba = make_sprite_rgba(128, 96, false);
    auto fast_jxl = transforms::pinned_jxl_lossless(big_rgba, 128, 96, 4, 8, 1);
    ASSERT_TRUE(fast_jxl.has_value());
    write_bytes(t / "in/fast.jxl", *fast_jxl);

    engine::CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "jxl.pkra";
    co.profile = *config::find_builtin("Maximum");
    co.deterministic = true;
    engine::Progress pr;
    auto cr = engine::create_archive(co, pr);
    ASSERT_TRUE(cr.has_value()) << cr.error().message;
    bool saw_jxl_rebuild = false;
    for (const auto& r : cr->transforms)
        if (r.method == "jxl-rebuild" && r.applied)
            saw_jxl_rebuild = true;
    EXPECT_TRUE(saw_jxl_rebuild);

    engine::ExtractOptions eo;
    eo.archive = co.output;
    eo.destination = t / "out";
    ASSERT_TRUE(engine::extract_archive(eo, pr).has_value());
    EXPECT_EQ(read_bytes(t / "out/in/fast.jxl"), *fast_jxl);
}

TEST(ImageFilterV2, Encodes16BitPnmAndHintedRastersAndPreservesV1Inverse) {
    const StreamTransform& tf = transforms::image_filter();
    EXPECT_EQ(tf.info().version, 2u);

    // 16-bit big-endian P6 PPM exercises pred_jxl_lossless_16le.
    const std::string hdr = "P6\n32 24\n65535\n";
    Bytes ppm(hdr.begin(), hdr.end());
    for (std::uint32_t y = 0; y < 24; ++y) {
        for (std::uint32_t x = 0; x < 32; ++x) {
            for (std::uint32_t c = 0; c < 3; ++c) {
                const auto v = static_cast<std::uint16_t>(2000u + c * 8000u + x * 500u + y * 400u);
                ppm.push_back(static_cast<std::uint8_t>(v >> 8));
                ppm.push_back(static_cast<std::uint8_t>(v & 0xFFu));
            }
        }
    }
    TransformContext tc;
    auto fwd = tf.forward(ppm, tc);
    ASSERT_TRUE(fwd.has_value() && fwd->has_value());
    EXPECT_LT((*fwd)->parts[1].size(), ppm.size() / 2);
    const std::array<ByteSpan, 2> parts{(*fwd)->parts[0], (*fwd)->parts[1]};
    auto inv = tf.inverse(parts, (*fwd)->params, ppm.size(), tc);
    ASSERT_TRUE(inv.has_value()) << inv.error().message;
    EXPECT_EQ(*inv, ppm);

    // Version 1 inverse strictly rejects v2 predictor codes (>= 3).
    TransformContext v1_ctx;
    v1_ctx.method_version = 1;
    EXPECT_FALSE(tf.inverse(parts, (*fwd)->params, ppm.size(), v1_ctx).has_value());
}

TEST(ContentFidelityWebpJxl, ReencodesNonPresetLosslessStreamsWithProvenanceAndIdempotency) {
    const Bytes rgba = make_sprite_rgba(64, 48, true);
    const Bytes custom_webp = custom_webp_non_preset(rgba, 64, 48);
    ASSERT_FALSE(custom_webp.empty());

    // webp_reencode canonicalizes custom_webp, preserves exact RGBA pixels, and is idempotent.
    const auto re_webp = transforms::webp_reencode(custom_webp, 16u << 20);
    ASSERT_TRUE(re_webp.has_value());
    EXPECT_NE(*re_webp, custom_webp);
    EXPECT_FALSE(transforms::webp_reencode(*re_webp, 16u << 20).has_value());
    auto dec_orig = transforms::webp_lossless_decode(custom_webp, 64, 48, 4, rgba.size());
    auto dec_re = transforms::webp_lossless_decode(*re_webp, 64, 48, 4, rgba.size());
    ASSERT_TRUE(dec_orig.has_value() && dec_re.has_value());
    EXPECT_EQ(*dec_orig, rgba);
    EXPECT_EQ(*dec_re, rgba);

    // Effort-8 lossless JXL is outside jxl-rebuild's effort 1..7 search, so content fidelity re-encodes it.
    const Bytes effort8_jxl = transforms::jxl_lossless_encode(rgba, 64, 48, 4, 8, false, 8);
    ASSERT_FALSE(effort8_jxl.empty());
    TransformContext tc;
    auto rebuild_try = transforms::jxl_rebuild().forward(effort8_jxl, tc);
    ASSERT_TRUE(rebuild_try.has_value());
    EXPECT_FALSE(rebuild_try->has_value());

    const auto re_jxl = transforms::jxl_reencode(effort8_jxl, 16u << 20);
    ASSERT_TRUE(re_jxl.has_value());
    EXPECT_NE(*re_jxl, effort8_jxl);
    EXPECT_FALSE(transforms::jxl_reencode(*re_jxl, 16u << 20).has_value());

    // Archive in fidelity="content" mode and verify ContentOrigin kinds 7 and 8 in ContentMap.
    TempDir t;
    write_bytes(t / "in/custom.webp", custom_webp);
    write_bytes(t / "in/effort8.jxl", effort8_jxl);

    config::Profile p = *config::find_builtin("Balanced");
    p.optimization.fidelity = config::Fidelity::content;
    p.optimization.transform_guard = false;

    engine::CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "content.pkra";
    co.profile = p;
    co.deterministic = true;
    engine::Progress pr;
    auto cr = engine::create_archive(co, pr);
    ASSERT_TRUE(cr.has_value()) << cr.error().message;
    EXPECT_EQ(cr->reencoded_files, 2u);

    auto reader = archive::ArchiveReader::open(co.output);
    ASSERT_TRUE(reader.has_value()) << reader.error().message;
    const engine::ContentMap cmap(reader->index());
    bool saw_kind7 = false, saw_kind8 = false;
    for (std::uint64_t i = 0; i < reader->index().entries.size(); ++i) {
        const auto d = cmap.details(i);
        for (const auto& [k, v] : d.metadata) {
            if (k == "re-encoded" && v.find("WebP lossless image compressed again") != std::string::npos)
                saw_kind7 = true;
            if (k == "re-encoded" && v.find("JPEG XL lossless image compressed again") != std::string::npos)
                saw_kind8 = true;
        }
    }
    EXPECT_TRUE(saw_kind7);
    EXPECT_TRUE(saw_kind8);
}
