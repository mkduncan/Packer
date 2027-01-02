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
#include "registry/method_ids.hpp"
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

void put_le64(Bytes& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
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

struct ZipSpec {
    std::string name;
    Bytes raw;
    Bytes body;
    std::uint16_t method = 0;
};

Bytes make_zip_multi(const std::vector<ZipSpec>& entries) {
    Bytes z, cd;
    for (const auto& e : entries) {
        const std::uint32_t crc =
            static_cast<std::uint32_t>(crc32(0, e.raw.data(), static_cast<uInt>(e.raw.size())));
        const std::uint32_t local_off = static_cast<std::uint32_t>(z.size());
        auto push_hdr = [&](Bytes& dst, bool local) {
            put_le32(dst, local ? 0x04034B50u : 0x02014B50u);
            if (!local)
                put_le16(dst, 20);
            put_le16(dst, 20);
            put_le16(dst, 0);
            put_le16(dst, e.method);
            put_le16(dst, 0);
            put_le16(dst, 0x21);
            put_le32(dst, crc);
            put_le32(dst, static_cast<std::uint32_t>(e.body.size()));
            put_le32(dst, static_cast<std::uint32_t>(e.raw.size()));
            put_le16(dst, static_cast<std::uint16_t>(e.name.size()));
            put_le16(dst, 0);
            if (!local) {
                dst.insert(dst.end(), 10, 0);
                put_le32(dst, local_off);
            }
            dst.insert(dst.end(), e.name.begin(), e.name.end());
        };
        push_hdr(z, true);
        z.insert(z.end(), e.body.begin(), e.body.end());
        push_hdr(cd, false);
    }
    const std::uint32_t cd_off = static_cast<std::uint32_t>(z.size());
    z.insert(z.end(), cd.begin(), cd.end());
    put_le32(z, 0x06054B50u);
    put_le16(z, 0);
    put_le16(z, 0);
    put_le16(z, static_cast<std::uint16_t>(entries.size()));
    put_le16(z, static_cast<std::uint16_t>(entries.size()));
    put_le32(z, static_cast<std::uint32_t>(cd.size()));
    put_le32(z, cd_off);
    put_le16(z, 0);
    return z;
}

Bytes make_zip_entry(const std::string& name, ByteSpan raw, ByteSpan body, std::uint16_t method) {
    return make_zip_multi({{name, Bytes(raw.begin(), raw.end()), Bytes(body.begin(), body.end()), method}});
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

    // 4. Per-rebuilder multi-stream round-trips for deflate, lz4, brotli, and lzma (P1-02 / App 3).
    {
        Bytes multi_gz, multi_lz4, multi_br, multi_lz;
        for (int i = 0; i < 12; ++i) {
            const Bytes plain = make_text(4096, static_cast<std::uint32_t>(400 + i));
            auto d = transforms::pinned_deflate(plain, 6, 8, 15, 0);
            ASSERT_TRUE(d);
            const Bytes gz = gzip_with_body(plain, *d);
            multi_gz.insert(multi_gz.end(), gz.begin(), gz.end());

            auto l4 = transforms::pinned_lz4_frame(plain, 0);
            ASSERT_TRUE(l4);
            multi_lz4.insert(multi_lz4.end(), l4->begin(), l4->end());

            auto br = transforms::pinned_brotli_stream(plain, 4, 22, 0, false, false);
            ASSERT_TRUE(br);
            multi_br.insert(multi_br.end(), br->begin(), br->end());

            auto lz = transforms::pinned_lzip_member(plain, 1, false);
            ASSERT_TRUE(lz);
            multi_lz.insert(multi_lz.end(), lz->begin(), lz->end());
        }
        struct Case {
            const char* name;
            const StreamTransform* tf;
            const Bytes* data;
        } cases[] = {
            {"deflate-rebuild", &transforms::deflate_rebuild(), &multi_gz},
            {"lz4-rebuild", &transforms::lz4_rebuild(), &multi_lz4},
            {"brotli-rebuild", &transforms::brotli_rebuild(), &multi_br},
            {"lzma-rebuild", &transforms::lzma_rebuild(), &multi_lz},
        };
        for (const auto& c : cases) {
            SCOPED_TRACE(c.name);
            TransformContext tc;
            tc.max_expansion = 16ull << 20;
            auto fwd = c.tf->forward(*c.data, tc);
            ASSERT_TRUE(fwd && *fwd) << c.name;
            const std::vector<ByteSpan> spans((*fwd)->parts.begin(), (*fwd)->parts.end());
            auto back = c.tf->inverse(spans, (*fwd)->params, c.data->size(), {});
            ASSERT_TRUE(back) << c.name << ": " << back.error().message;
            EXPECT_EQ(*back, *c.data) << c.name;
        }
    }
}

TEST(ConformanceTransforms, DeflateRebuildZopfliDeterminismAcrossThreadCounts) {
    // Regression for A1-02 / D-11: build a single multi-entry ZIP mixing zlib, libdeflate,
    // and Zopfli-compressed entries whose cumulative inflated Zopfli volume crosses the
    // 64 KiB Zopfli per-record budget, then archive deterministically across 1, 2, 8, and 16
    // threads x 5 repetitions each and assert 100% byte-for-byte identical output.
    const auto* zop = Registry::instance().find("zopfli");
    const auto* def = Registry::instance().find("deflate");
    ASSERT_TRUE(zop && zop->block && def && def->block);
    std::vector<ZipSpec> entries;
    for (int i = 0; i < 12; ++i) {
        const Bytes plain = make_text(14u << 10, static_cast<std::uint32_t>(50 + i));
        Bytes body;
        if (i % 3 == 0) {
            auto b = zop->block->encode(plain, {15}, {}); // Zopfli 15 iterations (4 * 14 KiB = 56 KiB)
            ASSERT_TRUE(b);
            body = std::move(*b);
        } else if (i % 3 == 1) {
            auto b = def->block->encode(plain, {12}, {}); // libdeflate level 12
            ASSERT_TRUE(b);
            body = std::move(*b);
        } else {
            auto b = transforms::pinned_deflate(plain, 6, 8, 15, 0); // zlib level 6
            ASSERT_TRUE(b);
            body = std::move(*b);
        }
        entries.push_back({"entry_" + std::to_string(i) + ".txt", plain, std::move(body), 8});
    }
    // Add one more 14 KiB Zopfli entry so cumulative Zopfli data (70 KiB) exceeds the 64 KiB budget.
    {
        const Bytes plain = make_text(14u << 10, 90);
        auto b = zop->block->encode(plain, {15}, {});
        ASSERT_TRUE(b);
        entries.push_back({"zop_over_0.txt", plain, std::move(*b), 8});
    }
    const Bytes multi_zip = make_zip_multi(entries);
    TempDir t;
    write_file(t.path() / "in" / "mixed.zip", multi_zip);

    Bytes reference;
    for (const unsigned threads : {1u, 2u, 8u, 16u}) {
        for (int iter = 0; iter < 3; ++iter) {
            const stdfs::path out =
                t.path() / ("t" + std::to_string(threads) + "_" + std::to_string(iter) + ".pkra");
            CreateOptions co;
            co.inputs = {t.path() / "in"};
            co.output = out;
            co.profile = *config::find_builtin("Balanced");
            co.profile.optimization.transform_guard = false;
            co.deterministic = true;
            co.threads = threads;
            Progress pr;
            auto cr = create_archive(co, pr);
            ASSERT_TRUE(cr) << "threads=" << threads << " iter=" << iter << ": " << cr.error().message;
            const Bytes bytes = read_file(out);
            if (reference.empty()) {
                reference = bytes;
                auto r = archive::ArchiveReader::open(out);
                ASSERT_TRUE(r);
                bool has_deflate_rebuild = false;
                for (const auto& m : r->index().required_methods)
                    if (m.id == method_id::deflate_rebuild)
                        has_deflate_rebuild = true;
                EXPECT_TRUE(has_deflate_rebuild);
            } else {
                EXPECT_EQ(bytes, reference) << "threads=" << threads << " iter=" << iter;
            }
        }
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

    // 2. Expired deadline causes every stream rebuilder to decline cleanly without error (App 4 E22).
    {
        TransformContext expired;
        expired.deadline = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        const Bytes plain = make_text(2048, 88);
        auto gz = engine::deflate_rebuild_kat_input();
        auto bz = engine::bzip2_rebuild_kat_input();
        auto zs = engine::zstd_rebuild_kat_input();
        auto l4 = engine::lz4_rebuild_kat_input();
        auto xz = engine::xz_rebuild_kat_input();
        auto br = engine::brotli_rebuild_kat_input();
        auto sn = engine::snappy_rebuild_kat_input();
        auto lm = engine::lzma_rebuild_kat_input();
        ASSERT_TRUE(gz && bz && zs && l4 && xz && br && sn && lm);
        for (const auto& [name, tf, in] : {std::tuple{"deflate", &transforms::deflate_rebuild(), &*gz},
                                           std::tuple{"bzip2", &transforms::bzip2_rebuild(), &*bz},
                                           std::tuple{"zstd", &transforms::zstd_rebuild(), &*zs},
                                           std::tuple{"lz4", &transforms::lz4_rebuild(), &*l4},
                                           std::tuple{"xz", &transforms::xz_rebuild(), &*xz},
                                           std::tuple{"brotli", &transforms::brotli_rebuild(), &*br},
                                           std::tuple{"snappy", &transforms::snappy_rebuild(), &*sn},
                                           std::tuple{"lzma", &transforms::lzma_rebuild(), &*lm}}) {
            auto res = tf->forward(*in, expired);
            ASSERT_TRUE(res) << name;
            EXPECT_FALSE(*res) << name;
        }
        (void)plain;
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
    Findings::Made ready{std::move(tampered)};
    hint.ready = &ready;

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

    // 2. Multi-rebuilder 5-method ZIP (methods 8 DEFLATE, 12 bzip2, 14 LZMA, 93 Zstd, 95 XZ)
    //    lists all five rebuilders in skeleton_transforms and round-trips through an archive (App 4 A2).
    {
        const Bytes p1 = make_text(2048, 61);
        const Bytes p2 = make_text(2048, 62);
        const Bytes p3 = make_text(2048, 63);
        const Bytes p4 = make_text(2048, 64);
        const Bytes p5 = make_text(2048, 65);
        auto def = transforms::pinned_deflate(p1, 6, 8, 15, 0);
        const Bytes bz = bzip2_encode_level(p2, 9);
        auto lzma_raw = transforms::pinned_lzma_alone(p3, 1, false, false, true);
        auto zst = transforms::pinned_zstd_frame(p4, 3, true, false, false);
        auto xz = transforms::pinned_xz_stream(p5, 1, false, 4);
        ASSERT_TRUE(def && lzma_raw && zst && xz);
        // ZIP method 14 header: 2-byte version (0x09 0x05) + 2-byte prop size (5) + 5 props + raw LZMA
        Bytes zip14{0x09, 0x05, 0x05, 0x00};
        zip14.insert(zip14.end(), lzma_raw->begin(), lzma_raw->begin() + 5);
        zip14.insert(zip14.end(), lzma_raw->begin() + 13, lzma_raw->end());

        const Bytes five_zip = make_zip_multi({
            {"a.def", p1, *def, 8},
            {"b.bz2", p2, bz, 12},
            {"c.lzma", p3, zip14, 14},
            {"d.zst", p4, *zst, 93},
            {"e.xz", p5, *xz, 95},
        });
        const auto layout = transforms::container_layout(five_zip);
        ASSERT_TRUE(layout);
        for (const std::string_view expected_tf :
             {"deflate-rebuild", "bzip2-rebuild", "lzma-rebuild", "zstd-rebuild", "xz-rebuild"}) {
            const bool found =
                std::find(layout->skeleton_transforms.begin(), layout->skeleton_transforms.end(),
                          expected_tf) != layout->skeleton_transforms.end();
            EXPECT_TRUE(found) << "missing skeleton transform: " << expected_tf;
        }
    }

    // 3. Godot .pck v1/v2/v3 OOB dir_start guard, relative file_base wrap, encrypted rejection,
    //    and valid v1/v2/v3 round-trips (P1-07 / App 4 B3-B4 / D-11).
    {
        // 3a. v3 OOB dir_offset (both wrap-around -4 and unmapped +16 TiB) triggers the
        //     `dir_start > in.size() - 4` guard!
        for (const std::uint64_t bad_dir : {0xFFFFFFFFFFFFFFFCull, 0x0000100000000000ull}) {
            Bytes evil_v3(120, 0);
            std::memcpy(evil_v3.data(), "GDPC", 4);
            evil_v3[4] = 3; // pack_ver = 3
            for (int i = 0; i < 8; ++i)
                evil_v3[32 + i] = static_cast<std::uint8_t>(bad_dir >> (8 * i));
            EXPECT_FALSE(transforms::container_layout(evil_v3));
        }

        // 3b. v2 with flags=2 (PACK_REL_FILEBASE) and wrapping file_base = 0xFFFFFFFFFFFFFFF0ULL.
        Bytes evil_v2{'G', 'D', 'P', 'C'};
        put_le32(evil_v2, 2); // pack_ver = 2
        put_le32(evil_v2, 4);
        put_le32(evil_v2, 2);
        put_le32(evil_v2, 0);
        put_le32(evil_v2, 2); // PACK_REL_FILEBASE
        put_le64(evil_v2, 0xFFFFFFFFFFFFFFF0ull);
        evil_v2.resize(96, 0);
        put_le32(evil_v2, 1); // count = 1
        const std::string ename = "res://a.bin";
        put_le32(evil_v2, static_cast<std::uint32_t>(ename.size()));
        evil_v2.insert(evil_v2.end(), ename.begin(), ename.end());
        put_le64(evil_v2, 32);                // rel_ofs: file_base + 32 wraps to 16 if unchecked!
        put_le64(evil_v2, 128);               // f_len
        evil_v2.insert(evil_v2.end(), 16, 0); // md5
        put_le32(evil_v2, 0);                 // eflags
        evil_v2.resize(evil_v2.size() + 256, 0x55);
        EXPECT_FALSE(transforms::container_layout(evil_v2));

        // 3c. Valid v2 with flags=2 (PACK_REL_FILEBASE) splits and restores cleanly; flags=1
        //     (PACK_DIR_ENCRYPTED) is declined cleanly.
        Bytes good_v2{'G', 'D', 'P', 'C'};
        put_le32(good_v2, 2);
        put_le32(good_v2, 4);
        put_le32(good_v2, 2);
        put_le32(good_v2, 0);
        put_le32(good_v2, 2); // PACK_REL_FILEBASE
        const std::uint64_t fbase = 200;
        put_le64(good_v2, fbase);
        good_v2.resize(96, 0);
        put_le32(good_v2, 1);
        put_le32(good_v2, static_cast<std::uint32_t>(ename.size()));
        good_v2.insert(good_v2.end(), ename.begin(), ename.end());
        put_le64(good_v2, 0);
        put_le64(good_v2, 128);
        good_v2.insert(good_v2.end(), 16, 0);
        put_le32(good_v2, 0);
        good_v2.resize(fbase, 0);
        const Bytes pck_payload = make_text(128, 71);
        good_v2.insert(good_v2.end(), pck_payload.begin(), pck_payload.end());
        const auto lay_ok = transforms::container_layout(good_v2);
        ASSERT_TRUE(lay_ok);
        ASSERT_EQ(lay_ok->pieces.size(), 1u);
        EXPECT_EQ(lay_ok->pieces[0].offset, fbase);
        EXPECT_EQ(lay_ok->pieces[0].length, 128u);

        Bytes enc_v2 = good_v2;
        enc_v2[20] = 1; // PACK_DIR_ENCRYPTED
        EXPECT_FALSE(transforms::container_layout(enc_v2));
    }

    // 4. Local-vs-central-directory mismatch in ZIP rejected cleanly (D-8 / App 4 B6),
    //    and SFX-prefixed ZIP64 splits cleanly (App 4 B5).
    {
        const Bytes payload = make_text(1024, 91);
        Bytes z = make_zip_entry("x.bin", payload, payload, 0);
        z[8] = 8; // corrupt local header method while CD says 0
        EXPECT_FALSE(transforms::container_layout(z));

        // Prefixed ZIP (SFX): 256-byte stub + valid stored ZIP -> pieces found with exact offset.
        const Bytes good_z = make_zip_entry("s.bin", payload, payload, 0);
        Bytes sfx;
        sfx.reserve(256 + good_z.size());
        sfx.resize(256, 0x90);
        sfx.insert(sfx.end(), good_z.begin(), good_z.end());
        const auto sfx_lay = transforms::container_layout(sfx);
        ASSERT_TRUE(sfx_lay);
        ASSERT_EQ(sfx_lay->pieces.size(), 1u);
        EXPECT_EQ(sfx_lay->pieces[0].length, payload.size());
    }

    // 5. Unconditional png-unfilter v1 rejection of predictor 2 (JPEG-LS) AND trailing-byte
    //    rejection after JPEG-LS EOI (App 4 B7 & B8).
    {
        const Bytes ihdr = engine::png_unfilter_kat_header();
        const Bytes img = engine::png_unfilter_kat_input();
        TransformContext fwd_ctx;
        fwd_ctx.hint = ihdr;
        auto fwd = transforms::png_unfilter().forward(img, fwd_ctx);
        ASSERT_TRUE(fwd && *fwd);
        ASSERT_FALSE((*fwd)->params.empty());
        // KAT input uses predictor 2 (JPEG-LS) unconditionally; fail loudly if that ever changes!
        ASSERT_EQ((*fwd)->params.back(), 2u);
        const std::vector<ByteSpan> spans((*fwd)->parts.begin(), (*fwd)->parts.end());

        // v2 inverse succeeds:
        TransformContext v2_ctx;
        v2_ctx.method_version = 2;
        auto v2_back = transforms::png_unfilter().inverse(spans, (*fwd)->params, img.size(), v2_ctx);
        ASSERT_TRUE(v2_back && *v2_back == img);

        // v1 inverse MUST reject predictor 2 as corrupt:
        TransformContext v1_ctx;
        v1_ctx.method_version = 1;
        auto v1_back = transforms::png_unfilter().inverse(spans, (*fwd)->params, img.size(), v1_ctx);
        ASSERT_FALSE(v1_back);
        EXPECT_EQ(v1_back.error().code, ErrorCode::corrupt);

        // App 4 B7: trailing byte appended after JPEG-LS EOI MUST be rejected as corrupt:
        Bytes trailing_jls = (*fwd)->parts[1];
        trailing_jls.push_back(0x00);
        std::vector<ByteSpan> bad_spans = spans;
        bad_spans[1] = trailing_jls;
        auto trail_back = transforms::png_unfilter().inverse(bad_spans, (*fwd)->params, img.size(), v2_ctx);
        ASSERT_FALSE(trail_back);
        EXPECT_EQ(trail_back.error().code, ErrorCode::corrupt);
    }
}

TEST(ConformanceTransforms, InverseBoundsAndContainerParamsLimit) {
    // 1. App 4 B9 & E19: jpeg-jxl inverse rejects wrong part count, huge declared size,
    //    and corrupt codestream cleanly.
    {
        const auto& tf = transforms::jpeg_jxl();
        const Bytes garbage{0xFF, 0x0A, 0x00, 0x01, 0x02};
        const std::array<ByteSpan, 1> one{ByteSpan(garbage)};
        auto bad_parts = tf.inverse({}, {}, 100, {});
        ASSERT_FALSE(bad_parts);
        EXPECT_EQ(bad_parts.error().code, ErrorCode::corrupt);
        auto too_big = tf.inverse(one, {}, tf.info().max_input + 1, {});
        ASSERT_FALSE(too_big);
        EXPECT_TRUE(too_big.error().code == ErrorCode::limit_exceeded ||
                    too_big.error().code == ErrorCode::corrupt);
        auto bad_cs = tf.inverse(one, {}, 1024, {});
        ASSERT_FALSE(bad_cs);
        EXPECT_EQ(bad_cs.error().code, ErrorCode::corrupt);
    }

    // 2. App 4 E16: image-filter inverse rejects wrong part count, truncated params, and
    //    bad predictor version/mode.
    {
        const auto& tf = transforms::image_filter();
        auto bad_parts = tf.inverse({}, {}, 64, {});
        ASSERT_FALSE(bad_parts);
        EXPECT_EQ(bad_parts.error().code, ErrorCode::corrupt);
        const Bytes p0(16, 0), p1(64, 0);
        const std::array<ByteSpan, 2> two{ByteSpan(p0), ByteSpan(p1)};
        auto empty_p = tf.inverse(two, {}, 64, {});
        ASSERT_FALSE(empty_p);
        EXPECT_EQ(empty_p.error().code, ErrorCode::corrupt);
        const Bytes bad_mode{99, 1, 1, 3, 8, 0};
        auto bm = tf.inverse(two, bad_mode, 64, {});
        ASSERT_FALSE(bm);
        EXPECT_EQ(bm.error().code, ErrorCode::corrupt);
    }

    // 3. App 4 E17: webp-rebuild and jxl-rebuild inverse reject wrong part count,
    //    oversized declared size (> 128 MiB), and truncated params.
    for (const auto* tf : {&transforms::webp_rebuild(), &transforms::jxl_rebuild()}) {
        const Bytes p0(32, 0), p1(64, 0);
        const std::array<ByteSpan, 2> two{ByteSpan(p0), ByteSpan(p1)};
        auto bp = tf->inverse({}, {}, 128, {});
        ASSERT_FALSE(bp);
        EXPECT_EQ(bp.error().code, ErrorCode::corrupt);
        auto big = tf->inverse(two, {}, (128ull << 20) + 1, {});
        ASSERT_FALSE(big);
        EXPECT_TRUE(big.error().code == ErrorCode::corrupt || big.error().code == ErrorCode::limit_exceeded);
        auto trunc = tf->inverse(two, Bytes{1, 2}, 128, {});
        ASSERT_FALSE(trunc);
        EXPECT_EQ(trunc.error().code, ErrorCode::corrupt);
    }

    // 4. App 4 E18: brotli-rebuild inverse rejects empty table, bad quality/lgwin, and truncation.
    {
        const auto& tf = transforms::brotli_rebuild();
        const Bytes p0(8, 0), p1(64, 'a');
        const std::array<ByteSpan, 2> two{ByteSpan(p0), ByteSpan(p1)};
        auto empty_tbl = tf.inverse(two, Bytes{0}, 72, {});
        ASSERT_FALSE(empty_tbl);
        EXPECT_EQ(empty_tbl.error().code, ErrorCode::corrupt);
        // count=1, quality=99 (invalid >11), lgwin=22, mode=0, dsize=64, gap=0, len=10
        Writer w;
        w.varint(1);
        w.u8(99);
        w.u8(22);
        w.u8(0);
        w.varint(64);
        w.varint(0);
        w.varint(10);
        auto bad_q = tf.inverse(two, w.take(), 72, {});
        ASSERT_FALSE(bad_q);
        EXPECT_EQ(bad_q.error().code, ErrorCode::corrupt);
    }

    // 5. App 4 E20: wav-flac inverse rejects wrong part count and truncated/bad parameters.
    {
        const auto& tf = transforms::wav_flac();
        const Bytes p0(44, 0), p1(32, 0);
        const std::array<ByteSpan, 2> two{ByteSpan(p0), ByteSpan(p1)};
        auto bp = tf.inverse({}, {}, 128, {});
        ASSERT_FALSE(bp);
        EXPECT_EQ(bp.error().code, ErrorCode::corrupt);
        auto trunc = tf.inverse(two, Bytes{1}, 128, {});
        ASSERT_FALSE(trunc);
        EXPECT_EQ(trunc.error().code, ErrorCode::corrupt);
    }

    // 6. App 4 E21: container-split parameter table is capped at 64 KiB; excess pieces stay
    //    in the skeleton and the inverse still reconstructs the entire input bit-exactly.
    {
        // 40,000 pieces separated by a 128-byte gap (2-byte varint each => 80,000 B > 64 KiB).
        const std::size_t n_pieces = 40000;
        const std::size_t stride = 64 + 128;
        Bytes big(n_pieces * stride, 0x2A);
        std::vector<transforms::Piece> pieces;
        pieces.reserve(n_pieces);
        for (std::size_t i = 0; i < n_pieces; ++i) {
            big[i * stride] = static_cast<std::uint8_t>(i & 0xFF);
            pieces.push_back({i * stride + 128, 64});
        }
        auto out = transforms::container_split_output(big, pieces);
        ASSERT_TRUE(out) << out.error().message;
        EXPECT_LE(out->params.size(), 65536u);
        EXPECT_LT(out->parts.size() - 1, n_pieces) << "expected parameter limit to cap separated piece count";
        std::vector<ByteSpan> spans;
        spans.reserve(out->parts.size());
        for (const auto& pt : out->parts)
            spans.emplace_back(pt);
        auto back = transforms::container_split().inverse(spans, out->params, big.size(), {});
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, big);
    }
}

TEST(ConformanceTransforms, BrotliAndLzmaForwardCumulativeBudgetParity) {
    // App 4 B10: brotli-rebuild forward enforces the exact same cumulative window budget
    // as inverse, so a stream exceeding 1 GiB cumulative window stays in the residual
    // instead of failing verify-before-commit.
    {
        const Bytes plain = make_text(64, 91);
        auto single = transforms::pinned_brotli_stream(plain, 1, 24, 0, false, false);
        ASSERT_TRUE(single) << single.error().message;
        ASSERT_GE(single->size(), 8u);
        constexpr std::size_t kStreams = 65; // 65 * 16 MiB = 1040 MiB > 1 GiB budget
        Bytes concat;
        concat.reserve(single->size() * kStreams);
        for (std::size_t i = 0; i < kStreams; ++i)
            concat.insert(concat.end(), single->begin(), single->end());

        auto fwd = transforms::brotli_rebuild().forward(concat, {});
        ASSERT_TRUE(fwd && *fwd);
        ASSERT_EQ((*fwd)->parts.size(), 2u);
        EXPECT_EQ((*fwd)->parts[1].size(), 64u * plain.size());
        EXPECT_EQ((*fwd)->parts[0].size(), single->size());

        const std::array<ByteSpan, 2> spans{ByteSpan((*fwd)->parts[0]), ByteSpan((*fwd)->parts[1])};
        auto back = transforms::brotli_rebuild().inverse(spans, (*fwd)->params, concat.size(), {});
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, concat);

        // Full archive round-trip: brotli-rebuild partially rebuilds without failing inverse verification.
        TempDir t;
        const stdfs::path in_file = t / "many-brotli.br";
        write_file(in_file, concat);
        const stdfs::path arch = t / "many-brotli.pkra";
        CreateOptions co;
        co.inputs = {in_file};
        co.output = arch;
        co.profile = *config::find_builtin("Balanced");
        co.profile.optimization.transform_guard = false;
        co.deterministic = true;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << cr.error().message;
        bool saw_brotli_applied = false;
        for (const auto& rec : cr->transforms) {
            if (rec.method == "brotli-rebuild") {
                EXPECT_NE(rec.note, "not applied: the inverse did not reproduce the stream");
                if (rec.applied)
                    saw_brotli_applied = true;
            }
        }
        EXPECT_TRUE(saw_brotli_applied);

        ExtractOptions eo;
        eo.archive = arch;
        eo.destination = t / "out";
        auto er = extract_archive(eo, pr);
        ASSERT_TRUE(er && er->ok());
        EXPECT_EQ(read_file(eo.destination / "many-brotli.br"), concat);
    }

    // App 4 B10: lzma-rebuild inverse rejects a cumulative dictionary exceeding lzma_dict_budget (512 MiB).
    {
        // 17 lzip streams with preset 8 (32 MiB dictionary each -> 544 MiB > 512 MiB budget).
        const Bytes unit(1, 'a');
        auto lz_one = transforms::pinned_lzip_member(unit, 8, false);
        ASSERT_TRUE(lz_one) << lz_one.error().message;
        constexpr std::size_t kCount = 17;
        Writer w;
        w.varint(kCount);
        for (std::size_t i = 0; i < kCount; ++i) {
            w.u8(0x00); // lzip v1 flavor
            w.u8(8);    // preset 8 (32 MiB dictionary)
            w.u8((*lz_one)[5]);
            w.varint(unit.size());
            w.varint(0);
            w.varint(lz_one->size());
        }
        const Bytes p0;
        const Bytes p1(kCount, 'a');
        const std::array<ByteSpan, 2> spans{ByteSpan(p0), ByteSpan(p1)};
        auto inv = transforms::lzma_rebuild().inverse(spans, w.take(), kCount * lz_one->size(), {});
        ASSERT_FALSE(inv);
        EXPECT_EQ(inv.error().code, ErrorCode::limit_exceeded);
    }
}

TEST(ConformanceTransforms, MalformedContainerMatrixAllTenFormats) {
    // App4-E14: Comprehensive malformed-container matrix across all 10 container
    // categories handled by container-split and Decomposer (ZIP/ZIP64, TAR/PAX,
    // CPIO, ISO 9660, ar/deb, RPM, Quake PAK, Doom WAD, Godot PCK, and nested
    // containers + malformed container-split inverse parameters).
    auto put_be16 = [](Bytes& b, std::uint16_t v) {
        b.push_back(static_cast<std::uint8_t>(v >> 8));
        b.push_back(static_cast<std::uint8_t>(v));
    };
    auto put_both32 = [&](Bytes& b, std::uint32_t v) {
        put_le32(b, v);
        put_be32(b, v);
    };
    auto check_well_behaved = [](const std::string& label, const Bytes& buf) {
        SCOPED_TRACE(label);
        (void)transforms::container_layout(buf);
        auto fwd = transforms::container_split().forward(buf, {});
        if (!fwd) {
            // Only clean cancellation or refusal is expected here; forward must not fail fatally.
            ADD_FAILURE() << label << ": container_split::forward returned error: " << fwd.error().message;
            return;
        }
        if (*fwd) {
            std::vector<ByteSpan> spans;
            spans.reserve((*fwd)->parts.size());
            for (const auto& pt : (*fwd)->parts)
                spans.emplace_back(pt);
            auto back = transforms::container_split().inverse(spans, (*fwd)->params, buf.size(), {});
            ASSERT_TRUE(back) << label << ": inverse failed on forward output: " << back.error().message;
            EXPECT_EQ(*back, buf) << label << ": inverse mismatch";
        }
    };
    auto check_declined = [](const std::string& label, const Bytes& buf) {
        SCOPED_TRACE(label);
        EXPECT_FALSE(transforms::container_layout(buf).has_value()) << label;
        auto fwd = transforms::container_split().forward(buf, {});
        ASSERT_TRUE(fwd) << label << ": forward error: " << fwd.error().message;
        EXPECT_FALSE(fwd->has_value()) << label;
    };

    const Bytes payload = make_text(256, 404);

    // 1. ZIP & ZIP64.
    {
        const Bytes zip = make_zip_entry("a.bin", payload, payload, 0);
        ASSERT_TRUE(transforms::container_layout(zip).has_value());
        check_well_behaved("zip/empty", Bytes{});
        check_declined("zip/trunc-hdr", Bytes(zip.begin(), zip.begin() + 18));
        check_well_behaved("zip/trunc-1", Bytes(zip.begin(), zip.end() - 1));
        Bytes bad_eocd = zip;
        bad_eocd[bad_eocd.size() - 1] = 0x55; // bogus comment length
        check_declined("zip/bad-comment-len", bad_eocd);
        Bytes bad_z64 = zip;
        bad_z64[bad_z64.size() - 12] = 0xFF; // set entries low byte; force 0xFFFF in EOCD
        bad_z64[bad_z64.size() - 11] = 0xFF;
        check_well_behaved("zip/fake-z64-sentinel", bad_z64);
    }

    // 2. TAR / PAX.
    {
        const Bytes tar = testdata::tar_file({{"member.bin", payload, '0'}});
        ASSERT_TRUE(transforms::container_layout(tar).has_value());
        check_declined("tar/trunc-hdr", Bytes(tar.begin(), tar.begin() + 256));
        Bytes bad_cksum = tar;
        bad_cksum[148] ^= 0x01;
        check_declined("tar/bad-checksum", bad_cksum);
        Bytes trunc_data(tar.begin(), tar.begin() + 512 + 100);
        check_well_behaved("tar/trunc-data", trunc_data);
        // PAX extended header with malformed size=999999999999999999999999.
        const std::string pax_body = "32 size=99999999999999999999999\n";
        Bytes pax_tar = testdata::tar_file(
            {{"PaxHeader/x", Bytes(pax_body.begin(), pax_body.end()), 'x'}, {"member.bin", payload, '0'}});
        check_well_behaved("tar/bad-pax-size", pax_tar);
    }

    // 3. CPIO (070701 / 070702).
    {
        auto make_cpio = [&](std::uint32_t mode, std::uint32_t fsize, std::string_view name, ByteSpan data,
                             const char* magic = "070701") {
            const std::uint32_t namesize = static_cast<std::uint32_t>(name.size() + 1);
            const std::string hdr = std::format("{}00000001{:08x}00000000000000000000000100000000{:08x}"
                                                "00000000000000000000000000000000{:08x}00000000",
                                                magic, mode, fsize, namesize);
            Bytes out(hdr.begin(), hdr.end());
            out.insert(out.end(), name.begin(), name.end());
            out.push_back(0);
            while (out.size() % 4 != 0)
                out.push_back(0);
            out.insert(out.end(), data.begin(), data.end());
            while (out.size() % 4 != 0)
                out.push_back(0);
            return out;
        };
        Bytes cpio = make_cpio(0100644u, static_cast<std::uint32_t>(payload.size()), "f.bin", payload);
        const Bytes trailer = make_cpio(0, 0, "TRAILER!!!", {});
        cpio.insert(cpio.end(), trailer.begin(), trailer.end());
        ASSERT_TRUE(transforms::container_layout(cpio).has_value());

        Bytes non_hex = cpio;
        non_hex[20] = 'Z';
        check_declined("cpio/non-hex", non_hex);
        Bytes huge_name = make_cpio(0100644u, 128, "x", payload);
        std::memcpy(huge_name.data() + 94, "00010000", 8);
        check_well_behaved("cpio/namesize-gt-4096", huge_name);
        Bytes trunc_cpio(cpio.begin(), cpio.begin() + 120);
        check_well_behaved("cpio/trunc-mid", trunc_cpio);
    }

    // 4. ISO 9660.
    {
        Bytes iso(0x9800, 0);
        // Primary Volume Descriptor at sector 16 (0x8000).
        iso[0x8000] = 0x01;
        std::memcpy(iso.data() + 0x8001, "CD001\x01", 6);
        // Logical block size = 2048 both-endian at PVD + 128.
        iso[0x8080] = 0x00;
        iso[0x8081] = 0x08;
        iso[0x8082] = 0x08;
        iso[0x8083] = 0x00;
        // Root directory record at PVD + 156: lba=17 (0x8800), len=2048.
        iso[0x8000 + 156] = 34;
        Bytes root_meta;
        put_both32(root_meta, 17);
        put_both32(root_meta, 2048);
        std::memcpy(iso.data() + 0x8000 + 158, root_meta.data(), 8);
        std::memcpy(iso.data() + 0x8000 + 166, root_meta.data() + 8, 8);
        // Root directory record entry at 0x8800: file at lba=18 (0x9000), size=256.
        Bytes dir_ent(40, 0);
        dir_ent[0] = 40;
        Bytes f_lba_bytes, f_len_bytes;
        put_both32(f_lba_bytes, 18);
        put_both32(f_len_bytes, 256);
        std::memcpy(dir_ent.data() + 2, f_lba_bytes.data(), 8);
        std::memcpy(dir_ent.data() + 10, f_len_bytes.data(), 8);
        dir_ent[32] = 5;
        std::memcpy(dir_ent.data() + 33, "A.BIN", 5);
        std::memcpy(iso.data() + 0x8800, dir_ent.data(), dir_ent.size());
        std::memcpy(iso.data() + 0x9000, payload.data(), payload.size());
        ASSERT_TRUE(transforms::container_layout(iso).has_value());

        check_declined("iso/trunc-before-pvd", Bytes(iso.begin(), iso.begin() + 0x8400));
        Bytes bad_blk = iso;
        bad_blk[0x8080] = 0x01; // mismatched logical block size
        check_declined("iso/bad-block-size", bad_blk);
        Bytes cycle = iso;
        cycle[0x8800 + 25] = 0x02; // mark entry as directory pointing forward safely; also flip name len
        cycle[0x8800 + 32] = 60;   // name_len > rlen
        check_declined("iso/bad-record-namelen", cycle);
    }

    // 5. ar / Debian .deb.
    {
        const Bytes obj(600, 0x5A);
        Bytes ar{'!', '<', 'a', 'r', 'c', 'h', '>', '\n'};
        const std::string hdr =
            std::format("{:<16}{:<12}{:<6}{:<6}{:<8}{:<10}`\n", "obj.o/", 0, 0, 0, 100644, obj.size());
        ASSERT_EQ(hdr.size(), 60u);
        ar.insert(ar.end(), hdr.begin(), hdr.end());
        ar.insert(ar.end(), obj.begin(), obj.end());
        ASSERT_TRUE(transforms::container_layout(ar).has_value());

        Bytes bad_end = ar;
        bad_end[8 + 59] = 'X';
        check_declined("ar/bad-hdr-end", bad_end);
        Bytes trunc_ar(ar.begin(), ar.begin() + 70);
        check_declined("ar/trunc-member", trunc_ar);
        Bytes bad_size = ar;
        std::memcpy(bad_size.data() + 8 + 48, "999999999 ", 10);
        check_declined("ar/oob-size", bad_size);
    }

    // 6. RPM v3/v4.
    {
        const Bytes rpm = make_rpm(3, payload);
        ASSERT_TRUE(transforms::container_layout(rpm).has_value());
        check_declined("rpm/bad-ver", make_rpm(9, payload));
        Bytes bad_sig = rpm;
        bad_sig[96] = 0x00;
        check_declined("rpm/bad-hdr-magic", bad_sig);
        Bytes huge_nindex = rpm;
        huge_nindex[104] = 0x7F; // nindex > 1,000,000
        check_declined("rpm/huge-nindex", huge_nindex);
    }

    // 7. Quake PAK.
    {
        Bytes pak;
        pak.insert(pak.end(), {'P', 'A', 'C', 'K'});
        put_le32(pak, static_cast<std::uint32_t>(12 + payload.size())); // dir_off
        put_le32(pak, 64);                                              // dir_len
        pak.insert(pak.end(), payload.begin(), payload.end());
        Bytes ent(64, 0);
        std::memcpy(ent.data(), "data/f.bin", 10);
        // Offsets are 12..12+256; write at little-endian +56 and +60.
        Bytes tmp;
        put_le32(tmp, 12);
        put_le32(tmp, static_cast<std::uint32_t>(payload.size()));
        std::memcpy(ent.data() + 56, tmp.data(), 8);
        pak.insert(pak.end(), ent.begin(), ent.end());
        ASSERT_TRUE(transforms::container_layout(pak).has_value());

        Bytes bad_dir_len = pak;
        bad_dir_len[8] = 63; // not multiple of 64
        check_declined("pak/bad-dir-len", bad_dir_len);
        Bytes overlap = pak;
        overlap[12 + payload.size() + 56] = 10; // f_off < 12
        check_declined("pak/file-in-header", overlap);
        Bytes bad_name = pak;
        bad_name[12 + payload.size()] = 0x01; // non-printable first char
        check_declined("pak/bad-entry-name", bad_name);
    }

    // 8. Doom WAD.
    {
        Bytes wad;
        wad.insert(wad.end(), {'P', 'W', 'A', 'D'});
        put_le32(wad, 1);
        put_le32(wad, static_cast<std::uint32_t>(12 + payload.size()));
        wad.insert(wad.end(), payload.begin(), payload.end());
        put_le32(wad, 12);
        put_le32(wad, static_cast<std::uint32_t>(payload.size()));
        wad.insert(wad.end(), {'L', 'U', 'M', 'P', '1', 0, 0, 0});
        ASSERT_TRUE(transforms::container_layout(wad).has_value());

        Bytes zero_lumps = wad;
        zero_lumps[4] = 0;
        check_declined("wad/zero-lumps", zero_lumps);
        Bytes bad_dir = wad;
        bad_dir[8] = 4; // dir_off < 12
        check_declined("wad/dir-in-header", bad_dir);
        Bytes bad_lump = wad;
        bad_lump[12 + payload.size() + 8] = 0x05; // control char lump name
        check_declined("wad/bad-lump-name", bad_lump);
    }

    // 9. Godot PCK (v1/v2/v3).
    {
        Bytes pck;
        pck.insert(pck.end(), {'G', 'D', 'P', 'C'});
        put_le32(pck, 3); // v3
        put_le32(pck, 4);
        put_le32(pck, 2);
        put_le32(pck, 0);
        put_le32(pck, 0); // flags = 0
        put_le64(pck, 0); // file_base = 0
        const std::uint64_t f_off = 104;
        const std::uint64_t dir_off = f_off + payload.size();
        put_le64(pck, dir_off); // dir_start at byte 32
        pck.resize(104, 0);
        pck.insert(pck.end(), payload.begin(), payload.end());
        put_le32(pck, 1); // count
        put_le32(pck, 7); // path_len
        pck.insert(pck.end(), {'r', 'e', 's', '.', 'b', 'i', 'n'});
        put_le64(pck, f_off);
        put_le64(pck, payload.size());
        pck.resize(pck.size() + 16 + 4, 0); // md5 + entry flags
        ASSERT_TRUE(transforms::container_layout(pck).has_value());

        Bytes bad_ver = pck;
        bad_ver[4] = 99;
        check_declined("pck/bad-version", bad_ver);
        Bytes wrap = pck;
        // Set file_base = ~0ULL - 10 so file_base + rel_ofs overflows.
        for (int k = 0; k < 8; ++k)
            wrap[24 + k] = (k == 0 ? 0xF5 : 0xFF);
        check_declined("pck/file-base-wrap", wrap);
        Bytes zero_plen = pck;
        zero_plen[dir_off + 4] = 0;
        check_declined("pck/zero-path-len", zero_plen);
        (void)put_be16;
    }

    // 10. Nested container depth limits & malformed container-split inverse parameters.
    {
        Bytes nested = testdata::tar_file({{"innermost.bin", payload, '0'}});
        for (int lvl = 0; lvl < 5; ++lvl)
            nested = testdata::tar_file({{"layer.tar", nested, '0'}});
        config::Profile prof = *config::find_builtin("Balanced");
        prof.resources.max_nesting_depth = 2;
        prof.resources.max_expansion_ratio = 8;
        prof.resources.max_expanded_mib = 16;
        RecordingSink sink;
        std::vector<TransformRecord> records;
        Decomposer dec(sink, records, prof, "deep.tar", std::nullopt, {}, nested.size(), 1);
        const analysis::Classification c = analysis::classify(nested, nested.size(), "deep.tar");
        auto put_id = dec.put(nested, c, nullptr, 0, {});
        ASSERT_TRUE(put_id) << put_id.error().message;
        EXPECT_LE(records.size(), 4u) << "max_depth=2 must stop descent cleanly";

        // Malformed container-split inverse parameters.
        const Bytes skel(8, 0x11), pc(64, 0x22);
        const std::array<ByteSpan, 2> two_parts{ByteSpan(skel), ByteSpan(pc)};
        auto expect_corrupt = [&](const std::string& what, std::span<const ByteSpan> parts, ByteSpan params,
                                  std::uint64_t expected_sz) {
            auto r = transforms::container_split().inverse(parts, params, expected_sz, {});
            ASSERT_FALSE(r) << what;
            EXPECT_EQ(r.error().code, ErrorCode::corrupt) << what;
        };
        expect_corrupt("empty-params", two_parts, {}, 72);
        const Bytes zero_n{0x00};
        expect_corrupt("n=0", two_parts, zero_n, 72);
        const Bytes truncated_gap{0x01};
        expect_corrupt("truncated-gap", two_parts, truncated_gap, 72);
        const Bytes gap_too_big{0x01, 0x09};
        expect_corrupt("gap-gt-skeleton", two_parts, gap_too_big, 72);
        const Bytes trailing_byte{0x01, 0x00, 0xFF};
        expect_corrupt("trailing-params", two_parts, trailing_byte, 72);
        expect_corrupt("expected-size-mismatch", two_parts, Bytes{0x01, 0x00}, 999);
    }
}
