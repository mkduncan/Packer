// Conformance regression and negative tests for Archive Format v1.0/1.1
// (Appendix 1 Group E) and Block Codecs & Filters (Appendix 2 Group E).
#include "archive/codec.hpp"
#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "archive/pipeline.hpp"
#include "archive/reader.hpp"
#include "archive/writer.hpp"
#include "codecs/codecs.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "core/serialize.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <lzma.h>
#include <random>
#include <string>
#include <vector>
#include <zstd.h>

using namespace packer;
using namespace packer::archive;
using namespace packer::engine;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

std::array<std::uint8_t, 16> test_uuid(std::uint8_t tag = 1) {
    std::array<std::uint8_t, 16> u{};
    for (std::size_t i = 0; i < 16; ++i)
        u[i] = static_cast<std::uint8_t>(0x30 + tag + i);
    return u;
}

Bytes sample_bytes(std::size_t n, std::uint32_t seed) {
    Bytes b(n);
    std::mt19937 g(seed);
    for (auto& c : b)
        c = static_cast<std::uint8_t>(g());
    return b;
}

void write_file(const stdfs::path& p, ByteSpan data) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

Bytes read_file_bytes(const stdfs::path& p) {
    Bytes b;
    EXPECT_TRUE(fs::read_whole_file(p, b, 64u << 20));
    return b;
}

Index minimal_valid_index() {
    Index x;
    x.writer = "packer-conformance-test";
    x.required_methods = {{method_id::store, 1}};
    BlockDesc b;
    b.offset = kHeaderSize;
    b.stored_size = 16;
    b.raw_size = 16;
    b.decode_memory = 16;
    b.payload_checksum = 1;
    b.stages = {{{method_id::store, 1}, {0x00}, 16}};
    x.blocks = {b};
    x.chunks = {{0, 0, 16, Blake3::hash(Bytes(16, 'a'))}};
    StreamDesc s;
    s.size = 16;
    s.chunks = {{0, 1}};
    x.streams = {s};
    Entry e;
    e.name = "a.bin";
    e.size = 16;
    e.stream = 0;
    e.digest = x.chunks[0].digest;
    x.entries = {e};
    return x;
}

} // namespace

// ============================================================================
// Appendix 1 Group E — Format, Header, Index, Reader, Writer, Crypto
// ============================================================================

TEST(ConformanceFormat, EmptyFilesCompactIndexRoundTripAcrossProfiles) {
    TempDir t;
    for (const int count : {1, 3, 200}) {
        const stdfs::path in = t.path() / ("in-" + std::to_string(count));
        stdfs::create_directories(in);
        for (int i = 0; i < count; ++i)
            write_file(in / ("e" + std::to_string(i) + ".empty"), {});
        const stdfs::path arch = t.path() / ("empty-" + std::to_string(count) + ".pkra");
        CreateOptions co;
        co.inputs = {in};
        co.output = arch;
        co.profile = *config::find_builtin("Balanced");
        co.deterministic = true;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << "count=" << count << ": " << cr.error().message;
        EXPECT_EQ(cr->files, static_cast<std::uint64_t>(count));

        VerifyOptions vo;
        auto vr = verify_archive(arch, vo, pr);
        ASSERT_TRUE(vr) << vr.error().message;
        EXPECT_TRUE(vr->ok());
    }

    // Single empty file across all 7 built-in profiles.
    const stdfs::path one = t.path() / "one-empty";
    write_file(one / "zero.dat", {});
    for (const auto& p : config::builtin_profiles()) {
        const stdfs::path arch = t.path() / ("prof-" + p.name + ".pkra");
        CreateOptions co;
        co.inputs = {one};
        co.output = arch;
        co.profile = p;
        co.deterministic = true;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << p.name << ": " << cr.error().message;
        ExtractOptions eo;
        eo.archive = arch;
        eo.destination = t.path() / ("out-" + p.name);
        auto er = extract_archive(eo, pr);
        ASSERT_TRUE(er && er->ok()) << p.name;
    }
}

TEST(ConformanceFormat, RepeatedChunkRangesWithDependentBlockValidateQuickly) {
    // Regression for P2-02: a block depending directly on a stored stream with
    // R repeated ranges over C chunks (R * C = 2.5e9 chunk references) must
    // validate in O((B + C + R) log C) rather than O(R * C).
    Index x;
    x.required_methods = {{method_id::store, 1}};
    constexpr std::size_t kChunks = 50000;
    constexpr std::size_t kRepeats = 50000;
    BlockDesc b0;
    b0.offset = kHeaderSize;
    b0.stored_size = kChunks;
    b0.raw_size = kChunks;
    b0.decode_memory = kChunks;
    b0.stages = {{{method_id::store, 1}, {0x00}, kChunks}};
    BlockDesc b1 = b0;
    b1.offset = kHeaderSize + kBlockHeaderSize + kChunks;
    b1.stored_size = 16;
    b1.raw_size = 16;
    b1.decode_memory = 16;
    b1.stages = {{{method_id::store, 1}, {0x00}, 16}};
    b1.dependencies = {1}; // depends on the repeated-range stream directly!
    x.blocks = {b0, b1};
    x.chunks.reserve(kChunks + 1);
    for (std::size_t i = 0; i < kChunks; ++i)
        x.chunks.push_back({0, i, 1, {}});
    x.chunks.push_back({1, 0, 16, {}});

    StreamDesc base_stream;
    base_stream.size = 16;
    base_stream.chunks = {{0, 16}};
    StreamDesc repeated;
    repeated.size = kChunks * kRepeats;
    repeated.chunks.reserve(kRepeats);
    for (std::size_t r = 0; r < kRepeats; ++r)
        repeated.chunks.push_back({0, kChunks});
    StreamDesc dep_stream;
    dep_stream.size = 16;
    dep_stream.chunks = {{kChunks, 1}};
    x.streams = {base_stream, repeated, dep_stream};
    Entry e;
    e.name = "big.bin";
    e.size = repeated.size;
    e.stream = 1;
    x.entries = {e};

    const auto t0 = std::chrono::steady_clock::now();
    const std::uint64_t data_end = b1.offset + kBlockHeaderSize + b1.stored_size;
    const Status st = validate_index(x, kHeaderSize, data_end);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0);
    EXPECT_TRUE(st) << st.error().message;
    // Stored streams count each range once, entry stream 1 adds it once, and
    // block 1's dependency on stream 1 adds it once more.
    EXPECT_EQ(chunk_references(x), 3ull * kChunks * kRepeats + 16ull + 1ull);
    EXPECT_LT(elapsed.count(), 1000) << "elapsed_ms=" << elapsed.count();

    // Also verify dependency-chain depth > 16 is still rejected accurately.
    Index deep;
    deep.required_methods = {{method_id::store, 1}};
    std::uint64_t off = kHeaderSize;
    for (std::size_t i = 0; i <= limits::max_dependency_depth + 1; ++i) {
        BlockDesc b;
        b.offset = off;
        b.stored_size = 1;
        b.raw_size = 1;
        b.decode_memory = 1;
        b.stages = {{{method_id::store, 1}, {0x00}, 1}};
        if (i > 0)
            b.dependencies = {i - 1};
        deep.blocks.push_back(b);
        deep.chunks.push_back({i, 0, 1, {}});
        StreamDesc s;
        s.size = 1;
        s.chunks = {{i, 1}};
        deep.streams.push_back(s);
        off += kBlockHeaderSize + 1;
    }
    const Status deep_st = validate_index(deep, kHeaderSize, off);
    ASSERT_FALSE(deep_st);
    EXPECT_EQ(deep_st.error().code, ErrorCode::corrupt);
    EXPECT_NE(deep_st.error().message.find("dependency chain too deep"), std::string::npos)
        << deep_st.error().message;
}

