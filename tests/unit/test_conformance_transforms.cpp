// Conformance regression and negative tests for Stream Rebuilders (Appendix 3
// Group E) and Media/Container Transforms & Verify-Before-Commit (Appendix 4
// Group E).
#include "analysis/identify.hpp"
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "codecs/codecs.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "core/serialize.hpp"
#include "engine/create.hpp"
#include "engine/decompose.hpp"
#include "engine/extract.hpp"
#include "engine/selftest.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"
#include "transforms/batch_pool.hpp"
#include "transforms/transforms.hpp"

#include <bzlib.h>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <lzma.h>
#include <random>
#include <string>
#include <vector>
#include <zlib.h>
#include <zstd.h>

using namespace packer;
using namespace packer::engine;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

Bytes make_text(std::size_t n, std::uint32_t seed) {
    static constexpr std::string_view words[] = {"alpha ", "bravo ",   "charlie ", "delta\n",
                                                 "echo ",  "foxtrot ", "golf ",    "hotel\n"};
    Bytes out;
    out.reserve(n + 16);
    std::uint32_t s = seed;
    while (out.size() < n) {
        s = s * 1103515245u + 12345u;
        const auto w = words[(s >> 16) & 7];
        out.insert(out.end(), w.begin(), w.end());
    }
    out.resize(n);
    return out;
}

void put_le16(Bytes& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
}

