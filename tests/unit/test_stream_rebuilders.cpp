// Stream rebuilders for Zstandard, LZ4, and XZ, Debian package splitting,
// embedded-stream container repacking, and content-fidelity gzip/zstd
// re-encoding (D-0085).
#include "analysis/identify.hpp"
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "engine/content_map.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/verify.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <bzlib.h>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <libdeflate.h>
#include <lzma.h>
#include <random>
#include <snappy.h>
#include <string>
#include <vector>
#include <zlib.h>
#include <zstd.h>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

Bytes text_blob(std::size_t n, std::uint32_t seed) {
    static constexpr std::string_view words[] = {
        "texture ", "shader ", "geometry ", "archive ", "repack ", "manifest ", "dialogue ", "lighting ",
    };
    Bytes out;
    out.reserve(n + 16);
    std::uint32_t s = seed;
    while (out.size() < n) {
        s = s * 1664525u + 1013904223u;
        const std::string_view w = words[(s >> 16) & 7];
        out.insert(out.end(), w.begin(), w.end());
        if (((s >> 8) & 15) == 0)
            out.push_back('\n');
    }
    out.resize(n);
    return out;
}

Bytes random_blob(std::size_t n, std::uint32_t seed) {
    Bytes out(n);
    std::mt19937 rng(seed);
    for (auto& b : out)
        b = static_cast<std::uint8_t>(rng());
    return out;
}

Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const auto& p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

Bytes read_disk_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_disk_file(const stdfs::path& p, ByteSpan b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes sample_jpeg() {
    return read_disk_file(stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg/optimized.jpg");
}

Bytes deb_package(const std::vector<std::pair<std::string, Bytes>>& members) {
    std::string out = "!<arch>\n";
    for (const auto& [name, data] : members) {
        out += std::format("{:<16}{:<12}{:<6}{:<6}{:<8}{:<10}`\n", name, 0, 0, 0, 100644, data.size());
        out.append(reinterpret_cast<const char*>(data.data()), data.size());
        if (data.size() & 1)
            out += '\n';
    }
    return Bytes(out.begin(), out.end());
}

Bytes custom_window_zstd(ByteSpan data) {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    EXPECT_NE(c, nullptr);
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 6);
    ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, 12); // 4 KiB custom window, rebuilt by zstd-rebuild v2
    ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, 1);
    ZSTD_CCtx_setParameter(c, ZSTD_c_checksumFlag, 1);
    ZSTD_inBuffer in{data.data(), data.size(), 0};
    Bytes out(ZSTD_compressBound(data.size()) + 64);
    ZSTD_outBuffer ob{out.data(), out.size(), 0};
    const std::size_t r = ZSTD_compressStream2(c, &ob, &in, ZSTD_e_end);
    EXPECT_EQ(r, 0u);
    out.resize(ob.pos);
    ZSTD_freeCCtx(c);
    return out;
}

Bytes foreign_hashlog_zstd(ByteSpan data) {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    EXPECT_NE(c, nullptr);
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 6);
    ZSTD_CCtx_setParameter(c, ZSTD_c_hashLog, 10);
    ZSTD_CCtx_setParameter(c, ZSTD_c_chainLog, 10);
    ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, 1);
    ZSTD_CCtx_setParameter(c, ZSTD_c_checksumFlag, 1);
    ZSTD_inBuffer in{data.data(), data.size(), 0};
    Bytes out(ZSTD_compressBound(data.size()) + 64);
    ZSTD_outBuffer ob{out.data(), out.size(), 0};
    const std::size_t r = ZSTD_compressStream2(c, &ob, &in, ZSTD_e_end);
    EXPECT_EQ(r, 0u);
    out.resize(ob.pos);
    ZSTD_freeCCtx(c);
    return out;
}