TEST(ConformanceFormat, UnknownMandatoryMetadataReturnsUnsupportedWithoutSecondaryFallback) {
    // Build a valid archive, then rewrite the primary index body to include an
    // unknown mandatory metadata record (type = 0x80, LSB = 0 => mandatory).
    TempDir t;
    const stdfs::path p = t.path() / "mand-meta.pkra";
    WriterOptions wo;
    wo.uuid = test_uuid(2);
    wo.deterministic = true;
    wo.redundant_index = true;
    auto w = ArchiveWriter::create(p, wo);
    ASSERT_TRUE(w);
    const Bytes payload = sample_bytes(64, 7);
    const StageSpec store_stage{&codecs::store(), {}};
    auto eb = encode_block(payload, std::span(&store_stage, 1), {});
    ASSERT_TRUE(eb);
    auto blk = w->add_block(*eb);
    ASSERT_TRUE(blk);
    w->index().chunks.push_back({*blk, 0, payload.size(), Blake3::hash(payload)});
    StreamDesc sd;
    sd.size = payload.size();
    sd.chunks = {{0, 1}};
    w->index().streams.push_back(sd);
    Entry e;
    e.name = "a.bin";
    e.size = payload.size();
    e.stream = 0;
    e.digest = Blake3::hash(payload);
    w->index().entries.push_back(e);
    ASSERT_TRUE(w->finish());

    Bytes file = read_file_bytes(p);
    auto hdr = decode_header(ByteSpan(file).first(kHeaderSize));
    auto tr = decode_trailer(ByteSpan(file).last(kTrailerSize));
    ASSERT_TRUE(hdr && tr);
    ASSERT_NE(tr->secondary_index_offset, 0u);

    // Replace primary index with one holding an unknown mandatory metadata record (number = 60, mandatory).
    const std::uint64_t seed = uuid_seed(hdr->uuid);
    Index mutated = minimal_valid_index();
    mutated.blocks = {BlockDesc{kHeaderSize,
                                payload.size(),
                                payload.size(),
                                payload.size(),
                                xxh3_64(eb->payload, seed),
                                {{{method_id::store, 1}, {0x00}, payload.size()}},
                                {}}};
    mutated.chunks = {{0, 0, payload.size(), Blake3::hash(payload)}};
    mutated.streams[0].size = payload.size();
    mutated.entries[0].size = payload.size();
    mutated.entries[0].digest = Blake3::hash(payload);
    // Encode as unknown optional record (tag = (60 << 1) | 1 = 0x79), then clear LSB in
    // primary only so the secondary copy remains a valid index of identical size.
    mutated.entries[0].meta.unknown_optional.push_back({(60u << 1) | 1u, {0xAA, 0xBB}});
    const Bytes valid_sec_body = encode_index_body(mutated);
    ASSERT_TRUE(decode_index_body(valid_sec_body));
    Bytes body = valid_sec_body;
    ASSERT_GE(body.size(), 4u);
    ASSERT_EQ(body[body.size() - 4], 0x79u);
    ASSERT_EQ(body[body.size() - 3], 0x02u);
    ASSERT_EQ(body[body.size() - 2], 0xAAu);
    ASSERT_EQ(body[body.size() - 1], 0xBBu);
    body[body.size() - 4] = 0x78u; // clear optional bit => unknown mandatory metadata record 60

    // Verify decode_index_body directly returns unsupported.
    auto direct = decode_index_body(body);
    ASSERT_FALSE(direct);
    EXPECT_EQ(direct.error().code, ErrorCode::unsupported);

    auto wrap_uncompressed = [&](const Bytes& b) {
        IndexHeader ih;
        ih.raw_size = b.size();
        ih.stored_size = b.size();
        ih.compression = 0;
        ih.raw_checksum = xxh3_64(b, seed);
        Bytes r = encode_index_header(ih, seed);
        r.insert(r.end(), b.begin(), b.end());
        return r;
    };
    const Bytes prim_rec = wrap_uncompressed(body);
    const Bytes sec_rec = wrap_uncompressed(valid_sec_body);
    ASSERT_EQ(prim_rec.size(), sec_rec.size());

    // Splice primary record (unsupported) and valid secondary record of identical size.
    Bytes patched(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(tr->primary_index_offset));
    const std::uint64_t new_prim = patched.size();
    patched.insert(patched.end(), prim_rec.begin(), prim_rec.end());
    const std::uint64_t new_sec = patched.size();
    patched.insert(patched.end(), sec_rec.begin(), sec_rec.end());
    Trailer new_tr = *tr;
    new_tr.primary_index_offset = new_prim;
    new_tr.secondary_index_offset = new_sec;
    new_tr.index_record_size = prim_rec.size();
    new_tr.archive_size = patched.size() + kTrailerSize;
    const Bytes tr_bytes = encode_trailer(new_tr);
    patched.insert(patched.end(), tr_bytes.begin(), tr_bytes.end());
    const stdfs::path p2 = t.path() / "mand-meta-patched.pkra";
    write_file(p2, patched);

    // Reader must return unsupported from primary rather than falling back to valid secondary.
    auto open_res = ArchiveReader::open(p2);
    ASSERT_FALSE(open_res);
    EXPECT_EQ(open_res.error().code, ErrorCode::unsupported);
}