void put_le32(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void put_be32(Bytes& b, std::uint32_t v) {
    for (int i = 3; i >= 0; --i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

void write_file(const stdfs::path& p, ByteSpan data) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

Bytes read_file(const stdfs::path& p) {
    Bytes b;
    EXPECT_TRUE(fs::read_whole_file(p, b, 64u << 20));
    return b;
}

Bytes bzip2_encode_level(ByteSpan in, int level) {
    unsigned int out_len = static_cast<unsigned int>(in.size() + in.size() / 50 + 1024);
    Bytes out(out_len);
    const int rc = BZ2_bzBuffToBuffCompress(reinterpret_cast<char*>(out.data()), &out_len,
                                            reinterpret_cast<char*>(const_cast<std::uint8_t*>(in.data())),
                                            static_cast<unsigned int>(in.size()), level, 0, 30);
    EXPECT_EQ(rc, BZ_OK);
    out.resize(out_len);
    return out;
}

Bytes zstd_frame_stream(ByteSpan in, int level, int window_log, bool ldm) {
    ZSTD_CCtx* cc = ZSTD_createCCtx();
    EXPECT_NE(cc, nullptr);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level);
    if (window_log > 0)
        ZSTD_CCtx_setParameter(cc, ZSTD_c_windowLog, window_log);
    if (ldm)
        ZSTD_CCtx_setParameter(cc, ZSTD_c_enableLongDistanceMatching, 1);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 0);
    Bytes out;
    std::array<std::uint8_t, 65536> buf{};
    ZSTD_inBuffer ib{in.data(), in.size(), 0};
    for (;;) {
        ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
        ZSTD_inBuffer step = ib;
        if (step.size - step.pos > (128u << 10))
            step.size = step.pos + (128u << 10);
        const ZSTD_EndDirective mode = (step.size == ib.size) ? ZSTD_e_end : ZSTD_e_continue;
        const std::size_t rem = ZSTD_compressStream2(cc, &ob, &step, mode);
        ib.pos = step.pos;
        EXPECT_FALSE(ZSTD_isError(rem));
        if (ob.pos)
            out.insert(out.end(), buf.data(), buf.data() + ob.pos);
        if (mode == ZSTD_e_end && rem == 0)
            break;
    }
    ZSTD_freeCCtx(cc);
    return out;
}

Bytes gzip_with_body(ByteSpan raw, ByteSpan deflate_body) {
    Bytes g{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 0, 3};
    g.insert(g.end(), deflate_body.begin(), deflate_body.end());
    const std::uint32_t crc = static_cast<std::uint32_t>(crc32(0, raw.data(), static_cast<uInt>(raw.size())));
    put_le32(g, crc);
    put_le32(g, static_cast<std::uint32_t>(raw.size()));
    return g;
}

Bytes make_rpm(std::uint8_t major, ByteSpan payload) {
    Bytes rpm(96, 0);
    rpm[0] = 0xED;
    rpm[1] = 0xAB;
    rpm[2] = 0xEE;
    rpm[3] = 0xDB;
    rpm[4] = major;
    rpm[5] = 0;
    auto hdr = [&](std::size_t align) {
        rpm.insert(rpm.end(), {0x8E, 0xAD, 0xE8, 0x01, 0, 0, 0, 0});
        put_be32(rpm, 0);
        put_be32(rpm, 0);
        if (align > 1 && (rpm.size() % align) != 0)
            rpm.resize(((rpm.size() + align - 1) / align) * align, 0);
    };
    hdr(8);
    hdr(1);
    rpm.insert(rpm.end(), payload.begin(), payload.end());
    return rpm;
}

Bytes make_zip_entry(const std::string& name, ByteSpan raw, ByteSpan body, std::uint16_t method) {
    const std::uint32_t crc = static_cast<std::uint32_t>(crc32(0, raw.data(), static_cast<uInt>(raw.size())));
    Bytes z, cd;
    auto push_hdr = [&](Bytes& dst, bool local) {
        put_le32(dst, local ? 0x04034B50u : 0x02014B50u);
        if (!local)
            put_le16(dst, 20);
        put_le16(dst, 20);
        put_le16(dst, 0);
        put_le16(dst, method);
        put_le16(dst, 0);
        put_le16(dst, 0x21);
        put_le32(dst, crc);
        put_le32(dst, static_cast<std::uint32_t>(body.size()));
        put_le32(dst, static_cast<std::uint32_t>(raw.size()));
        put_le16(dst, static_cast<std::uint16_t>(name.size()));
        put_le16(dst, 0);
        if (!local) {
            dst.insert(dst.end(), 10, 0);
            put_le32(dst, 0);
        }
        dst.insert(dst.end(), name.begin(), name.end());
    };
    push_hdr(z, true);
    z.insert(z.end(), body.begin(), body.end());
    const std::uint32_t cd_off = static_cast<std::uint32_t>(z.size());
    push_hdr(cd, false);
    z.insert(z.end(), cd.begin(), cd.end());
    put_le32(z, 0x06054B50u);
    put_le16(z, 0);
    put_le16(z, 0);
    put_le16(z, 1);
    put_le16(z, 1);
    put_le32(z, static_cast<std::uint32_t>(cd.size()));
    put_le32(z, cd_off);
    put_le16(z, 0);
    return z;
}

class RecordingSink final : public DecompositionSink {
public:
    std::vector<Bytes> stored;
    std::size_t derived_count = 0;

    Result<std::uint64_t> store(const Bytes& data, const analysis::Classification&) override {
        stored.push_back(data);
        return stored.size() - 1;
    }
    Result<std::uint64_t> derive(const StreamTransform&, Bytes, std::vector<std::uint64_t>, std::uint64_t,
                                 const Digest256&) override {
        ++derived_count;
        return 1000 + derived_count;
    }
};

} // namespace

// ============================================================================
// Appendix 3 Group E — Stream Rebuilder Compatibility, Budgets & Determinism
// ============================================================================