Bytes flushed_gzip(ByteSpan data) {
    z_stream zs{};
    EXPECT_EQ(deflateInit2(&zs, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY), Z_OK);
    Bytes body(data.size() + 1024);
    const std::size_t half = data.size() / 2;
    zs.next_in = const_cast<Bytef*>(data.data());
    zs.avail_in = static_cast<uInt>(half);
    zs.next_out = body.data();
    zs.avail_out = static_cast<uInt>(body.size());
    EXPECT_EQ(deflate(&zs, Z_SYNC_FLUSH), Z_OK);
    zs.next_in = const_cast<Bytef*>(data.data() + half);
    zs.avail_in = static_cast<uInt>(data.size() - half);
    EXPECT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
    body.resize(body.size() - zs.avail_out);
    deflateEnd(&zs);
    Bytes out{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
    out.insert(out.end(), body.begin(), body.end());
    testdata::le32(out, testdata::crc(data));
    testdata::le32(out, static_cast<std::uint32_t>(data.size()));
    return out;
}

std::optional<TransformOutput> round_trip(const StreamTransform& tf, const Bytes& in) {
    auto f = tf.forward(in, {});
    EXPECT_TRUE(f) << f.error().message;
    if (!f || !*f)
        return std::nullopt;
    const std::vector<ByteSpan> spans((*f)->parts.begin(), (*f)->parts.end());
    auto back = tf.inverse(spans, (*f)->params, in.size(), {});
    EXPECT_TRUE(back) << back.error().message;
    if (back) {
        EXPECT_EQ(*back, in);
    }
    return std::move(**f);
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-srb-" + std::to_string(rd()) + std::to_string(rd()));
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

TEST(StreamRebuilders, AreRegisteredAsPinnedTransforms) {
    struct Expected {
        std::string_view key;
        std::uint16_t id;
        std::uint16_t version;
        const StreamTransform* ptr;
    };
    const Expected cases[] = {
        {"zstd-rebuild", method_id::zstd_rebuild, 2, &transforms::zstd_rebuild()},
        {"lz4-rebuild", method_id::lz4_rebuild, 1, &transforms::lz4_rebuild()},
        {"xz-rebuild", method_id::xz_rebuild, 2, &transforms::xz_rebuild()},
        {"brotli-rebuild", method_id::brotli_rebuild, 1, &transforms::brotli_rebuild()},
        {"snappy-rebuild", method_id::snappy_rebuild, 1, &transforms::snappy_rebuild()},
        {"lzma-rebuild", method_id::lzma_rebuild, 1, &transforms::lzma_rebuild()},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.key);
        const MethodEntry* e = Registry::instance().find(c.key);
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(e->availability, Availability::available);
        EXPECT_EQ(e->transform, c.ptr);
        EXPECT_EQ(e->info.id, c.id);
        EXPECT_EQ(e->info.version, c.version);
        EXPECT_TRUE(Registry::instance().can_decode(c.id, 1));
        EXPECT_TRUE(Registry::instance().can_decode(c.id, c.version));
        EXPECT_EQ(e->info.kind, MethodKind::transform);
        EXPECT_TRUE(e->info.pinned_encoder);
        EXPECT_TRUE(e->info.safe_for_untrusted);
        EXPECT_FALSE(e->info.stable_public_format);
    }
}

TEST(StreamRebuilders, ZstdFramesAcrossLevelsAndModesRebuildAnywhere) {
    const StreamTransform& tf = transforms::zstd_rebuild();
    const Bytes data = text_blob(48000, 101);
    for (const int level : {1, 3, 9, 19, 22}) {
        for (const bool checksum : {false, true}) {
            for (const bool one_shot : {true, false}) {
                SCOPED_TRACE(std::format("level={} checksum={} one_shot={}", level, checksum, one_shot));
                auto z = transforms::pinned_zstd_frame(data, level, one_shot, checksum, one_shot);
                ASSERT_TRUE(z) << z.error().message;
                auto o = round_trip(tf, *z);
                ASSERT_TRUE(o);
                EXPECT_TRUE(o->parts[0].empty());
                EXPECT_EQ(o->parts[1], data);
            }
        }
    }

    const Bytes a = text_blob(30000, 1), b = text_blob(22000, 2);
    const Bytes head{'P', 'A', 'K', '0', 0, 0, 0, 2}, mid{1, 2, 3, 4}, tail{'E', 'N', 'D', 0};
    auto fa = transforms::pinned_zstd_frame(a, 12, true, true, true);
    auto fb = transforms::pinned_zstd_frame(b, 3, false, false, false);
    ASSERT_TRUE(fa && fb);
    const Bytes pak = cat({head, *fa, mid, *fb, tail});
    const auto cls = analysis::classify(pak, pak.size(), "assets.pak");
    EXPECT_NE(
        std::find(cls.recommended_transforms.begin(), cls.recommended_transforms.end(), "zstd-recompress"),
        cls.recommended_transforms.end());

    auto o = round_trip(tf, pak);
    ASSERT_TRUE(o);
    EXPECT_EQ(o->parts[0], cat({head, mid, tail}));
    EXPECT_EQ(o->parts[1], cat({a, b}));
    ASSERT_EQ(o->part_boundaries.size(), 2u);
    EXPECT_EQ(o->part_boundaries[1], (std::vector<std::uint64_t>{0, a.size()}));

    // Custom 4 KiB window stream is rebuilt byte-for-byte in version 2, while
    // internal hashLog overrides not visible in the frame header stay untouched.
    const Bytes custom = custom_window_zstd(data);
    auto cw = round_trip(tf, custom);
    ASSERT_TRUE(cw);
    EXPECT_EQ(cw->parts[1], data);
    const Bytes foreign = foreign_hashlog_zstd(data);
    auto nr = tf.forward(foreign, {});
    ASSERT_TRUE(nr);
    EXPECT_FALSE(*nr);
}

TEST(StreamRebuilders, Lz4FramesAcrossFastAndHcLinkedAndChecksumsRebuild) {
    const StreamTransform& tf = transforms::lz4_rebuild();
    // 160 KiB spans 3 blocks at 64 KiB max block size, exercising linked history.
    const Bytes data = text_blob(160000, 202);
    for (const int level : {0, 2, 6, 9, 12}) {
        for (const bool linked : {false, true}) {
            SCOPED_TRACE(std::format("level={} linked={}", level, linked));
            auto f = transforms::pinned_lz4_frame(data, level, 0x40, linked, !linked, linked, true);
            ASSERT_TRUE(f) << f.error().message;
            auto o = round_trip(tf, *f);
            ASSERT_TRUE(o);
            EXPECT_TRUE(o->parts[0].empty());
            EXPECT_EQ(o->parts[1], data);
        }
    }

    // Mixed compressible + incompressible blocks (raw block fallback inside LZ4 frame).
    const Bytes mixed = cat({text_blob(70000, 3), random_blob(70000, 4), text_blob(70000, 5)});
    auto mf = transforms::pinned_lz4_frame(mixed, 0, 0x40, false, true, true, true);
    ASSERT_TRUE(mf) << mf.error().message;
    auto mo = round_trip(tf, *mf);
    ASSERT_TRUE(mo);
    EXPECT_EQ(mo->parts[1], mixed);

    // Embedded LZ4 frames inside a binary container are detected by identify() and rebuilt.
    const Bytes head{'P', 'A', 'K', '4', 0, 1, 2, 3}, tail{'T', 'A', 'I', 'L'};
    auto f2 = transforms::pinned_lz4_frame(text_blob(24000, 6), 9, 0x70, false, false, false, true);
    ASSERT_TRUE(f2);
    const Bytes pak = cat({head, *mf, *f2, tail});
    const auto cls = analysis::classify(pak, pak.size(), "chunks.bin");
    EXPECT_NE(
        std::find(cls.recommended_transforms.begin(), cls.recommended_transforms.end(), "lz4-recompress"),
        cls.recommended_transforms.end());
    auto po = round_trip(tf, pak);
    ASSERT_TRUE(po);
    EXPECT_EQ(po->parts[0], cat({head, tail}));
    ASSERT_EQ(po->part_boundaries.size(), 2u);
    EXPECT_EQ(po->part_boundaries[1], (std::vector<std::uint64_t>{0, mixed.size()}));
}

TEST(StreamRebuilders, XzStreamsAcrossPresetsExtremeAndChecksRebuild) {
    const StreamTransform& tf = transforms::xz_rebuild();
    const Bytes data = text_blob(40000, 303);
    for (const auto& [preset, extreme, check] : {
             std::tuple{0, false, std::uint8_t{0}},
             std::tuple{3, false, std::uint8_t{1}},
             std::tuple{6, false, std::uint8_t{4}},
             std::tuple{9, false, std::uint8_t{10}},
             std::tuple{1, true, std::uint8_t{4}},
             std::tuple{6, true, std::uint8_t{1}},
         }) {
        SCOPED_TRACE(std::format("preset={} extreme={} check={}", preset, extreme, check));
        auto s = transforms::pinned_xz_stream(data, preset, extreme, check);
        ASSERT_TRUE(s) << s.error().message;
        auto o = round_trip(tf, *s);
        ASSERT_TRUE(o);
        EXPECT_TRUE(o->parts[0].empty());
        EXPECT_EQ(o->parts[1], data);
    }

    const Bytes a = text_blob(25000, 11), b = text_blob(18000, 12);
    auto sa = transforms::pinned_xz_stream(a, 6, false, 4);
    auto sb = transforms::pinned_xz_stream(b, 2, true, 1);
    ASSERT_TRUE(sa && sb);
    const Bytes embedded = cat({Bytes{'F', 'W', '0', '0'}, *sa, Bytes{0, 0}, *sb});
    const auto cls = analysis::classify(embedded, embedded.size(), "image.fw");
    EXPECT_NE(
        std::find(cls.recommended_transforms.begin(), cls.recommended_transforms.end(), "xz-recompress"),
        cls.recommended_transforms.end());
    auto o = round_trip(tf, embedded);
    ASSERT_TRUE(o);
    EXPECT_EQ(o->parts[0], (Bytes{'F', 'W', '0', '0', 0, 0}));
    EXPECT_EQ(o->parts[1], cat({a, b}));
    ASSERT_EQ(o->part_boundaries.size(), 2u);
    EXPECT_EQ(o->part_boundaries[1], (std::vector<std::uint64_t>{0, a.size()}));

    // Version 2: BCJ + LZMA2 and Delta + LZMA2 .xz filter chains rebuild byte-for-byte.
    {
        lzma_options_lzma lo{};
        lzma_lzma_preset(&lo, 6);
        lo.dict_size = 1u << 16; // custom non-preset dictionary size
        lzma_filter bcj_chain[] = {
            {LZMA_FILTER_X86, nullptr}, {LZMA_FILTER_LZMA2, &lo}, {LZMA_VLI_UNKNOWN, nullptr}};
        Bytes bcj_xz(data.size() + 4096);
        std::size_t bcj_pos = 0;
        ASSERT_EQ(lzma_stream_buffer_encode(bcj_chain, LZMA_CHECK_CRC64, nullptr, data.data(), data.size(),
                                            bcj_xz.data(), &bcj_pos, bcj_xz.size()),
                  LZMA_OK);
        bcj_xz.resize(bcj_pos);
        auto bo = round_trip(tf, bcj_xz);
        ASSERT_TRUE(bo);
        EXPECT_EQ(bo->parts[1], data);

        lzma_options_delta dop{};
        dop.type = LZMA_DELTA_TYPE_BYTE;
        dop.dist = 4;
        lzma_filter delta_chain[] = {
            {LZMA_FILTER_DELTA, &dop}, {LZMA_FILTER_LZMA2, &lo}, {LZMA_VLI_UNKNOWN, nullptr}};
        Bytes delta_xz(data.size() + 4096);
        std::size_t delta_pos = 0;
        ASSERT_EQ(lzma_stream_buffer_encode(delta_chain, LZMA_CHECK_CRC32, nullptr, data.data(), data.size(),
                                            delta_xz.data(), &delta_pos, delta_xz.size()),
                  LZMA_OK);
        delta_xz.resize(delta_pos);
        auto dlt = round_trip(tf, delta_xz);
        ASSERT_TRUE(dlt);
        EXPECT_EQ(dlt->parts[1], data);

        // Also verify streaming lzma_stream_encoder (without Block Header sizes) with BCJ + custom dict_size.
        lzma_stream strm = LZMA_STREAM_INIT;
        ASSERT_EQ(lzma_stream_encoder(&strm, bcj_chain, LZMA_CHECK_CRC64), LZMA_OK);
        Bytes stream_bcj(data.size() + 4096);
        strm.next_in = data.data();
        strm.avail_in = data.size();
        strm.next_out = stream_bcj.data();
        strm.avail_out = stream_bcj.size();
        ASSERT_EQ(lzma_code(&strm, LZMA_FINISH), LZMA_STREAM_END);
        stream_bcj.resize(stream_bcj.size() - strm.avail_out);
        lzma_end(&strm);
        auto sbo = round_trip(tf, stream_bcj);
        ASSERT_TRUE(sbo);
        EXPECT_EQ(sbo->parts[1], data);
    }
}

TEST(StreamRebuilders, ExpansionBudgetsAndMalformedInverseInputsAreRejected) {
    const Bytes data = text_blob(250000, 404);
    const auto zs = transforms::pinned_zstd_frame(data, 6, true, true, true);
    const auto lz = transforms::pinned_lz4_frame(data, 9, 0x70, false, false, true, true);
    const auto xz = transforms::pinned_xz_stream(data, 6, false, 4);
    const auto sn = transforms::pinned_snappy_framed(data, 1, false);
    const auto lm = transforms::pinned_lzip_member(data, 6, false);
    ASSERT_TRUE(zs && lz && xz && sn && lm);

    struct Pair {
        const StreamTransform* tf;
        Bytes stream;
        std::uint8_t bad_param_byte;
    };
    for (const Pair& p : {
             Pair{&transforms::zstd_rebuild(), *zs, std::uint8_t{99}},
             Pair{&transforms::lz4_rebuild(), *lz, std::uint8_t{1}},     // level 1 is invalid (0 or 2..12)
             Pair{&transforms::xz_rebuild(), *xz, std::uint8_t{12}},     // preset 12 is invalid (0..9)
             Pair{&transforms::snappy_rebuild(), *sn, std::uint8_t{9}},  // flag 9 is invalid
             Pair{&transforms::lzma_rebuild(), *lm, std::uint8_t{0xFF}}, // kind 3 is invalid
         }) {
        SCOPED_TRACE(p.tf->info().key);
        TransformContext tight;
        tight.max_expansion = p.stream.size() + 4096;
        auto blocked = p.tf->forward(p.stream, tight);
        ASSERT_TRUE(blocked);
        EXPECT_FALSE(*blocked);

        const Bytes in = cat({Bytes{'A', 'B', 'C'}, p.stream, Bytes{'Z'}});
        auto f = p.tf->forward(in, {});
        ASSERT_TRUE(f && *f);
        const auto& good = (*f)->parts;
        const Bytes params = (*f)->params;

        auto fails = [&](const std::vector<Bytes>& parts, ByteSpan par, std::uint64_t expected) {
            std::vector<ByteSpan> spans(parts.begin(), parts.end());
            auto r = p.tf->inverse(spans, par, expected, {});
            return !r && r.error().code == ErrorCode::corrupt;
        };
        EXPECT_TRUE(fails({good[0]}, params, in.size()));
        EXPECT_TRUE(fails({good[0], good[1], {}}, params, in.size()));
        EXPECT_TRUE(fails(good, params, in.size() + 1));
        EXPECT_TRUE(fails(good, params, in.size() - 1));
        EXPECT_TRUE(fails(good, Bytes{0}, in.size()));
        EXPECT_TRUE(fails(good, ByteSpan(params).first(params.size() - 1), in.size()));
        {
            Bytes trailing = params;
            trailing.push_back(0);
            EXPECT_TRUE(fails(good, trailing, in.size()));
        }
        {
            Bytes bad_code = params;
            bad_code[1] = p.bad_param_byte;
            EXPECT_TRUE(fails(good, bad_code, in.size()));
        }
        {
            auto extra = good;
            extra[1].push_back('x');
            EXPECT_TRUE(fails(extra, params, in.size() + 1));
        }
    }
}

TEST(StreamRebuilders, ArchivesRepackNestedContainersAndPakBlobsBitExactly) {
    TempDir dir;
    const Bytes jpg = sample_jpeg();
    const Bytes txt_a = text_blob(45000, 501);
    const Bytes txt_b = text_blob(45000, 502);
    const Bytes tar_inner = testdata::tar_file({{"photo.jpg", jpg}, {"script.txt", txt_a}});
    const Bytes ctrl_tar = testdata::tar_file({{"control", text_blob(4096, 503)}});

    const auto tar_zst = transforms::pinned_zstd_frame(tar_inner, 3, true, true, true);
    const auto tar_lz4 = transforms::pinned_lz4_frame(tar_inner, 0, 0x70, false, false, true, true);
    const auto tar_xz = transforms::pinned_xz_stream(tar_inner, 3, false, 4);
    const auto ctrl_xz = transforms::pinned_xz_stream(ctrl_tar, 3, false, 4);
    const auto jpg_zst = transforms::pinned_zstd_frame(jpg, 3, true, true, true);
    const auto txt_zst = transforms::pinned_zstd_frame(txt_b, 3, true, false, true);
    ASSERT_TRUE(tar_zst && tar_lz4 && tar_xz && ctrl_xz && jpg_zst && txt_zst);

    const Bytes deb = deb_package({
        {"debian-binary", Bytes{'2', '.', '0', '\n'}},
        {"control.tar.xz", *ctrl_xz},
        {"data.tar.zst", *tar_zst},
    });
    EXPECT_EQ(analysis::classify(deb, deb.size(), "pkg.deb").recommended_transforms,
              (std::vector<std::string>{"container-decompose", "xz-recompress", "zstd-recompress"}));

    const Bytes pak = cat({Bytes{'G', 'P', 'A', 'K', 0, 0, 0, 2}, *jpg_zst, Bytes(16, 0), *txt_zst});

    write_disk_file(dir / "in/bundle.tar.zst", *tar_zst);
    write_disk_file(dir / "in/bundle.tar.lz4", *tar_lz4);
    write_disk_file(dir / "in/bundle.tar.xz", *tar_xz);
    write_disk_file(dir / "in/package.deb", deb);
    write_disk_file(dir / "in/assets.pak", pak);

    engine::CreateOptions co;
    co.inputs = {dir / "in"};
    co.output = dir / "repacked.pkra";
    co.profile = *config::find_builtin("Maximum");
    co.profile.optimization.transform_guard = false;
    co.deterministic = true;
    co.overwrite = true;
    engine::Progress pr;
    const auto cr = engine::create_archive(co, pr);
    ASSERT_TRUE(cr) << cr.error().message;
    EXPECT_EQ(cr->reencoded_files, 0u);
    EXPECT_LT(cr->archive_bytes, cr->input_bytes);

    auto saw_applied = [&](std::string_view method) {
        for (const auto& t : cr->transforms)
            if (t.applied && t.method == method)
                return true;
        return false;
    };
    EXPECT_TRUE(saw_applied("zstd-rebuild"));
    EXPECT_TRUE(saw_applied("lz4-rebuild"));
    EXPECT_TRUE(saw_applied("xz-rebuild"));
    EXPECT_TRUE(saw_applied("container-split"));
    EXPECT_TRUE(saw_applied("jpeg-brunsli"));

    engine::Progress vpr;
    const auto vr = engine::verify_archive(co.output, {}, vpr);
    ASSERT_TRUE(vr) << vr.error().message;
    EXPECT_TRUE(vr->ok());

    engine::ExtractOptions eo;
    eo.archive = co.output;
    eo.destination = dir / "out";
    engine::Progress epr;
    const auto er = engine::extract_archive(eo, epr);
    ASSERT_TRUE(er) << er.error().message;

    EXPECT_EQ(read_disk_file(dir / "out/in/bundle.tar.zst"), *tar_zst);
    EXPECT_EQ(read_disk_file(dir / "out/in/bundle.tar.lz4"), *tar_lz4);
    EXPECT_EQ(read_disk_file(dir / "out/in/bundle.tar.xz"), *tar_xz);
    EXPECT_EQ(read_disk_file(dir / "out/in/package.deb"), deb);
    EXPECT_EQ(read_disk_file(dir / "out/in/assets.pak"), pak);
}

TEST(StreamRebuilders, ContentFidelityReencodesForeignGzipAndZstdWithProvenance) {
    TempDir dir;
    const Bytes jpg = sample_jpeg();
    const Bytes txt = text_blob(90000, 601);
    const Bytes tar = testdata::tar_file({{"photo.jpg", jpg}, {"notes.txt", txt}});

    // Foreign encoders not byte-reproducible by single-pass rebuilders.
    const Bytes foreign_tgz = flushed_gzip(tar);
    const Bytes foreign_zst = foreign_hashlog_zstd(tar);

    write_disk_file(dir / "in/foreign.tar.gz", foreign_tgz);
    write_disk_file(dir / "in/foreign.tar.zst", foreign_zst);

    // Default fidelity = bytes preserves exact original container bytes.
    engine::CreateOptions bytes_co;
    bytes_co.inputs = {dir / "in"};
    bytes_co.output = dir / "bytes.pkra";
    bytes_co.profile = *config::find_builtin("Maximum");
    bytes_co.deterministic = true;
    bytes_co.overwrite = true;
    engine::Progress p1;
    const auto bytes_cr = engine::create_archive(bytes_co, p1);
    ASSERT_TRUE(bytes_cr) << bytes_cr.error().message;
    EXPECT_EQ(bytes_cr->reencoded_files, 0u);

    // Opt-in fidelity = content re-encodes both containers, decomposes the TAR + JPEG,
    // and records ContentOrigin kinds 2 (gzip) and 3 (zstd).
    engine::CreateOptions content_co = bytes_co;
    content_co.output = dir / "content.pkra";
    content_co.profile.optimization.fidelity = config::Fidelity::content;
    engine::Progress p2;
    const auto content_cr = engine::create_archive(content_co, p2);
    ASSERT_TRUE(content_cr) << content_cr.error().message;
    EXPECT_EQ(content_cr->reencoded_files, 2u);
    EXPECT_LT(content_cr->archive_bytes, bytes_cr->archive_bytes);

    auto reader = archive::ArchiveReader::open(content_co.output);
    ASSERT_TRUE(reader) << reader.error().message;
    bool saw_gzip_origin = false, saw_zstd_origin = false;
    for (const auto& e : reader->index().entries) {
        if (!e.meta.content_origin)
            continue;
        if (e.name == "foreign.tar.gz") {
            saw_gzip_origin = true;
            EXPECT_EQ(e.meta.content_origin->kind, 2u);
            EXPECT_EQ(e.meta.content_origin->size, foreign_tgz.size());
            EXPECT_EQ(e.meta.content_origin->digest, Blake3::hash(foreign_tgz));
        } else if (e.name == "foreign.tar.zst") {
            saw_zstd_origin = true;
            EXPECT_EQ(e.meta.content_origin->kind, 3u);
            EXPECT_EQ(e.meta.content_origin->size, foreign_zst.size());
            EXPECT_EQ(e.meta.content_origin->digest, Blake3::hash(foreign_zst));
        }
    }
    EXPECT_TRUE(saw_gzip_origin);
    EXPECT_TRUE(saw_zstd_origin);

    engine::Progress vp;
    const auto vr = engine::verify_archive(content_co.output, {}, vp);
    ASSERT_TRUE(vr) << vr.error().message;
    EXPECT_TRUE(vr->ok());
    const engine::ContentMap cmap(reader->index());
    bool saw_gzip_meta = false, saw_zstd_meta = false;
    for (std::size_t i = 0; i < reader->index().entries.size(); ++i) {
        const auto det = cmap.details(i);
        const std::string text = engine::entry_details_to_text(det);
        if (text.find("gzip stream deflated again") != std::string::npos)
            saw_gzip_meta = true;
        if (text.find("Zstandard frame compressed again") != std::string::npos)
            saw_zstd_meta = true;
    }
    EXPECT_TRUE(saw_gzip_meta);
    EXPECT_TRUE(saw_zstd_meta);

    engine::ExtractOptions eo;
    eo.archive = content_co.output;
    eo.destination = dir / "out";
    engine::Progress p3;
    ASSERT_TRUE(engine::extract_archive(eo, p3));

    const Bytes out_tgz = read_disk_file(dir / "out/in/foreign.tar.gz");
    const Bytes out_zst = read_disk_file(dir / "out/in/foreign.tar.zst");

    // Verify both extracted files decompress to the exact original TAR byte-for-byte.
    Bytes gunzipped(tar.size());
    std::size_t actual_gz = 0;
    libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(libdeflate_gzip_decompress(d, out_tgz.data(), out_tgz.size(), gunzipped.data(),
                                         gunzipped.size(), &actual_gz),
              LIBDEFLATE_SUCCESS);
    libdeflate_free_decompressor(d);
    EXPECT_EQ(actual_gz, tar.size());
    EXPECT_EQ(gunzipped, tar);

    Bytes unzstd(tar.size());
    const std::size_t actual_zst =
        ZSTD_decompress(unzstd.data(), unzstd.size(), out_zst.data(), out_zst.size());
    ASSERT_FALSE(ZSTD_isError(actual_zst));
    EXPECT_EQ(actual_zst, tar.size());
    EXPECT_EQ(unzstd, tar);
}

TEST(StreamRebuilders, BrotliStreamsAcrossQualitiesModesAndLargeWindowsRebuild) {
    const StreamTransform& tf = transforms::brotli_rebuild();
    const Bytes data = text_blob(96000, 701); // > 64 KiB exercises one-shot vs streamed SIZE_HINT
    for (const auto& [q, lgwin, mode, large, streamed] : {
             std::tuple{0, std::uint8_t{18}, std::uint8_t{0}, false, false},
             std::tuple{1, std::uint8_t{20}, std::uint8_t{1}, false, false},
             std::tuple{6, std::uint8_t{22}, std::uint8_t{0}, false, false},
             std::tuple{6, std::uint8_t{22}, std::uint8_t{0}, false, true},
             std::tuple{9, std::uint8_t{16}, std::uint8_t{2}, false, false},
             std::tuple{11, std::uint8_t{22}, std::uint8_t{1}, false, false},
             std::tuple{9, std::uint8_t{26}, std::uint8_t{0}, true, false},
         }) {
        SCOPED_TRACE(
            std::format("q={} lgwin={} mode={} large={} streamed={}", q, lgwin, mode, large, streamed));
        auto br = transforms::pinned_brotli_stream(data, q, lgwin, mode, large, streamed);
        ASSERT_TRUE(br) << br.error().message;
        auto o = round_trip(tf, *br);
        ASSERT_TRUE(o);
        EXPECT_TRUE(o->parts[0].empty());
        EXPECT_EQ(o->parts[1], data);
    }

    // Concatenated Brotli streams with a short trailer record part_boundaries.
    const Bytes a = text_blob(20000, 702), b = text_blob(14000, 703);
    auto s1 = transforms::pinned_brotli_stream(a, 6, 20, 0, false, false);
    auto s2 = transforms::pinned_brotli_stream(b, 9, 18, 1, false, false);
    ASSERT_TRUE(s1 && s2);
    const Bytes joined = cat({*s1, *s2, Bytes{'\n'}});
    auto jo = round_trip(tf, joined);
    ASSERT_TRUE(jo);
    EXPECT_EQ(jo->parts[0], Bytes{'\n'});
    EXPECT_EQ(jo->parts[1], cat({a, b}));
    ASSERT_EQ(jo->part_boundaries.size(), 2u);
    EXPECT_EQ(jo->part_boundaries[1], (std::vector<std::uint64_t>{0, a.size()}));

    // Expansion budget and malformed inverse parameters are rejected.
    TransformContext tight;
    tight.max_expansion = s1->size() + 1024;
    auto blocked = tf.forward(*s1, tight);
    ASSERT_TRUE(blocked);
    EXPECT_FALSE(*blocked);
    Bytes bad_params = jo->params;
    bad_params[1] = 99; // invalid quality
    std::vector<ByteSpan> spans(jo->parts.begin(), jo->parts.end());
    EXPECT_FALSE(tf.inverse(spans, bad_params, joined.size(), {}));
}

TEST(StreamRebuilders, SnappyFramedStreamsAcrossLevelsRawChunksAndCustomFlushesRebuild) {
    const StreamTransform& tf = transforms::snappy_rebuild();
    // Mixed compressible + incompressible data spans 3 x 64 KiB chunks, exercising 0x00 and 0x01 chunks.
    const Bytes mixed = cat({text_blob(70000, 801), random_blob(70000, 802), text_blob(40000, 803)});
    for (const int level : {1, 2}) {
        for (const bool always_comp : {false, true}) {
            SCOPED_TRACE(std::format("level={} always_comp={}", level, always_comp));
            auto s = transforms::pinned_snappy_framed(mixed, level, always_comp);
            ASSERT_TRUE(s) << s.error().message;
            auto o = round_trip(tf, *s);
            ASSERT_TRUE(o);
            EXPECT_TRUE(o->parts[0].empty());
            EXPECT_EQ(o->parts[1], mixed);
        }
    }

    // Custom flush sizes (e.g. 12000 + 8000 bytes) trigger the 0x80 per-chunk descriptor table.
    auto s_a = transforms::pinned_snappy_framed(text_blob(12000, 804), 1, false);
    auto s_b = transforms::pinned_snappy_framed(text_blob(8000, 805), 2, true);
    ASSERT_TRUE(s_a && s_b);
    // Strip the 10-byte stream identifier from s_b so its chunk follows s_a's chunk inside one framed stream!
    Bytes custom = *s_a;
    custom.insert(custom.end(), s_b->begin() + 10, s_b->end());
    auto co = round_trip(tf, custom);
    ASSERT_TRUE(co);
    EXPECT_TRUE(co->parts[0].empty());
    EXPECT_EQ(co->parts[1].size(), 20000u);

    // Embedded Snappy framed streams inside a binary container are detected and rebuilt; corrupted CRC-32C
    // stays untouched.
    const Bytes pak = cat({Bytes{'S', 'P', 'A', 'K'}, custom, Bytes{'E', 'O', 'F'}});
    const auto cls = analysis::classify(pak, pak.size(), "table.bin");
    EXPECT_NE(
        std::find(cls.recommended_transforms.begin(), cls.recommended_transforms.end(), "snappy-recompress"),
        cls.recommended_transforms.end());
    auto po = round_trip(tf, pak);
    ASSERT_TRUE(po);
    EXPECT_EQ(po->parts[0], (Bytes{'S', 'P', 'A', 'K', 'E', 'O', 'F'}));

    Bytes bad_crc = *s_a;
    bad_crc[15] ^= 0xFF; // flip CRC-32C byte in first data chunk
    auto nr = tf.forward(bad_crc, {});
    ASSERT_TRUE(nr);
    EXPECT_FALSE(*nr);
}

TEST(StreamRebuilders, LzmaLzipAloneAndZip14StreamsRebuild) {
    const StreamTransform& tf = transforms::lzma_rebuild();
    const Bytes data = text_blob(48000, 901);

    // 1. lzip (.lz) members across presets and extreme, standalone and embedded.
    for (const auto& [preset, extreme] :
         {std::pair{1, false}, std::pair{6, false}, std::pair{6, true}, std::pair{9, false}}) {
        SCOPED_TRACE(std::format("lzip preset={} extreme={}", preset, extreme));
        auto lz = transforms::pinned_lzip_member(data, preset, extreme);
        ASSERT_TRUE(lz) << lz.error().message;
        auto o = round_trip(tf, *lz);
        ASSERT_TRUE(o);
        EXPECT_TRUE(o->parts[0].empty());
        EXPECT_EQ(o->parts[1], data);
    }

    // 2. Standalone LZMA_Alone (.lzma) with unknown size (0xFF*8) and known 64-bit size, with and without
    // EOPM.
    for (const bool known : {false, true}) {
        for (const bool eopm : {true, false}) {
            if (!known && !eopm)
                continue; // unknown size requires EOPM in LZMA_Alone
            SCOPED_TRACE(std::format("lzma_alone known={} eopm={}", known, eopm));
            auto lm = transforms::pinned_lzma_alone(data, 6, false, known, eopm);
            ASSERT_TRUE(lm) << lm.error().message;
            auto o = round_trip(tf, *lm);
            ASSERT_TRUE(o);
            EXPECT_TRUE(o->parts[0].empty());
            EXPECT_EQ(o->parts[1], data);
        }
    }

    // 3. ZIP method 14 (LZMA) entry with [9, 20, 5, 0] + 5-byte props + raw LZMA1 stream.
    {
        auto alone = transforms::pinned_lzma_alone(data, 6, false, true, false);
        ASSERT_TRUE(alone);
        Bytes z14{9, 20, 5, 0};
        z14.insert(z14.end(), alone->begin(), alone->begin() + 5); // 5-byte LZMA properties
        z14.insert(z14.end(), alone->begin() + 13, alone->end());  // raw LZMA1 bitstream
        const std::string name = "asset.bin";
        const std::uint32_t crc = testdata::crc(data);
        Bytes zip, cd;
        auto put16 = [](Bytes& b, std::uint16_t v) {
            b.push_back(static_cast<std::uint8_t>(v));
            b.push_back(static_cast<std::uint8_t>(v >> 8));
        };
        testdata::le32(zip, 0x04034B50u);
        put16(zip, 63);
        put16(zip, 0);  // bit 1 clear -> size-known without EOPM
        put16(zip, 14); // method 14 = LZMA
        put16(zip, 0);
        put16(zip, 0);
        testdata::le32(zip, crc);
        testdata::le32(zip, static_cast<std::uint32_t>(z14.size()));
        testdata::le32(zip, static_cast<std::uint32_t>(data.size()));
        put16(zip, static_cast<std::uint16_t>(name.size()));
        put16(zip, 0);
        zip.insert(zip.end(), name.begin(), name.end());
        zip.insert(zip.end(), z14.begin(), z14.end());
        const auto cd_off = static_cast<std::uint32_t>(zip.size());
        testdata::le32(cd, 0x02014B50u);
        put16(cd, 63);
        put16(cd, 63);
        put16(cd, 0);
        put16(cd, 14);
        put16(cd, 0);
        put16(cd, 0);
        testdata::le32(cd, crc);
        testdata::le32(cd, static_cast<std::uint32_t>(z14.size()));
        testdata::le32(cd, static_cast<std::uint32_t>(data.size()));
        put16(cd, static_cast<std::uint16_t>(name.size()));
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        testdata::le32(cd, 0);
        testdata::le32(cd, 0);
        cd.insert(cd.end(), name.begin(), name.end());
        zip.insert(zip.end(), cd.begin(), cd.end());
        testdata::le32(zip, 0x06054B50u);
        put16(zip, 0);
        put16(zip, 0);
        put16(zip, 1);
        put16(zip, 1);
        testdata::le32(zip, static_cast<std::uint32_t>(cd.size()));
        testdata::le32(zip, cd_off);
        put16(zip, 0);

        const auto cls = analysis::classify(zip, zip.size(), "bundle.zip");
        EXPECT_NE(std::find(cls.recommended_transforms.begin(), cls.recommended_transforms.end(),
                            "lzma-recompress"),
                  cls.recommended_transforms.end());
        auto zo = round_trip(tf, zip);
        ASSERT_TRUE(zo);
        EXPECT_EQ(zo->parts[1], data);
    }
}

TEST(StreamRebuilders, ContentFidelityReencodesBzip2XzAndStreamingZipWithProvenance) {
    TempDir dir;
    const Bytes jpg = sample_jpeg();
    const Bytes txt = text_blob(80000, 951);
    const Bytes tar = testdata::tar_file({{"photo.jpg", jpg}, {"notes.txt", txt}});

    // 1. Flushed bzip2 stream (BZ_FLUSH mid-stream -> bzip2-rebuild leaves alone, bzip2_reencode
    // canonicalizes).
    Bytes flushed_bz2(tar.size() + 4096);
    {
        bz_stream bz{};
        ASSERT_EQ(BZ2_bzCompressInit(&bz, 9, 0, 30), BZ_OK);
        const std::size_t half = tar.size() / 2;
        bz.next_in = reinterpret_cast<char*>(const_cast<std::uint8_t*>(tar.data()));
        bz.avail_in = static_cast<unsigned int>(half);
        bz.next_out = reinterpret_cast<char*>(flushed_bz2.data());
        bz.avail_out = static_cast<unsigned int>(flushed_bz2.size());
        while (bz.avail_in > 0)
            ASSERT_EQ(BZ2_bzCompress(&bz, BZ_RUN), BZ_RUN_OK);
        while (BZ2_bzCompress(&bz, BZ_FLUSH) == BZ_FLUSH_OK) {
        }
        bz.next_in = reinterpret_cast<char*>(const_cast<std::uint8_t*>(tar.data() + half));
        bz.avail_in = static_cast<unsigned int>(tar.size() - half);
        while (bz.avail_in > 0)
            ASSERT_EQ(BZ2_bzCompress(&bz, BZ_RUN), BZ_RUN_OK);
        while (BZ2_bzCompress(&bz, BZ_FINISH) != BZ_STREAM_END) {
        }
        flushed_bz2.resize(flushed_bz2.size() - bz.avail_out);
        BZ2_bzCompressEnd(&bz);
    }
    auto nr_bz = transforms::bzip2_rebuild().forward(flushed_bz2, {});
    ASSERT_TRUE(nr_bz && !*nr_bz);
    auto re_bz = transforms::bzip2_reencode(flushed_bz2, 16u << 20);
    ASSERT_TRUE(re_bz);
    EXPECT_FALSE(transforms::bzip2_reencode(*re_bz, 16u << 20)); // strictly idempotent

    // 2. Non-preset custom nice_len=19 .xz stream (xz-rebuild leaves alone, xz_reencode canonicalizes).
    Bytes foreign_xz(tar.size() + 4096);
    {
        lzma_options_lzma lo{};
        lzma_lzma_preset(&lo, 6);
        lo.nice_len = 19;
        lzma_filter chain[] = {{LZMA_FILTER_LZMA2, &lo}, {LZMA_VLI_UNKNOWN, nullptr}};
        std::size_t pos = 0;
        ASSERT_EQ(lzma_stream_buffer_encode(chain, LZMA_CHECK_CRC64, nullptr, tar.data(), tar.size(),
                                            foreign_xz.data(), &pos, foreign_xz.size()),
                  LZMA_OK);
        foreign_xz.resize(pos);
    }
    auto nr_xz = transforms::xz_rebuild().forward(foreign_xz, {});
    ASSERT_TRUE(nr_xz && !*nr_xz);
    auto re_xz = transforms::xz_reencode(foreign_xz, 16u << 20);
    ASSERT_TRUE(re_xz);
    EXPECT_FALSE(transforms::xz_reencode(*re_xz, 16u << 20)); // strictly idempotent

    // 3. Streaming ZIP with bit 3 data descriptor (0x08074B50) and Z_SYNC_FLUSH DEFLATE body.
    Bytes streaming_zip;
    {
        z_stream zs{};
        ASSERT_EQ(deflateInit2(&zs, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY), Z_OK);
        Bytes body(txt.size() + 1024);
        const std::size_t half = txt.size() / 2;
        zs.next_in = const_cast<Bytef*>(txt.data());
        zs.avail_in = static_cast<uInt>(half);
        zs.next_out = body.data();
        zs.avail_out = static_cast<uInt>(body.size());
        ASSERT_EQ(deflate(&zs, Z_SYNC_FLUSH), Z_OK);
        zs.next_in = const_cast<Bytef*>(txt.data() + half);
        zs.avail_in = static_cast<uInt>(txt.size() - half);
        ASSERT_EQ(deflate(&zs, Z_FINISH), Z_STREAM_END);
        body.resize(body.size() - zs.avail_out);
        deflateEnd(&zs);

        const std::string name = "notes.txt";
        const std::uint32_t crc = testdata::crc(txt);
        auto put16 = [](Bytes& b, std::uint16_t v) {
            b.push_back(static_cast<std::uint8_t>(v));
            b.push_back(static_cast<std::uint8_t>(v >> 8));
        };
        testdata::le32(streaming_zip, 0x04034B50u);
        put16(streaming_zip, 20);
        put16(streaming_zip, 0x0008); // streaming data descriptor flag
        put16(streaming_zip, 8);
        put16(streaming_zip, 0x1234);
        put16(streaming_zip, 0x5678);
        testdata::le32(streaming_zip, 0);
        testdata::le32(streaming_zip, 0);
        testdata::le32(streaming_zip, 0);
        put16(streaming_zip, static_cast<std::uint16_t>(name.size()));
        put16(streaming_zip, 0);
        streaming_zip.insert(streaming_zip.end(), name.begin(), name.end());
        streaming_zip.insert(streaming_zip.end(), body.begin(), body.end());
        testdata::le32(streaming_zip, 0x08074B50u);
        testdata::le32(streaming_zip, crc);
        testdata::le32(streaming_zip, static_cast<std::uint32_t>(body.size()));
        testdata::le32(streaming_zip, static_cast<std::uint32_t>(txt.size()));

        const auto cd_off = static_cast<std::uint32_t>(streaming_zip.size());
        Bytes cd;
        testdata::le32(cd, 0x02014B50u);
        put16(cd, 20);
        put16(cd, 20);
        put16(cd, 0x0008);
        put16(cd, 8);
        put16(cd, 0x1234);
        put16(cd, 0x5678);
        testdata::le32(cd, crc);
        testdata::le32(cd, static_cast<std::uint32_t>(body.size()));
        testdata::le32(cd, static_cast<std::uint32_t>(txt.size()));
        put16(cd, static_cast<std::uint16_t>(name.size()));
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        testdata::le32(cd, 0);
        testdata::le32(cd, 0);
        cd.insert(cd.end(), name.begin(), name.end());
        streaming_zip.insert(streaming_zip.end(), cd.begin(), cd.end());
        testdata::le32(streaming_zip, 0x06054B50u);
        put16(streaming_zip, 0);
        put16(streaming_zip, 0);
        put16(streaming_zip, 1);
        put16(streaming_zip, 1);
        testdata::le32(streaming_zip, static_cast<std::uint32_t>(cd.size()));
        testdata::le32(streaming_zip, cd_off);
        put16(streaming_zip, 0);
    }
    auto re_zip = transforms::zip_reencode(streaming_zip, 16u << 20);
    ASSERT_TRUE(re_zip);
    EXPECT_FALSE(transforms::zip_reencode(*re_zip, 16u << 20)); // strictly idempotent

    write_disk_file(dir / "in/foreign.tar.bz2", flushed_bz2);
    write_disk_file(dir / "in/foreign.tar.xz", foreign_xz);
    write_disk_file(dir / "in/streaming.zip", streaming_zip);

    engine::CreateOptions co;
    co.inputs = {dir / "in"};
    co.output = dir / "content.pkra";
    co.profile = *config::find_builtin("Maximum");
    co.profile.optimization.fidelity = config::Fidelity::content;
    co.deterministic = true;
    co.overwrite = true;
    engine::Progress pr;
    const auto cr = engine::create_archive(co, pr);
    ASSERT_TRUE(cr) << cr.error().message;
    EXPECT_EQ(cr->reencoded_files, 3u);

    auto reader = archive::ArchiveReader::open(co.output);
    ASSERT_TRUE(reader) << reader.error().message;
    bool saw4 = false, saw5 = false, saw6 = false;
    for (const auto& e : reader->index().entries) {
        if (!e.meta.content_origin)
            continue;
        if (e.name == "foreign.tar.bz2") {
            saw4 = true;
            EXPECT_EQ(e.meta.content_origin->kind, 4u);
        } else if (e.name == "foreign.tar.xz") {
            saw5 = true;
            EXPECT_EQ(e.meta.content_origin->kind, 5u);
        } else if (e.name == "streaming.zip") {
            saw6 = true;
            EXPECT_EQ(e.meta.content_origin->kind, 6u);
        }
    }
    EXPECT_TRUE(saw4 && saw5 && saw6);

    const engine::ContentMap cmap(reader->index());
    bool m4 = false, m5 = false, m6 = false;
    for (std::size_t i = 0; i < reader->index().entries.size(); ++i) {
        const std::string text = engine::entry_details_to_text(cmap.details(i));
        if (text.find("bzip2 stream compressed again") != std::string::npos)
            m4 = true;
        if (text.find("xz stream compressed again") != std::string::npos)
            m5 = true;
        if (text.find("ZIP DEFLATE entries deflated again") != std::string::npos)
            m6 = true;
    }
    EXPECT_TRUE(m4 && m5 && m6);
}