TEST(ConformanceFormat, CorruptChunkDigestOnDictionaryStreamFailsVerification) {
    TempDir t;
    const stdfs::path p = t.path() / "bad-dict-digest.pkra";
    WriterOptions wo;
    wo.uuid = test_uuid(3);
    wo.deterministic = true;
    wo.redundant_index = false;
    auto w = ArchiveWriter::create(p, wo);
    ASSERT_TRUE(w);

    const Bytes dict = sample_bytes(1024, 11);
    const Bytes data = sample_bytes(2048, 22);
    const StageSpec store_stage{&codecs::store(), {}};
    auto eb0 = encode_block(dict, std::span(&store_stage, 1), {});
    ASSERT_TRUE(eb0);
    auto b0 = w->add_block(*eb0);
    ASSERT_TRUE(b0);
    Digest256 wrong_digest = Blake3::hash(dict);
    wrong_digest[0] ^= 0xFF; // corrupt ChunkDesc::digest of dictionary stream!
    w->index().chunks.push_back({*b0, 0, dict.size(), wrong_digest});
    StreamDesc s0;
    s0.size = dict.size();
    s0.chunks = {{0, 1}};
    w->index().streams.push_back(s0);

    const auto* zstd_entry = Registry::instance().find("zstd");
    ASSERT_TRUE(zstd_entry && zstd_entry->block);
    const StageSpec zstd_stage{zstd_entry->block, default_params(zstd_entry->info)};
    ByteSpan dep_span(dict);
    BlockContext bctx;
    bctx.dependencies = std::span(&dep_span, 1);
    auto eb1 = encode_block(data, std::span(&zstd_stage, 1), bctx);
    ASSERT_TRUE(eb1);
    auto b1 = w->add_block(*eb1, {0});
    ASSERT_TRUE(b1);
    w->index().chunks.push_back({*b1, 0, data.size(), Blake3::hash(data)});
    StreamDesc s1;
    s1.size = data.size();
    s1.chunks = {{1, 1}};
    w->index().streams.push_back(s1);
    Entry e;
    e.name = "payload.bin";
    e.size = data.size();
    e.stream = 1;
    e.digest = Blake3::hash(data);
    w->index().entries.push_back(e);
    ASSERT_TRUE(w->finish());

    auto reader = ArchiveReader::open(p);
    ASSERT_TRUE(reader) << reader.error().message;
    Status rs = reader->read_stream(1, [](ByteSpan) -> Status { return {}; });
    ASSERT_FALSE(rs);
    EXPECT_EQ(rs.error().code, ErrorCode::verification_failed);
}

TEST(ConformanceFormat, InvalidPipelineShapesRejectedOnDecodeAndMemoryQuery) {
    const Bytes raw = sample_bytes(128, 99);
    const std::vector<std::vector<Stage>> bad_pipelines = {
        // Two codecs: [zstd, zstd]
        {{{method_id::zstd, 1}, {0x00}, raw.size()}, {{method_id::zstd, 1}, {0x00}, raw.size()}},
        // Filter only (no codec): [delta]
        {{{method_id::delta, 1}, {0x00}, raw.size()}},
        // Codec before filter: [store, delta]
        {{{method_id::store, 1}, {0x00}, raw.size()}, {{method_id::delta, 1}, {0x00}, raw.size()}},
        // Empty pipeline: []
        {},
    };
    for (const auto& stages : bad_pipelines) {
        BlockDesc bd;
        bd.raw_size = raw.size();
        bd.stages = stages;
        auto mem = block_decode_memory(bd);
        ASSERT_FALSE(mem);
        EXPECT_EQ(mem.error().code, ErrorCode::corrupt);

        Bytes out(raw.size());
        const Status dec = decode_block(raw, bd, out, {});
        ASSERT_FALSE(dec);
        EXPECT_EQ(dec.error().code, ErrorCode::corrupt);
    }
}

TEST(ConformanceFormat, HeaderReservedAndFormatMajorValidation) {
    Header h;
    h.uuid = test_uuid(4);
    const Bytes good = encode_header(h);
    ASSERT_TRUE(decode_header(good));

    auto recompute = [](Bytes hdr) {
        const std::uint64_t c = xxh3_64(ByteSpan(hdr).first(kHeaderSize - 8), 0);
        for (int i = 0; i < 8; ++i)
            hdr[kHeaderSize - 8 + i] = static_cast<std::uint8_t>(c >> (8 * i));
        return hdr;
    };

    // Non-zero reserved byte (offset 52..55 in 64-byte header).
    Bytes bad_res = good;
    bad_res[52] = 1;
    auto r1 = decode_header(recompute(bad_res));
    ASSERT_FALSE(r1);
    EXPECT_EQ(r1.error().code, ErrorCode::corrupt);

    // format_major == 0 -> corrupt.
    Bytes maj0 = good;
    maj0[8] = 0;
    maj0[9] = 0;
    auto r2 = decode_header(recompute(maj0));
    ASSERT_FALSE(r2);
    EXPECT_EQ(r2.error().code, ErrorCode::corrupt);

    // format_major == 2 -> unsupported.
    Bytes maj2 = good;
    maj2[8] = 2;
    maj2[9] = 0;
    auto r3 = decode_header(recompute(maj2));
    ASSERT_FALSE(r3);
    EXPECT_EQ(r3.error().code, ErrorCode::unsupported);

    // min_reader_minor (offset 34..35) above this reader's version -> unsupported.
    Bytes mr = good;
    mr[34] = kFormatMinor + 1;
    auto r4 = decode_header(recompute(mr));
    ASSERT_FALSE(r4);
    EXPECT_EQ(r4.error().code, ErrorCode::unsupported);

    // Unknown mandatory feature bit 4 -> unsupported.
    Bytes mf = good;
    mf[16] |= (1u << 4);
    auto r5 = decode_header(recompute(mf));
    ASSERT_FALSE(r5);
    EXPECT_EQ(r5.error().code, ErrorCode::unsupported);

    // Unknown optional feature bit 10 -> accepted!
    Bytes of = good;
    of[25] |= (1u << 2); // bit 10 in optional_features u64 at offset 24
    EXPECT_TRUE(decode_header(recompute(of)));
}