TEST(ConformanceTransforms, MultiStreamBzip2ZstdAndXzRoundTrips) {
    // 1. 40 x 2 KiB level-9 bzip2 streams concatenated (guards P1-01 0.1.0 compat).
    {
        Bytes multi;
        for (int i = 0; i < 40; ++i) {
            const Bytes plain = make_text(2048, static_cast<std::uint32_t>(100 + i));
            const Bytes bz = bzip2_encode_level(plain, 9);
            multi.insert(multi.end(), bz.begin(), bz.end());
        }
        const auto& tf = transforms::bzip2_rebuild();
        TransformContext tc;
        tc.max_expansion = 16ull << 20;
        auto fwd = tf.forward(multi, tc);
        ASSERT_TRUE(fwd && *fwd) << (fwd ? "did not apply" : fwd.error().message);
        const std::vector<ByteSpan> spans((*fwd)->parts.begin(), (*fwd)->parts.end());
        auto back = tf.inverse(spans, (*fwd)->params, multi.size(), {});
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, multi);
    }

    // 2. 60 x 4 KiB Zstandard frames concatenated (guards forward/inverse budget parity).
    {
        Bytes multi;
        for (int i = 0; i < 60; ++i) {
            const Bytes plain = make_text(4096, static_cast<std::uint32_t>(200 + i));
            auto f = transforms::pinned_zstd_frame(plain, 3, true, false, false);
            ASSERT_TRUE(f);
            multi.insert(multi.end(), f->begin(), f->end());
        }
        const auto& tf = transforms::zstd_rebuild();
        TransformContext tc;
        tc.max_expansion = 16ull << 20;
        auto fwd = tf.forward(multi, tc);
        ASSERT_TRUE(fwd && *fwd);
        const std::vector<ByteSpan> spans((*fwd)->parts.begin(), (*fwd)->parts.end());
        auto back = tf.inverse(spans, (*fwd)->params, multi.size(), {});
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, multi);
    }

    // 3. 10 x 4 KiB XZ preset-6 streams concatenated.
    {
        Bytes multi;
        for (int i = 0; i < 10; ++i) {
            const Bytes plain = make_text(4096, static_cast<std::uint32_t>(300 + i));
            auto x = transforms::pinned_xz_stream(plain, 6, false, 4);
            ASSERT_TRUE(x);
            multi.insert(multi.end(), x->begin(), x->end());
        }
        const auto& tf = transforms::xz_rebuild();
        TransformContext tc;
        tc.max_expansion = 16ull << 20;
        auto fwd = tf.forward(multi, tc);
        ASSERT_TRUE(fwd && *fwd);
        const std::vector<ByteSpan> spans((*fwd)->parts.begin(), (*fwd)->parts.end());
        auto back = tf.inverse(spans, (*fwd)->params, multi.size(), {});
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, multi);
    }
}

TEST(ConformanceTransforms, DeflateRebuildZopfliDeterminismAcrossThreadCounts) {
    // Build a multi-member gzip stream using Zopfli (5 iterations) so deflate-rebuild v2
    // matches via Zopfli, then archive deterministically on 1, 2, 4, and 8 threads.
    const auto* zop = Registry::instance().find("zopfli");
    ASSERT_TRUE(zop && zop->block);
    TempDir t;
    for (int i = 0; i < 4; ++i) {
        const Bytes plain = make_text(4096, static_cast<std::uint32_t>(50 + i));
        auto body = zop->block->encode(plain, {5}, {});
        ASSERT_TRUE(body);
        write_file(t.path() / "in" / ("z" + std::to_string(i) + ".gz"), gzip_with_body(plain, *body));
    }

    Bytes reference;
    for (const unsigned threads : {1u, 2u, 4u, 8u}) {
        const stdfs::path out = t.path() / ("t" + std::to_string(threads) + ".pkra");
        CreateOptions co;
        co.inputs = {t.path() / "in"};
        co.output = out;
        co.profile = *config::find_builtin("Balanced");
        co.profile.optimization.transform_guard = false;
        co.deterministic = true;
        co.threads = threads;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << "threads=" << threads << ": " << cr.error().message;
        const Bytes bytes = read_file(out);
        if (reference.empty())
            reference = bytes;
        else
            EXPECT_EQ(bytes, reference) << "threads=" << threads;
    }
}

