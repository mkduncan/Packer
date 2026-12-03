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

#include <gtest/gtest.h>
#include <libdeflate.h>
#include <zstd.h>

#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <vector>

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
        if (((s >> 8) & 15) == 0) out.push_back('\n');
    }
    out.resize(n);
    return out;
}

Bytes random_blob(std::size_t n, std::uint32_t seed) {
    Bytes out(n);
    std::mt19937 rng(seed);
    for (auto& b : out) b = static_cast<std::uint8_t>(rng());
    return out;
}

Bytes cat(std::initializer_list<Bytes> parts) {
    Bytes out;
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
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
        if (data.size() & 1) out += '\n';
    }
    return Bytes(out.begin(), out.end());
}

Bytes custom_window_zstd(ByteSpan data) {
    ZSTD_CCtx* c = ZSTD_createCCtx();
    EXPECT_NE(c, nullptr);
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 6);
    ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, 12); // 4 KiB window, never chosen by standard levels on >4 KiB input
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

Bytes libdeflate_gzip(ByteSpan data) {
    libdeflate_compressor* c = libdeflate_alloc_compressor(12);
    EXPECT_NE(c, nullptr);
    Bytes out(libdeflate_gzip_compress_bound(c, data.size()));
    const std::size_t n = libdeflate_gzip_compress(c, data.data(), data.size(), out.data(), out.size());
    EXPECT_GT(n, 0u);
    out.resize(n);
    libdeflate_free_compressor(c);
    return out;
}

std::optional<TransformOutput> round_trip(const StreamTransform& tf, const Bytes& in) {
    auto f = tf.forward(in, {});
    EXPECT_TRUE(f) << f.error().message;
    if (!f || !*f) return std::nullopt;
    const std::vector<ByteSpan> spans((*f)->parts.begin(), (*f)->parts.end());
    auto back = tf.inverse(spans, (*f)->params, in.size(), {});
    EXPECT_TRUE(back) << back.error().message;
    if (back) EXPECT_EQ(*back, in);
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
        const StreamTransform* ptr;
    };
    const Expected cases[] = {
        {"zstd-rebuild", method_id::zstd_rebuild, &transforms::zstd_rebuild()},
        {"lz4-rebuild", method_id::lz4_rebuild, &transforms::lz4_rebuild()},
        {"xz-rebuild", method_id::xz_rebuild, &transforms::xz_rebuild()},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.key);
        const MethodEntry* e = Registry::instance().find(c.key);
        ASSERT_NE(e, nullptr);
        EXPECT_EQ(e->availability, Availability::available);
        EXPECT_EQ(e->transform, c.ptr);
        EXPECT_EQ(e->info.id, c.id);
        EXPECT_EQ(e->info.version, 1u);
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
    EXPECT_NE(std::find(cls.recommended_transforms.begin(), cls.recommended_transforms.end(), "zstd-recompress"),
              cls.recommended_transforms.end());

    auto o = round_trip(tf, pak);
    ASSERT_TRUE(o);
    EXPECT_EQ(o->parts[0], cat({head, mid, tail}));
    EXPECT_EQ(o->parts[1], cat({a, b}));
    ASSERT_EQ(o->part_boundaries.size(), 2u);
    EXPECT_EQ(o->part_boundaries[1], (std::vector<std::uint64_t>{0, a.size()}));

    // Custom 4 KiB window stream is left untouched in byte-exact mode.
    const Bytes custom = custom_window_zstd(data);
    auto nr = tf.forward(custom, {});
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
    EXPECT_NE(std::find(cls.recommended_transforms.begin(), cls.recommended_transforms.end(), "lz4-recompress"),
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
    EXPECT_NE(std::find(cls.recommended_transforms.begin(), cls.recommended_transforms.end(), "xz-recompress"),
              cls.recommended_transforms.end());
    auto o = round_trip(tf, embedded);
    ASSERT_TRUE(o);
    EXPECT_EQ(o->parts[0], (Bytes{'F', 'W', '0', '0', 0, 0}));
    EXPECT_EQ(o->parts[1], cat({a, b}));
    ASSERT_EQ(o->part_boundaries.size(), 2u);
    EXPECT_EQ(o->part_boundaries[1], (std::vector<std::uint64_t>{0, a.size()}));
}

TEST(StreamRebuilders, ExpansionBudgetsAndMalformedInverseInputsAreRejected) {
    const Bytes data = text_blob(250000, 404);
    const auto zs = transforms::pinned_zstd_frame(data, 6, true, true, true);
    const auto lz = transforms::pinned_lz4_frame(data, 9, 0x70, false, false, true, true);
    const auto xz = transforms::pinned_xz_stream(data, 6, false, 4);
    ASSERT_TRUE(zs && lz && xz);

    struct Pair {
        const StreamTransform* tf;
        Bytes stream;
        std::uint8_t bad_param_byte;
    };
    for (const Pair& p : {
             Pair{&transforms::zstd_rebuild(), *zs, std::uint8_t{99}},
             Pair{&transforms::lz4_rebuild(), *lz, std::uint8_t{1}}, // level 1 is invalid (0 or 2..12)
             Pair{&transforms::xz_rebuild(), *xz, std::uint8_t{12}}, // preset 12 is invalid (0..9)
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
            if (t.applied && t.method == method) return true;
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

    // Foreign encoders not byte-reproducible by pinned zlib / standard zstd levels.
    const Bytes foreign_tgz = libdeflate_gzip(tar);
    const Bytes foreign_zst = custom_window_zstd(tar);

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
        if (!e.meta.content_origin) continue;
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
        if (text.find("gzip stream deflated again") != std::string::npos) saw_gzip_meta = true;
        if (text.find("Zstandard frame compressed again") != std::string::npos) saw_zstd_meta = true;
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
    EXPECT_EQ(libdeflate_gzip_decompress(d, out_tgz.data(), out_tgz.size(), gunzipped.data(), gunzipped.size(), &actual_gz),
              LIBDEFLATE_SUCCESS);
    libdeflate_free_decompressor(d);
    EXPECT_EQ(actual_gz, tar.size());
    EXPECT_EQ(gunzipped, tar);

    Bytes unzstd(tar.size());
    const std::size_t actual_zst = ZSTD_decompress(unzstd.data(), unzstd.size(), out_zst.data(), out_zst.size());
    ASSERT_FALSE(ZSTD_isError(actual_zst));
    EXPECT_EQ(actual_zst, tar.size());
    EXPECT_EQ(unzstd, tar);
}