TEST(ConformanceFormat, TrailingZstdFrameInIndexRecordAndIndexHeaderReservedRejected) {
    Index idx = minimal_valid_index();
    for (int i = 0; i < 16; ++i) {
        Entry e = idx.entries[0];
        e.name = "repeated_entry_name_for_zstd_compression_" + std::to_string(i) + ".bin";
        idx.entries.push_back(std::move(e));
    }
    const std::uint64_t seed = 42;
    auto rec_r = encode_index_record(idx, seed);
    ASSERT_TRUE(rec_r);
    Bytes rec = *rec_r;
    ASSERT_GE(rec.size(), kIndexHeaderSize);
    auto hdr = decode_index_header(ByteSpan(rec).first(kIndexHeaderSize), seed);
    ASSERT_TRUE(hdr);
    ASSERT_EQ(hdr->compression, 1u); // compressed with zstd

    // 1. Non-zero reserved bytes (offsets 28..31) with recomputed header checksum -> corrupt.
    {
        Bytes bad = rec;
        bad[28] = 0x55;
        const std::uint64_t hc = xxh3_64(ByteSpan(bad).first(40), seed);
        for (int i = 0; i < 8; ++i)
            bad[40 + i] = static_cast<std::uint8_t>(hc >> (8 * i));
        auto dec = decode_index_record(bad, seed, 1u << 20);
        ASSERT_FALSE(dec);
        EXPECT_EQ(dec.error().code, ErrorCode::corrupt);
    }

    // 2. Append a valid 8-byte Zstd skippable frame after the compressed index payload.
    {
        Bytes bad = rec;
        const std::uint8_t skippable[8] = {0x50, 0x2A, 0x4D, 0x18, 0, 0, 0, 0};
        bad.insert(bad.end(), skippable, skippable + 8);
        const std::uint64_t stored_sz = bad.size() - kIndexHeaderSize;
        for (int i = 0; i < 8; ++i)
            bad[16 + i] = static_cast<std::uint8_t>(stored_sz >> (8 * i));
        const std::uint64_t hc = xxh3_64(ByteSpan(bad).first(40), seed);
        for (int i = 0; i < 8; ++i)
            bad[40 + i] = static_cast<std::uint8_t>(hc >> (8 * i));
        auto dec = decode_index_record(bad, seed, 1u << 20);
        ASSERT_FALSE(dec);
        EXPECT_EQ(dec.error().code, ErrorCode::corrupt);
    }
}

TEST(ConformanceFormat, HugeCountClaimAndMalformedUtf8Rejected) {
    // 1. Huge entry count on a tiny truncated buffer fails immediately without OOM.
    {
        Writer w;
        w.u8(1); // index body format
        w.varint(0);
        w.varint(0);
        w.str("");
        w.varint(5u << 1); // s_entries mandatory section
        Writer sec;
        sec.varint(0x0FFFFFFFull); // 268M entries claimed, 0 bytes remaining
        w.bytes(sec.data());
        auto res = decode_index_body(w.data());
        ASSERT_FALSE(res);
        EXPECT_TRUE(res.error().code == ErrorCode::corrupt || res.error().code == ErrorCode::limit_exceeded);
    }

    // 2. Invalid UTF-8 bytes (0xFF 0xFE) with NameEncoding::utf8 rejected by validate_index.
    {
        Index x = minimal_valid_index();
        x.entries[0].name_encoding = NameEncoding::utf8;
        x.entries[0].name = std::string("\xFF\xFE", 2);
        const Status st = validate_index(x, kHeaderSize, kHeaderSize + kBlockHeaderSize + 16);
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
    }
}

TEST(ConformanceFormat, WriterEnforcesReaderLimitsBeforeCommit) {
    // Regression for P1-04: writer enforces every reader limit before commit with
    // exact ErrorCode::limit_exceeded, and any index finish() accepts MUST open cleanly.
    auto check_rejected = [](const char* label, const std::function<void(Index&)>& mutate) {
        SCOPED_TRACE(label);
        TempDir t;
        const stdfs::path p = t.path() / "overlimit.pkra";
        WriterOptions wo;
        wo.uuid = test_uuid(5);
        wo.deterministic = true;
        auto w = ArchiveWriter::create(p, wo);
        ASSERT_TRUE(w);
        mutate(w->index());
        const auto st = w->finish();
        ASSERT_FALSE(st) << label;
        EXPECT_EQ(st.error().code, ErrorCode::limit_exceeded) << label << ": " << st.error().message;
        EXPECT_FALSE(stdfs::exists(p)) << label;
    };

    // 1. Oversized entry name (> limits::max_name = 65536).
    check_rejected("entry_name", [](Index& x) {
        Entry e;
        e.name = std::string(limits::max_name + 1, 'a');
        e.type = EntryType::directory;
        x.entries.push_back(std::move(e));
    });

    // 2. Oversized symlink target (> limits::max_name).
    check_rejected("link_target", [](Index& x) {
        Entry e;
        e.name = "lnk";
        e.type = EntryType::symlink;
        e.link_target = std::string(limits::max_name + 1, 'b');
        x.entries.push_back(std::move(e));
    });

    // 3. Oversized writer string (> limits::max_writer_name = 256).
    check_rejected("writer_name", [](Index& x) { x.writer = std::string(limits::max_writer_name + 1, 'w'); });

    // 4. Excessive sparse range count (> limits::max_sparse_ranges).
    check_rejected("sparse_ranges", [](Index& x) {
        Entry e;
        e.name = "sparse.bin";
        e.type = EntryType::directory;
        e.meta.sparse_data_ranges.assign(limits::max_sparse_ranges + 1, {0, 1});
        x.entries.push_back(std::move(e));
    });

    // 5. Excessive metadata record count (> limits::max_meta_records).
    check_rejected("meta_records", [](Index& x) {
        Entry e;
        e.name = "xattrs.bin";
        e.type = EntryType::directory;
        for (std::size_t i = 0; i <= limits::max_meta_records; ++i)
            e.meta.xattrs.emplace_back("user.k" + std::to_string(i), Bytes{1});
        x.entries.push_back(std::move(e));
    });

    // 6. Oversized xattr value (> limits::max_meta_value).
    check_rejected("xattr_value", [](Index& x) {
        Entry e;
        e.name = "bigxattr.bin";
        e.type = EntryType::directory;
        e.meta.xattrs.emplace_back("user.big", Bytes(limits::max_meta_value + 1, 0x42));
        x.entries.push_back(std::move(e));
    });

    // 7. Finish-then-open invariant: a valid index at boundary sizes finishes and opens cleanly.
    {
        TempDir t;
        const stdfs::path p = t.path() / "valid-boundary.pkra";
        WriterOptions wo;
        wo.uuid = test_uuid(8);
        wo.deterministic = true;
        auto w = ArchiveWriter::create(p, wo);
        ASSERT_TRUE(w);
        Entry e;
        e.name = std::string(255, 'z');
        e.type = EntryType::directory;
        e.meta.xattrs.emplace_back("user.ok", Bytes{1, 2, 3});
        w->index().entries.push_back(std::move(e));
        ASSERT_TRUE(w->finish());
        auto r = ArchiveReader::open(p);
        ASSERT_TRUE(r) << r.error().message;
        ASSERT_EQ(r->index().entries.size(), 1u);
        EXPECT_EQ(r->index().entries[0].name.size(), 255u);
    }
}