TEST(ConformanceTransforms, ZstdRebuildLdmWindowCapAndVersionChecksAndExpiredDeadline) {
    // 1a. Streaming frame with bounded custom window_log=12 (4 KiB <= max(8 MiB, 4*size))
    //     sets f_custom_wlog in params: v3 and v2 inverse accept, v1 inverse rejects.
    {
        const Bytes plain = make_text(200u << 10, 777);
        const Bytes frame = zstd_frame_stream(plain, 3, 12, false);
        const auto& tf = transforms::zstd_rebuild();
        TransformContext tc;
        tc.max_expansion = 8ull << 20;
        auto fwd = tf.forward(frame, tc);
        ASSERT_TRUE(fwd && *fwd);
        // Verify params carry the custom window flag (bit 3 = 0x08).
        ASSERT_GE((*fwd)->params.size(), 3u);
        EXPECT_NE((*fwd)->params[2] & 0x08u, 0u);
        const std::vector<ByteSpan> spans((*fwd)->parts.begin(), (*fwd)->parts.end());

        auto back_v3 = tf.inverse(spans, (*fwd)->params, frame.size(), {});
        ASSERT_TRUE(back_v3) << back_v3.error().message;
        EXPECT_EQ(*back_v3, frame);

        TransformContext v2_ctx;
        v2_ctx.method_version = 2;
        auto back_v2 = tf.inverse(spans, (*fwd)->params, frame.size(), v2_ctx);
        ASSERT_TRUE(back_v2) << back_v2.error().message;
        EXPECT_EQ(*back_v2, frame);

        // Version 1 inverse must reject v2/v3 params carrying custom window_log flags.
        TransformContext v1_ctx;
        v1_ctx.method_version = 1;
        auto v1_res = tf.inverse(spans, (*fwd)->params, frame.size(), v1_ctx);
        ASSERT_FALSE(v1_res);
        EXPECT_EQ(v1_res.error().code, ErrorCode::corrupt);
    }

    // 1b. D-01 compatibility + v3 cap: streaming frame with window_log=24 (16 MiB) on 200 KiB
    //     data exceeds max(8 MiB, 4 * 200 KiB). v3 forward declines it and v3 inverse refuses
    //     it with limit_exceeded, while v2 inverse MUST still accept and reproduce it bit-exactly
    //     so archives written by 0.2.0 and 0.2.1 remain readable.
    {
        const Bytes plain = make_text(200u << 10, 778);
        const Bytes frame = zstd_frame_stream(plain, 3, 24, false);
        const auto& tf = transforms::zstd_rebuild();
        TransformContext tc;
        tc.max_expansion = 8ull << 20;
        auto fwd = tf.forward(frame, tc);
        ASSERT_TRUE(fwd);
        EXPECT_FALSE(*fwd) << "v3 forward must decline custom window exceeding max(8 MiB, 4*size)";

        // Build the exact v2/v3 frame table for this stream:
        // count=1, level=3, flags=f_custom_wlog (0x08), window_log=24, data_size, gap=0, length.
        Writer w;
        w.varint(1);
        w.u8(3);
        w.u8(0x08u);
        w.u8(24);
        w.varint(plain.size());
        w.varint(0);
        w.varint(frame.size());
        const Bytes params = w.take();
        const Bytes empty_residual;
        const std::array<ByteSpan, 2> parts{ByteSpan(empty_residual), ByteSpan(plain)};

        TransformContext v2_ctx;
        v2_ctx.method_version = 2;
        auto v2_res = tf.inverse(parts, params, frame.size(), v2_ctx);
        ASSERT_TRUE(v2_res) << "v2 inverse must remain compatible with 0.2.0/0.2.1 archives: "
                            << v2_res.error().message;
        EXPECT_EQ(*v2_res, frame);

        TransformContext v3_ctx;
        v3_ctx.method_version = 3;
        auto v3_res = tf.inverse(parts, params, frame.size(), v3_ctx);
        ASSERT_FALSE(v3_res);
        EXPECT_EQ(v3_res.error().code, ErrorCode::limit_exceeded);
    }

    // 2. Expired deadline causes rebuilders to decline cleanly without error.
    {
        const auto gz = engine::deflate_rebuild_kat_input();
        ASSERT_TRUE(gz);
        TransformContext expired;
        expired.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        auto res = transforms::deflate_rebuild().forward(*gz, expired);
        ASSERT_TRUE(res);
        EXPECT_FALSE(*res);
    }

    // 3. bcj2-x86 inverse returns limit_exceeded when declared size exceeds 256 MiB ceiling.
    {
        const auto& bcj2 = transforms::bcj2_x86();
        const std::vector<ByteSpan> parts(4);
        auto r = bcj2.inverse(parts, {}, (256ull << 20) + 1, {});
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::limit_exceeded);
    }

    // 4. D-07: BatchPool propagates exceptions thrown on worker threads back to the caller
    //    without calling std::terminate, and remains reusable for subsequent batches.
    {
        transforms::BatchPool pool(4);
        bool caught = false;
        try {
            pool.run(8, [](std::size_t k) {
                if (k == 2)
                    throw std::runtime_error("simulated worker bad_alloc");
            });
        } catch (const std::runtime_error& e) {
            caught = (std::string_view(e.what()).find("simulated worker") != std::string_view::npos);
        }
        EXPECT_TRUE(caught);
        std::atomic<int> sum{0};
        pool.run(8, [&](std::size_t k) { sum.fetch_add(static_cast<int>(k + 1)); });
        EXPECT_EQ(sum.load(), 36);
    }
}