TEST(ConformanceFormat, EncryptionRecordInvalidFieldsAndBoundaryRejections) {
    EncryptionRecord rec;
    auto keys = ArchiveKeys::create("pw", 1, 8192, test_uuid(6), rec);
    ASSERT_TRUE(keys);
    const std::uint64_t seed = uuid_seed(test_uuid(6));
    const Bytes enc = encode_encryption_record(rec, seed);
    ASSERT_EQ(enc.size(), kEncryptionRecordSize);

    // Bad magic
    Bytes bad_magic = enc;
    bad_magic[0] ^= 1;
    EXPECT_FALSE(decode_encryption_record(bad_magic, seed));

    // Unknown KDF id with valid checksum
    EncryptionRecord bad_rec = rec;
    bad_rec.kdf = 99;
    const Bytes bad_kdf = encode_encryption_record(bad_rec, seed);
    auto dk = decode_encryption_record(bad_kdf, seed);
    ASSERT_FALSE(dk);
    EXPECT_EQ(dk.error().code, ErrorCode::unsupported);

    // Truncated sealed payload rejected
    const Bytes sealed = keys->seal_block(0, sample_bytes(100, 3));
    ASSERT_GT(sealed.size(), 16u);
    auto open_trunc = keys->open_block(0, ByteSpan(sealed).first(sealed.size() - 1));
    EXPECT_FALSE(open_trunc);
}

// ============================================================================
// Appendix 2 Group E — Codecs & Block Filters
// ============================================================================

TEST(ConformanceCodecs, XorDeltaUsesDistanceParameterAcrossRange1To64) {
    const auto* e = Registry::instance().find("xor-delta");
    ASSERT_TRUE(e && e->block);
    ASSERT_EQ(e->info.params.size(), 1u);
    EXPECT_EQ(e->info.params[0].key, "distance");
    EXPECT_EQ(e->info.params[0].min, 1);
    EXPECT_EQ(e->info.params[0].max, 64);

    const Bytes data = sample_bytes(1024, 55);
    for (const std::int64_t dist : {1, 4, 8, 16, 64}) {
        const ParamValues pv{dist};
        EXPECT_TRUE(e->block->check_params(pv));
        auto enc = e->block->encode(data, pv, {});
        ASSERT_TRUE(enc) << "distance=" << dist;
        Bytes out(data.size());
        auto dec = e->block->decode(*enc, out, pv, {});
        ASSERT_TRUE(dec) << "distance=" << dist;
        EXPECT_EQ(out, data);
    }
    // Parameter range 1..64 is enforced on stored parameter decoding and block encode/decode.
    for (const std::int64_t bad : {std::int64_t{0}, std::int64_t{65}}) {
        const Bytes enc_bad = serialize_params(e->info, {bad});
        auto parsed = parse_params(e->info, enc_bad);
        EXPECT_FALSE(parsed) << "bad distance=" << bad;
        BlockDesc bd;
        bd.raw_size = data.size();
        bd.stages = {{{method_id::xor_delta, 1}, enc_bad, data.size()},
                     {{method_id::store, 1}, {0x00}, data.size()}};
        Bytes out(data.size());
        auto dec = decode_block(data, bd, out, {});
        ASSERT_FALSE(dec) << "bad distance=" << bad;
        EXPECT_EQ(dec.error().code, ErrorCode::corrupt);
    }
}

TEST(ConformanceCodecs, ForgedZeroDecodeMemoryBrotliLgwin30IsRecomputedAndRefused) {
    const auto* e = Registry::instance().find("brotli");
    ASSERT_TRUE(e && e->block);
    // Quality >= 3 enables Large Window lgwin=30 (~1 GiB).
    ParamValues brotli_params = default_params(e->info);
    brotli_params[*param_index(e->info, "quality")] = 3;
    brotli_params[*param_index(e->info, "lgwin")] = 30;
    const Bytes encoded_params = serialize_params(e->info, brotli_params);
    BlockDesc bd;
    bd.raw_size = 1024;
    bd.stages = {{{method_id::brotli, 1}, encoded_params, 1024}};
    auto computed = block_decode_memory(bd);
    ASSERT_TRUE(computed) << computed.error().message;
    EXPECT_GE(*computed, 1ull << 30);

    // Put a forged decode_memory = 0 block in an archive and ensure a 64 MiB limit refuses it.
    TempDir t;
    const stdfs::path p = t.path() / "forged-mem.pkra";
    WriterOptions wo;
    wo.uuid = test_uuid(7);
    wo.deterministic = true;
    auto w = ArchiveWriter::create(p, wo);
    ASSERT_TRUE(w);
    const Bytes payload = sample_bytes(1024, 77);
    const StageSpec st{e->block, brotli_params};
    auto eb = encode_block(payload, std::span(&st, 1), {});
    ASSERT_TRUE(eb) << eb.error().message;
    eb->decode_memory = 0; // forge zero!
    auto bid = w->add_block(*eb);
    ASSERT_TRUE(bid);
    w->index().chunks.push_back({*bid, 0, payload.size(), Blake3::hash(payload)});
    StreamDesc sd;
    sd.size = payload.size();
    sd.chunks = {{0, 1}};
    w->index().streams.push_back(sd);
    Entry ent;
    ent.name = "b.bin";
    ent.size = payload.size();
    ent.stream = 0;
    ent.digest = Blake3::hash(payload);
    w->index().entries.push_back(ent);
    ASSERT_TRUE(w->finish());

    ReadLimits lim;
    lim.max_block_memory = 64ull << 20;
    auto reader = ArchiveReader::open(p, lim);
    ASSERT_TRUE(reader) << reader.error().message;
    Status rs = reader->read_stream(0, [](ByteSpan) -> Status { return {}; });
    ASSERT_FALSE(rs);
    EXPECT_EQ(rs.error().code, ErrorCode::limit_exceeded);
}

TEST(ConformanceCodecs, ZstdStrictFrameRejections) {
    const auto* e = Registry::instance().find("zstd");
    ASSERT_TRUE(e && e->block);
    const Bytes raw = sample_bytes(512, 19);
    const ParamValues def = default_params(e->info);
    Bytes out(raw.size());

    // 1. Frame with content checksum enabled -> rejected as corrupt.
    {
        ZSTD_CCtx* cc = ZSTD_createCCtx();
        ASSERT_NE(cc, nullptr);
        ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 1);
        Bytes buf(ZSTD_compressBound(raw.size()));
        const std::size_t n = ZSTD_compress2(cc, buf.data(), buf.size(), raw.data(), raw.size());
        ZSTD_freeCCtx(cc);
        ASSERT_FALSE(ZSTD_isError(n));
        buf.resize(n);
        const Status st = e->block->decode(buf, out, def, {});
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
    }

    // 2. Skippable frame prepended to valid frame -> rejected as corrupt.
    {
        auto valid = e->block->encode(raw, def, {});
        ASSERT_TRUE(valid);
        Bytes with_skip{0x50, 0x2A, 0x4D, 0x18, 0, 0, 0, 0};
        with_skip.insert(with_skip.end(), valid->begin(), valid->end());
        const Status st = e->block->decode(with_skip, out, def, {});
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
    }

    // 3. Streaming frame without content size (ZSTD_CONTENTSIZE_UNKNOWN) -> rejected as corrupt.
    {
        ZSTD_CCtx* cc = ZSTD_createCCtx();
        ASSERT_NE(cc, nullptr);
        Bytes buf(ZSTD_compressBound(raw.size()) + 128);
        ZSTD_outBuffer ob{buf.data(), buf.size(), 0};
        // Feed in two steps without setting pledged source size so the frame header omits FCS.
        ZSTD_inBuffer ib1{raw.data(), raw.size() / 2, 0};
        const std::size_t r1 = ZSTD_compressStream2(cc, &ob, &ib1, ZSTD_e_flush);
        ASSERT_FALSE(ZSTD_isError(r1));
        ZSTD_inBuffer ib2{raw.data() + raw.size() / 2, raw.size() - raw.size() / 2, 0};
        const std::size_t r2 = ZSTD_compressStream2(cc, &ob, &ib2, ZSTD_e_end);
        ZSTD_freeCCtx(cc);
        ASSERT_EQ(r2, 0u);
        buf.resize(ob.pos);
        ASSERT_EQ(ZSTD_getFrameContentSize(buf.data(), buf.size()), ZSTD_CONTENTSIZE_UNKNOWN);
        const Status st = e->block->decode(buf, out, def, {});
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
    }
}