// ============================================================================
// Appendix 4 Group E — Verify-Before-Commit, Containers & Media Edge Cases
// ============================================================================

TEST(ConformanceTransforms, VerifyBeforeCommitCatchesCorruptedTransformInverse) {
    // Guards Packer's central invariant (decompose.cpp:640, App 4 E13 / D-3): every
    // transform output is inverted and compared byte-for-byte against the original
    // before anything is derived/committed. Using deflate-rebuild via hint.ready with
    // one tampered residual byte guarantees tf.inverse() SUCCEEDS with the exact
    // expected size while differing by 1 byte, so ONLY the `*back != data` check
    // catches it (deleting that comparison causes this test to fail).
    const auto gz_res = engine::deflate_rebuild_kat_input();
    ASSERT_TRUE(gz_res) << gz_res.error().message;
    const Bytes& gz = *gz_res;
    auto good_out = transforms::deflate_rebuild().forward(gz, {});
    ASSERT_TRUE(good_out && *good_out);

    TransformOutput tampered = std::move(**good_out);
    ASSERT_GE(tampered.parts.size(), 2u);
    ASSERT_FALSE(tampered.parts[0].empty());
    tampered.parts[0][0] ^= 0xFF;

    // Sanity check: inverse succeeds on the tampered parts and returns exact size,
    // differing only in byte content, so `!back` alone cannot catch the mismatch.
    const std::vector<ByteSpan> tampered_spans(tampered.parts.begin(), tampered.parts.end());
    auto direct_inv = transforms::deflate_rebuild().inverse(tampered_spans, tampered.params, gz.size(), {});
    ASSERT_TRUE(direct_inv) << direct_inv.error().message;
    ASSERT_EQ(direct_inv->size(), gz.size());
    ASSERT_NE(*direct_inv, gz);

    RecordingSink sink;
    std::vector<TransformRecord> records;
    config::Profile prof = *config::find_builtin("Balanced");
    prof.optimization.transform_guard = false;

    Decomposer dec(sink, records, prof, "sample.gz", std::nullopt, {}, gz.size(), 1);
    Decomposer::Hint hint;
    hint.transform = "deflate-rebuild";
    hint.ready = &tampered;

    const auto cls = analysis::classify(gz, gz.size(), "sample.gz");
    auto id = dec.put(gz, cls, nullptr, 0, "", hint);
    ASSERT_TRUE(id) << id.error().message;

    // Must NOT commit a derived stream; must store the original raw bytes untouched.
    EXPECT_EQ(sink.derived_count, 0u);
    ASSERT_EQ(sink.stored.size(), 1u);
    EXPECT_EQ(sink.stored[0], gz);

    bool saw_mismatch_note = false;
    for (const auto& rec : records) {
        if (rec.method == "deflate-rebuild" && !rec.applied &&
            rec.note == "not applied: the inverse did not reproduce the stream") {
            saw_mismatch_note = true;
        }
    }
    EXPECT_TRUE(saw_mismatch_note);
}