TEST(ConformanceCodecs, BscMismatchedLzpHashRejectedBeforeDecode) {
    const auto* e = Registry::instance().find("bsc");
    ASSERT_TRUE(e && e->block);
    // Construct a synthetic 28-byte libbsc header claiming lzpHashSize=28 (1 GiB LZP table),
    // lzpMinLen=32, BWT + QLFC_STATIC, valid Adler-32 header checksum. No bsc_compress runs in
    // the fast tier; the decoder's header check must reject the mismatch BEFORE calling
    // bsc_decompress or allocating any LZP table.
    auto put_le32 = [](Bytes& dst, std::uint32_t v) {
        dst.push_back(static_cast<std::uint8_t>(v));
        dst.push_back(static_cast<std::uint8_t>(v >> 8));
        dst.push_back(static_cast<std::uint8_t>(v >> 16));
        dst.push_back(static_cast<std::uint8_t>(v >> 24));
    };
    auto adler32_bytes = [](ByteSpan s) -> std::uint32_t {
        std::uint32_t s1 = 1, s2 = 0;
        for (const std::uint8_t b : s) {
            s1 = (s1 + b) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
        return (s2 << 16) | s1;
    };
    constexpr std::uint32_t kDataSize = 16;
    constexpr std::uint32_t kBlockSize = 28; // LIBBSC_HEADER_SIZE
    constexpr std::uint32_t kMode = (28u << 16) | (32u << 8) | (1u << 5) | 1u;
    Bytes hdr;
    hdr.reserve(28);
    put_le32(hdr, kBlockSize);
    put_le32(hdr, kDataSize);
    put_le32(hdr, kMode);
    put_le32(hdr, 0); // BWT primary index
    put_le32(hdr, 1); // data Adler-32 (not verified by bsc_block_info)
    put_le32(hdr, 1); // body Adler-32 (not verified by bsc_block_info)
    put_le32(hdr, adler32_bytes(hdr));
    ASSERT_EQ(hdr.size(), 28u);

    Bytes out(kDataSize);
    for (const std::int64_t stored_lzp : {std::int64_t{0}, std::int64_t{16}}) {
        ParamValues p = default_params(e->info);
        p[2] = stored_lzp; // lzp_hash < header's 28
        const Status st = e->block->decode(hdr, out, p, {});
        ASSERT_FALSE(st) << "stored_lzp=" << stored_lzp;
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
        EXPECT_NE(st.error().message.find("lzp_hash"), std::string::npos) << st.error().message;
    }
}

TEST(ConformanceCodecs, ZpaqModelsAndStrictChecks) {
    const auto* e = Registry::instance().find("zpaq");
    ASSERT_TRUE(e && e->block);
    const Bytes raw = sample_bytes(512, 31);
    for (std::int64_t lvl = 1; lvl <= 5; ++lvl) {
        const ParamValues pv{lvl};
        auto enc = e->block->encode(raw, pv, {});
        ASSERT_TRUE(enc) << "zpaq level " << lvl << ": " << enc.error().message;
        Bytes out(raw.size());
        auto dec = e->block->decode(*enc, out, pv, {});
        ASSERT_TRUE(dec) << "zpaq level " << lvl << ": " << dec.error().message;
        EXPECT_EQ(out, raw);

        // Wrong level parameter with a distinct ZPAQL program must reject as corrupt.
        // Levels 1 and 2 share the same LZ77 decoder HCOMP/PCOMP program (differing only
        // in encoder search strategy), while {1/2}, 3, 4, and 5 have distinct programs.
        const std::int64_t other = (lvl <= 2) ? 3 : (lvl == 5 ? 4 : lvl + 1);
        const Status bad = e->block->decode(*enc, out, ParamValues{other}, {});
        ASSERT_FALSE(bad) << "lvl=" << lvl << " other=" << other;
        EXPECT_EQ(bad.error().code, ErrorCode::corrupt);
    }

    // Strict ZPAQ header/segment checks (Appendix 2 B3):
    // wrong ZPAQ block level byte, non-empty filename, and SHA-1 marker 253.
    auto enc1 = e->block->encode(raw, ParamValues{1}, {});
    ASSERT_TRUE(enc1);
    Bytes out(raw.size());
    ASSERT_GT(enc1->size(), 24u);

    // (a) Wrong ZPAQ level byte at offset 16 (expected 2 for level 1, patch to 1).
    {
        Bytes bad = *enc1;
        ASSERT_EQ(bad[16], 2u);
        bad[16] = 1u;
        const Status st = e->block->decode(bad, out, ParamValues{1}, {});
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
        EXPECT_NE(st.error().message.find("level"), std::string::npos) << st.error().message;
    }

    // (b) Non-empty segment filename rejected.
    {
        Bytes bad = *enc1;
        const std::size_t hsize = bad[18] | (std::size_t{bad[19]} << 8);
        const std::size_t seg_pos = 20 + hsize;
        ASSERT_LT(seg_pos + 1, bad.size());
        ASSERT_EQ(bad[seg_pos], 1u);
        ASSERT_EQ(bad[seg_pos + 1], 0u);
        bad.insert(bad.begin() + static_cast<std::ptrdiff_t>(seg_pos + 1), static_cast<std::uint8_t>('x'));
        const Status st = e->block->decode(bad, out, ParamValues{1}, {});
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
        EXPECT_NE(st.error().message.find("filename"), std::string::npos) << st.error().message;
    }

    // (c) Segment SHA-1 marker (253 / 0xFD) rejected.
    {
        Bytes bad = *enc1;
        ASSERT_GE(bad.size(), 2u);
        ASSERT_EQ(bad[bad.size() - 2], 0xFEu);
        ASSERT_EQ(bad[bad.size() - 1], 0xFFu);
        bad[bad.size() - 2] = 0xFDu;
        bad.insert(bad.end() - 1, 20, 0x00u);
        const Status st = e->block->decode(bad, out, ParamValues{1}, {});
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
        EXPECT_NE(st.error().message.find("SHA-1"), std::string::npos) << st.error().message;
    }
}

TEST(ConformanceCodecs, BrotliOversizedDependencySpanAndCheckParamsAndUnknownHexId) {
    // 1. Brotli dependency >= 2^30 refused on decode as corrupt (fake span without allocating 1 GiB).
    {
        const auto* e = Registry::instance().find("brotli");
        ASSERT_TRUE(e && e->block);
        const std::uint8_t dummy = 0;
        ByteSpan huge_dep(&dummy, std::size_t{1} << 30);
        BlockContext ctx;
        ctx.dependencies = std::span(&huge_dep, 1);
        Bytes out(16);
        const Status st = e->block->decode(ByteSpan(&dummy, 1), out, default_params(e->info), ctx);
        ASSERT_FALSE(st);
        EXPECT_EQ(st.error().code, ErrorCode::corrupt);
    }

    // 2. Invalid stored parameter rejected by check_params during decode_block.
    {
        const auto* e = Registry::instance().find("zstd");
        ASSERT_TRUE(e && e->block);
        const Bytes bad_params = serialize_params(e->info, {3, 5, 0}); // window_log=5 is invalid (1..9)
        BlockDesc bd;
        bd.raw_size = 32;
        bd.stages = {{{method_id::zstd, 1}, bad_params, 32}};
        Bytes out(32);
        const Status dec = decode_block(Bytes(16, 0), bd, out, {});
        ASSERT_FALSE(dec);
        EXPECT_EQ(dec.error().code, ErrorCode::corrupt);
    }

    // 3. Unknown method ID reports hex 0x1234 in error message; known ID with version 2 returns unsupported.
    {
        BlockDesc bd1;
        bd1.raw_size = 16;
        bd1.decode_memory = 123456;
        bd1.stages = {{{0x1234, 1}, {0x00}, 16}};
        // D-06: block_decode_memory falls back to desc.decode_memory when a stage method
        // is unknown/unavailable so extract/verify surfaces ErrorCode::unsupported on decode.
        auto mem = block_decode_memory(bd1);
        ASSERT_TRUE(mem) << mem.error().message;
        EXPECT_EQ(*mem, bd1.raw_size + bd1.decode_memory);

        Bytes out(16);
        const Status dec = decode_block(Bytes(16, 0), bd1, out, {});
        ASSERT_FALSE(dec);
        EXPECT_EQ(dec.error().code, ErrorCode::unsupported);
        EXPECT_NE(dec.error().message.find("0x1234"), std::string::npos) << dec.error().message;

        BlockDesc bd2;
        bd2.raw_size = 16;
        bd2.stages = {{{method_id::store, 2}, {0x00}, 16}};
        const Status dec2 = decode_block(Bytes(16, 0), bd2, out, {});
        ASSERT_FALSE(dec2);
        EXPECT_EQ(dec2.error().code, ErrorCode::unsupported);
    }

    // 4. P2-09: two non-deterministic archives receive distinct random 16-byte UUIDs.
    {
        TempDir t;
        const stdfs::path p1 = t.path() / "rand1.pkra";
        const stdfs::path p2 = t.path() / "rand2.pkra";
        WriterOptions wo;
        wo.deterministic = false;
        auto w1 = ArchiveWriter::create(p1, wo);
        auto w2 = ArchiveWriter::create(p2, wo);
        ASSERT_TRUE(w1 && w2);
        ASSERT_TRUE(w1->finish() && w2->finish());
        auto r1 = ArchiveReader::open(p1);
        auto r2 = ArchiveReader::open(p2);
        ASSERT_TRUE(r1 && r2);
        EXPECT_NE(r1->header().uuid, r2->header().uuid);
    }
}

TEST(ConformanceCodecs, KanziPaddingBitFlipRejected) {
    const auto* e = Registry::instance().find("kanzi");
    ASSERT_TRUE(e && e->block);
    const Bytes raw = sample_bytes(4096, 88);
    const ParamValues pv = default_params(e->info);
    auto enc = e->block->encode(raw, pv, {});
    ASSERT_TRUE(enc);
    ASSERT_GT(enc->size(), 19u);

    // For raw=4096 (size_mask=1, 16-bit size field), the 15-bit header padding occupies bits
    // 137..151 (ending at byte 18). Flipping bit 0 of byte 18 must fail with non-zero padding error.
    Bytes bad = *enc;
    bad[18] ^= 0x01;
    Bytes out(raw.size());
    const Status st = e->block->decode(bad, out, pv, {});
    ASSERT_FALSE(st);
    EXPECT_EQ(st.error().code, ErrorCode::corrupt);
    EXPECT_NE(st.error().message.find("padding"), std::string::npos) << st.error().message;
}

TEST(ConformanceCodecs, BcjArmAndArmThumbMatchLiblzmaAndEmptyLz4AndBitShuffle) {
    // 1. Cross-check bcj-arm and bcj-armthumb against liblzma's .xz filter pipeline
    //    (encode BCJ+LZMA2 in liblzma, decode LZMA2 alone, compare byte-for-byte).
    const Bytes code = sample_bytes(4096, 404);
    lzma_options_lzma opt{};
    lzma_lzma_preset(&opt, 1);
    for (const auto& [key, filter_id] :
         {std::pair{"bcj-arm", LZMA_FILTER_ARM}, std::pair{"bcj-armthumb", LZMA_FILTER_ARMTHUMB}}) {
        const auto* e = Registry::instance().find(key);
        ASSERT_TRUE(e && e->block) << key;
        auto enc = e->block->encode(code, default_params(e->info), {});
        ASSERT_TRUE(enc) << key;

        lzma_filter enc_f[] = {{filter_id, nullptr}, {LZMA_FILTER_LZMA2, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
        lzma_filter dec_f[] = {{LZMA_FILTER_LZMA2, &opt}, {LZMA_VLI_UNKNOWN, nullptr}};
        Bytes z(code.size() + 4096), xz_filtered(code.size());
        std::size_t zpos = 0, iz = 0, opos = 0;
        ASSERT_EQ(lzma_raw_buffer_encode(enc_f, nullptr, code.data(), code.size(), z.data(), &zpos, z.size()),
                  LZMA_OK)
            << key;
        ASSERT_EQ(lzma_raw_buffer_decode(dec_f, nullptr, z.data(), &iz, zpos, xz_filtered.data(), &opos,
                                         xz_filtered.size()),
                  LZMA_OK)
            << key;
        ASSERT_EQ(opos, code.size()) << key;
        EXPECT_EQ(*enc, xz_filtered) << key;

        Bytes round(code.size());
        ASSERT_TRUE(e->block->decode(*enc, round, default_params(e->info), {})) << key;
        EXPECT_EQ(round, code) << key;
    }

    // 2. Empty input for lz4 and multi-group bit-shuffle known-answer round trip.
    {
        const auto* lz4_e = Registry::instance().find("lz4");
        ASSERT_TRUE(lz4_e && lz4_e->block);
        auto enc = lz4_e->block->encode({}, default_params(lz4_e->info), {});
        ASSERT_TRUE(enc);
        EXPECT_EQ(*enc, Bytes{0x00});
        Bytes out;
        EXPECT_TRUE(lz4_e->block->decode(*enc, out, default_params(lz4_e->info), {}));
    }
    {
        const auto* bs = Registry::instance().find("bit-shuffle");
        ASSERT_TRUE(bs && bs->block);
        // 3 full 8-element groups of width 4 (96 bytes) + 5 trailing bytes = 101 bytes.
        const Bytes in = sample_bytes(101, 707);
        const ParamValues pv{4};
        auto enc = bs->block->encode(in, pv, {});
        ASSERT_TRUE(enc);
        EXPECT_EQ(enc->size(), in.size());
        Bytes out(in.size());
        ASSERT_TRUE(bs->block->decode(*enc, out, pv, {}));
        EXPECT_EQ(out, in);
    }
}

TEST(ConformanceCodecs, ZstdCappedAllocatorSweepAcrossLevelsWindowsAndDicts) {
    // Regression for P2-12: verify zstd's CappedAllocator decode headroom
    // (min(window, max(raw, 1)) + 256 KiB) never spuriously OOMs valid zstd blocks
    // across negative/positive levels, window_log values, and raw prefix dictionaries.
    const auto* e = Registry::instance().find("zstd");
    ASSERT_TRUE(e && e->block);
    const Bytes payload = sample_bytes(65536, 909);
    const Bytes dict = sample_bytes(16384, 910);

    for (const std::int64_t lvl : {-5, 1, 3, 9, 15, 19, 22}) {
        for (const std::int64_t wlog : {0, 10, 14, 18, 22, 25}) {
            const ParamValues pv{lvl, wlog, 0};
            ASSERT_TRUE(e->block->check_params(pv)) << "lvl=" << lvl << " wlog=" << wlog;
            auto enc = e->block->encode(payload, pv, {});
            ASSERT_TRUE(enc) << "encode lvl=" << lvl << " wlog=" << wlog << ": " << enc.error().message;
            Bytes out(payload.size());
            auto dec = e->block->decode(*enc, out, pv, {});
            ASSERT_TRUE(dec) << "decode lvl=" << lvl << " wlog=" << wlog << ": " << dec.error().message;
            EXPECT_EQ(out, payload);
        }
    }

    // Also sweep with a raw prefix dictionary dependency.
    const ByteSpan dep(dict);
    BlockContext ctx;
    ctx.dependencies = std::span(&dep, 1);
    for (const std::int64_t lvl : {1, 6, 15, 19}) {
        const ParamValues pv{lvl, 18, 0};
        auto enc = e->block->encode(payload, pv, ctx);
        ASSERT_TRUE(enc) << "dict encode lvl=" << lvl << ": " << enc.error().message;
        Bytes out(payload.size());
        auto dec = e->block->decode(*enc, out, pv, ctx);
        ASSERT_TRUE(dec) << "dict decode lvl=" << lvl << ": " << dec.error().message;
        EXPECT_EQ(out, payload);
    }
}