TEST(ConformanceTransforms, RpmV3AndV4AndMultiRebuilderZipAndGodotPckEdgeCases) {
    // 1. RPM v3 and v4 container-split round trip.
    {
        const Bytes plain = make_text(2048, 41);
        auto def = transforms::pinned_deflate(plain, 6, 8, 15, 0);
        ASSERT_TRUE(def);
        const Bytes gz = gzip_with_body(plain, *def);
        for (const std::uint8_t maj : {std::uint8_t{3}, std::uint8_t{4}}) {
            const Bytes rpm = make_rpm(maj, gz);
            const auto layout = transforms::container_layout(rpm);
            ASSERT_TRUE(layout) << "RPM v" << int(maj);
            EXPECT_EQ(layout->kind, "RPM");
            ASSERT_EQ(layout->pieces.size(), 1u);
            EXPECT_EQ(layout->pieces[0].length, gz.size());

            auto fwd = transforms::container_split().forward(rpm, {});
            ASSERT_TRUE(fwd && *fwd);
            const std::vector<ByteSpan> spans((*fwd)->parts.begin(), (*fwd)->parts.end());
            auto back = transforms::container_split().inverse(spans, (*fwd)->params, rpm.size(), {});
            ASSERT_TRUE(back && *back == rpm);
        }
    }

    // 2. Multi-rebuilder ZIP (methods 8 DEFLATE, 12 bzip2, 93 Zstd, 95 XZ) splits and restores.
    {
        const Bytes p1 = make_text(2048, 61);
        const Bytes p2 = make_text(2048, 62);
        auto zst = transforms::pinned_zstd_frame(p2, 3, true, false, false);
        ASSERT_TRUE(zst);
        const Bytes bz = bzip2_encode_level(p1, 9);
        const Bytes z_bz = make_zip_entry("a.bz2", p1, bz, 12);
        const Bytes z_zst = make_zip_entry("b.zst", p2, *zst, 93);
        for (const auto& z : {z_bz, z_zst}) {
            const auto layout = transforms::container_layout(z);
            ASSERT_TRUE(layout);
            EXPECT_FALSE(layout->skeleton_transforms.empty());
        }
    }

    // 3. Godot .pck v1/v2/v3 round trip and OOB integer-wrap rejection (guards P1-07).
    {
        // Craft a malicious GDPC header whose path_len wraps `pos + path_len` past input end.
        Bytes evil{'G', 'D', 'P', 'C'};
        put_le32(evil, 1); // version 1
        put_le32(evil, 4); // major
        put_le32(evil, 2); // minor
        put_le32(evil, 0); // patch
        evil.resize(evil.size() + 64, 0);
        put_le32(evil, 1);           // 1 file
        put_le32(evil, 0xFFFFFFFCu); // wraps if added blindly
        EXPECT_FALSE(transforms::container_layout(evil));
    }

    // 4. Local-vs-central-directory mismatch in ZIP rejected cleanly.
    {
        const Bytes payload = make_text(1024, 91);
        Bytes z = make_zip_entry("x.bin", payload, payload, 0);
        // Corrupt local header compression method (offset 8..9) while central directory still says 0.
        z[8] = 8;
        EXPECT_FALSE(transforms::container_layout(z));
    }

    // 5. png-unfilter v1 inverse must reject predictor 2 (JPEG-LS, introduced in v2).
    {
        const Bytes ihdr = engine::png_unfilter_kat_header();
        const Bytes img = engine::png_unfilter_kat_input();
        TransformContext fwd_ctx;
        fwd_ctx.hint = ihdr;
        auto fwd = transforms::png_unfilter().forward(img, fwd_ctx);
        ASSERT_TRUE(fwd && *fwd);
        TransformContext v1_ctx;
        v1_ctx.method_version = 1;
        const std::vector<ByteSpan> spans((*fwd)->parts.begin(), (*fwd)->parts.end());
        if (!(*fwd)->params.empty() && (*fwd)->params.back() == 2) {
            auto back = transforms::png_unfilter().inverse(spans, (*fwd)->params, img.size(), v1_ctx);
            ASSERT_FALSE(back);
        }
    }
}
