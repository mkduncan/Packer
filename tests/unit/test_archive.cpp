#include "archive/codec.hpp"
#include "archive/pipeline.hpp"
#include "archive/reader.hpp"
#include "archive/writer.hpp"
#include "codecs/codecs.hpp"
#include "fault_support.hpp"
#include "filesystem/file.hpp"
#include "registry/method_ids.hpp"
#include "scattered_archive.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <gtest/gtest.h>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <mutex>
#include <numeric>
#include <random>
#include <tuple>

using namespace packer;
using namespace packer::archive;
namespace stdfs = std::filesystem;

namespace {

using packer::testsupport::TempDir;

Bytes pattern(std::size_t n, std::uint32_t seed) {
    Bytes b(n);
    std::mt19937 g(seed);
    for (auto& x : b)
        x = static_cast<std::uint8_t>(g());
    return b;
}

std::array<std::uint8_t, 16> fixed_uuid() {
    std::array<std::uint8_t, 16> u{};
    for (int i = 0; i < 16; ++i)
        u[i] = static_cast<std::uint8_t>(0xA0 + i);
    return u;
}

// Writes an archive holding `files` with the store codec, packing all file
// contents into blocks of at most `block_size` bytes, each file one stream.
Result<std::uint64_t> write_archive(const stdfs::path& path, const std::vector<Bytes>& files,
                                    std::size_t block_size, WriterOptions opts = {}) {
    if (!opts.uuid)
        opts.uuid = fixed_uuid();
    PACKER_TRY_ASSIGN(ArchiveWriter w, ArchiveWriter::create(path, opts));
    Bytes block;
    std::vector<ChunkDesc> pending;
    auto flush = [&]() -> Status {
        if (block.empty())
            return {};
        const StageSpec spec{&codecs::store(), {}};
        PACKER_TRY_ASSIGN(EncodedBlock eb, encode_block(block, std::span(&spec, 1), {}));
        PACKER_TRY_ASSIGN(const std::uint64_t id, w.add_block(eb));
        for (auto& c : pending) {
            c.block = id;
            w.index().chunks.push_back(c);
        }
        pending.clear();
        block.clear();
        return {};
    };
    for (std::size_t f = 0; f < files.size(); ++f) {
        StreamDesc s;
        s.size = files[f].size();
        const std::uint64_t first_chunk = w.index().chunks.size() + pending.size();
        std::size_t off = 0;
        std::uint64_t count = 0;
        while (off < files[f].size()) {
            const std::size_t take = std::min(block_size - block.size(), files[f].size() - off);
            ChunkDesc c;
            c.offset = block.size();
            c.length = take;
            c.digest = Blake3::hash(ByteSpan(files[f]).subspan(off, take));
            block.insert(block.end(), files[f].begin() + static_cast<std::ptrdiff_t>(off),
                         files[f].begin() + static_cast<std::ptrdiff_t>(off + take));
            pending.push_back(c);
            ++count;
            off += take;
            if (block.size() == block_size)
                PACKER_TRY_STATUS(flush());
        }
        if (count)
            s.chunks.push_back({first_chunk, count});
        w.index().streams.push_back(s);
        Entry e;
        e.name = "file" + std::to_string(f);
        e.size = files[f].size();
        e.stream = f;
        e.digest = Blake3::hash(files[f]);
        e.meta.mtime_ns = 1700000000000000000 + static_cast<std::int64_t>(f);
        w.index().entries.push_back(std::move(e));
    }
    PACKER_TRY_STATUS(flush());
    return w.finish();
}

// Writes an archive of `blocks` blocks of 4 bytes and one stream for each of
// them. Then one stream for each of `ranges`, which are ranges of the blocks.
Result<std::uint64_t> write_tiny_blocks(const stdfs::path& path, std::uint64_t blocks,
                                        std::initializer_list<ChunkRange> ranges) {
    PACKER_TRY_ASSIGN(ArchiveWriter w, ArchiveWriter::create(path, {.uuid = fixed_uuid()}));
    auto add_stream = [&](ByteSpan data, ChunkRange chunks) {
        StreamDesc s;
        s.size = data.size();
        s.chunks.push_back(chunks);
        Entry e;
        e.name = std::format("{:05}", w.index().streams.size());
        e.size = data.size();
        e.stream = w.index().streams.size();
        e.digest = Blake3::hash(data);
        w.index().streams.push_back(s);
        w.index().entries.push_back(std::move(e));
    };
    const StageSpec store{&codecs::store(), {}};
    Bytes all;
    for (std::uint64_t i = 0; i < blocks; ++i) {
        const Bytes b = pattern(4, static_cast<std::uint32_t>(i));
        PACKER_TRY_ASSIGN(const EncodedBlock encoded, encode_block(b, std::span(&store, 1), {}));
        PACKER_TRY_ASSIGN(const std::uint64_t id, w.add_block(encoded));
        w.index().chunks.push_back({id, 0, b.size(), Blake3::hash(b)});
        add_stream(b, {i, 1});
        all.insert(all.end(), b.begin(), b.end());
    }
    for (const ChunkRange& r : ranges)
        add_stream(ByteSpan(all).subspan(4 * r.first, 4 * r.count), r);
    return w.finish();
}

std::vector<Bytes> sample_files() {
    return {pattern(0, 1),     pattern(1, 2), pattern(1000, 3),
            pattern(70000, 4), pattern(5, 5), pattern(200000, 6)};
}

void expect_restores(ArchiveReader& r, const std::vector<Bytes>& files) {
    ASSERT_EQ(r.index().entries.size(), files.size());
    for (std::size_t f = 0; f < files.size(); ++f) {
        const auto& e = r.index().entries[f];
        auto data = r.stream_bytes(e.stream);
        ASSERT_TRUE(data.has_value()) << data.error().message;
        EXPECT_EQ(*data, files[f]) << "file " << f;
        EXPECT_EQ(Blake3::hash(*data), e.digest);
    }
}

Bytes read_all(const stdfs::path& p) {
    Bytes b;
    EXPECT_TRUE(fs::read_whole_file(p, b, 1ull << 30).has_value());
    return b;
}

// Replacing a file fails while a reader holds it open (Windows), so tests
// close readers before rewriting an archive.
void write_all(const stdfs::path& p, const Bytes& b) {
    auto s = fs::write_file_atomic(p, b, true);
    EXPECT_TRUE(s.has_value()) << s.error().message;
}

} // namespace

TEST(Archive, RoundTripStoreCodec) {
    TempDir dir;
    const auto files = sample_files();
    const auto path = dir.path() / "a.pkra";
    auto size = write_archive(path, files, 64 * 1024);
    ASSERT_TRUE(size.has_value()) << size.error().message;
    EXPECT_EQ(*size, stdfs::file_size(path));
    auto r = ArchiveReader::open(path);
    ASSERT_TRUE(r.has_value()) << r.error().message;
    EXPECT_TRUE(r->index_warning().empty());
    EXPECT_TRUE(r->missing_methods().empty());
    EXPECT_GT(r->index().blocks.size(), 3u);
    expect_restores(*r, files);
    // No temporary files are left behind.
    for (const auto& de : stdfs::directory_iterator(dir.path()))
        EXPECT_EQ(de.path().string().find(std::string(fs::kTempMarker)), std::string::npos) << de.path();
}

TEST(Archive, ArchivesUseTheCompactIndexOfFormat11) {
    TempDir dir;
    const auto files = sample_files();
    ASSERT_TRUE(write_archive(dir.path() / "a.pkra", files, 64 * 1024).has_value());
    auto r = ArchiveReader::open(dir.path() / "a.pkra");
    ASSERT_TRUE(r.has_value()) << r.error().message;
    EXPECT_NE(r->header().mandatory_features & mandatory::compact_index, 0u);
    EXPECT_EQ(r->header().format_minor, 1);
    EXPECT_EQ(r->header().min_reader_minor, 1);
    expect_restores(*r, files);
}

TEST(Archive, IndexesImplyingTooManyChunkReferencesAreRefused) {
    // Each derived stream reads the one before it twice: 2^30 chunk
    // references behind one file of one byte (D-0064).
    TempDir dir;
    const auto path = dir.path() / "refs.pkra";
    {
        WriterOptions opts;
        opts.uuid = fixed_uuid();
        auto w = ArchiveWriter::create(path, opts);
        ASSERT_TRUE(w.has_value()) << w.error().message;
        const Bytes data = {'x'};
        const StageSpec spec{&codecs::store(), {}};
        auto eb = encode_block(data, std::span(&spec, 1), {});
        ASSERT_TRUE(eb.has_value());
        auto id = w->add_block(*eb);
        ASSERT_TRUE(id.has_value());
        w->index().chunks.push_back({*id, 0, 1, Blake3::hash(data)});
        StreamDesc s;
        s.size = 1;
        s.chunks = {{0, 1}};
        w->index().streams.push_back(s);
        for (std::uint64_t k = 1; k <= 30; ++k) {
            StreamDesc d;
            d.kind = StreamKind::derived;
            d.size = 1;
            d.method = {method_id::deflate_rebuild, 1};
            d.inputs = {k - 1, k - 1};
            d.digest = Blake3::hash(data);
            w->index().streams.push_back(d);
        }
        Entry e;
        e.name = "f";
        e.size = 1;
        e.stream = 30;
        e.digest = Blake3::hash(data);
        w->index().entries.push_back(e);
        auto done = w->finish();
        ASSERT_TRUE(done.has_value()) << done.error().message;
    }
    auto r = ArchiveReader::open(path);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::limit_exceeded);
    EXPECT_NE(r.error().message.find("1073741825 chunk references"), std::string::npos) << r.error().message;
    ReadLimits wide;
    wide.max_chunk_references = 1ull << 31;
    EXPECT_TRUE(ArchiveReader::open(path, wide).has_value());

    // The same chain over an empty stream holds no chunk at all, but walking
    // it takes as many steps, so an empty stream counts as one reference.
    const auto empty_path = dir.path() / "empty-refs.pkra";
    {
        WriterOptions opts;
        opts.uuid = fixed_uuid();
        auto w = ArchiveWriter::create(empty_path, opts);
        ASSERT_TRUE(w.has_value()) << w.error().message;
        w->index().streams.emplace_back();
        for (std::uint64_t k = 1; k <= 30; ++k) {
            StreamDesc d;
            d.kind = StreamKind::derived;
            d.method = {method_id::deflate_rebuild, 1};
            d.inputs = {k - 1, k - 1};
            d.digest = Blake3::hash({});
            w->index().streams.push_back(d);
        }
        Entry e;
        e.name = "f";
        e.stream = 30;
        e.digest = Blake3::hash({});
        w->index().entries.push_back(e);
        auto done = w->finish();
        ASSERT_TRUE(done.has_value()) << done.error().message;
    }
    auto empty = ArchiveReader::open(empty_path);
    ASSERT_FALSE(empty.has_value());
    EXPECT_EQ(empty.error().code, ErrorCode::limit_exceeded);
    EXPECT_NE(empty.error().message.find("1073741824 chunk references"), std::string::npos)
        << empty.error().message;
}

TEST(Archive, IdenticalInputsAndIdentifierProduceIdenticalArchives) {
    TempDir dir;
    const auto files = sample_files();
    WriterOptions o;
    o.deterministic = true;
    o.uuid = fixed_uuid();
    ASSERT_TRUE(write_archive(dir.path() / "1.pkra", files, 32768, o).has_value());
    ASSERT_TRUE(write_archive(dir.path() / "2.pkra", files, 32768, o).has_value());
    EXPECT_EQ(read_all(dir.path() / "1.pkra"), read_all(dir.path() / "2.pkra"));
}

TEST(Archive, DeterministicModeRequiresAnIdentifier) {
    TempDir dir;
    WriterOptions o;
    o.deterministic = true;
    EXPECT_FALSE(ArchiveWriter::create(dir.path() / "x.pkra", o).has_value());
}

TEST(Archive, RefusesToOverwriteWithoutConsent) {
    TempDir dir;
    const auto path = dir.path() / "a.pkra";
    write_all(path, Bytes{1, 2, 3});
    auto r = write_archive(path, sample_files(), 65536);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::already_exists);
    EXPECT_EQ(read_all(path), (Bytes{1, 2, 3})) << "existing file must be untouched";
    WriterOptions o;
    o.overwrite = true;
    ASSERT_TRUE(write_archive(path, sample_files(), 65536, o).has_value());
    EXPECT_TRUE(ArchiveReader::open(path).has_value());
}

TEST(Archive, AbandonedWriterLeavesNothing) {
    TempDir dir;
    {
        auto w = ArchiveWriter::create(dir.path() / "a.pkra", {.uuid = fixed_uuid()});
        ASSERT_TRUE(w.has_value());
        w->abandon();
    }
    {
        auto w = ArchiveWriter::create(dir.path() / "b.pkra", {.uuid = fixed_uuid()});
        ASSERT_TRUE(w.has_value());
        // Destroyed without finish(): treated as abandoned.
    }
    EXPECT_TRUE(stdfs::is_empty(dir.path()));
}

// Crash recovery: a killed run's temporary file is removed; one
// a running writer holds, and files that are not temporaries of the named
// outputs, are left alone.
TEST(Archive, LeftoverTemporariesAreRemovedUnlessInUseOrUnrelated) {
    TempDir dir;
    const auto touch = [&](const std::string& name) {
        ASSERT_TRUE(
            fs::write_file_atomic(dir.path() / name, as_bytes(std::string_view("x")), false).has_value());
    };
    touch("a.pkra.0123456789ab.packer-tmp");                            // left by a killed run
    touch("other.pkra.0123456789ab.packer-tmp");                        // another output's
    touch("a.pkra.0123.packer-tmp");                                    // not a temporary name
    touch("a.pkra.ABCDEF012345.packer-tmp");                            // not a temporary name (upper case)
    auto open = fs::OutputFile::create_temp_for(dir.path() / "a.pkra"); // a running writer's
    ASSERT_TRUE(open.has_value());

    const auto found = fs::remove_leftover_temporaries(dir.path(), {stdfs::path("a.pkra")});
    ASSERT_EQ(found.size(), 2u);
    for (const auto& l : found) {
        if (l.path.filename() == "a.pkra.0123456789ab.packer-tmp") {
            EXPECT_TRUE(l.removed);
        } else {
            EXPECT_EQ(l.path.filename(), open->temp_path().filename());
            EXPECT_FALSE(l.removed);
            EXPECT_EQ(l.reason, "in use by another process");
        }
    }
    EXPECT_FALSE(stdfs::exists(dir.path() / "a.pkra.0123456789ab.packer-tmp"));
    EXPECT_TRUE(stdfs::exists(open->temp_path()));
    EXPECT_TRUE(stdfs::exists(dir.path() / "other.pkra.0123456789ab.packer-tmp"));
    EXPECT_TRUE(stdfs::exists(dir.path() / "a.pkra.0123.packer-tmp"));
    EXPECT_TRUE(stdfs::exists(dir.path() / "a.pkra.ABCDEF012345.packer-tmp"));
    open->discard();
    EXPECT_TRUE(fs::remove_leftover_temporaries(dir.path(), {stdfs::path("a.pkra")}).empty());
}

TEST(Archive, FallsBackToSecondaryIndexWhenPrimaryIsDamaged) {
    TempDir dir;
    const auto files = sample_files();
    const auto path = dir.path() / "a.pkra";
    ASSERT_TRUE(write_archive(path, files, 65536).has_value());
    Bytes bytes = read_all(path);
    const auto t = decode_trailer(ByteSpan(bytes).last(kTrailerSize));
    ASSERT_TRUE(t.has_value());
    ASSERT_NE(t->secondary_index_offset, 0u);
    bytes[static_cast<std::size_t>(t->primary_index_offset + kIndexHeaderSize + 3)] ^= 0x55;
    write_all(path, bytes);
    {
        auto r = ArchiveReader::open(path);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        EXPECT_FALSE(r->index_warning().empty());
        expect_restores(*r, files);
    }
    // Damage both copies: the archive is reported corrupt, not misread.
    bytes[static_cast<std::size_t>(t->secondary_index_offset + kIndexHeaderSize + 3)] ^= 0x55;
    write_all(path, bytes);
    auto r2 = ArchiveReader::open(path);
    ASSERT_FALSE(r2.has_value());
    EXPECT_EQ(r2.error().code, ErrorCode::corrupt);
}

TEST(Archive, DetectsTruncationAndAppendedData) {
    TempDir dir;
    const auto path = dir.path() / "a.pkra";
    ASSERT_TRUE(write_archive(path, sample_files(), 65536).has_value());
    const Bytes bytes = read_all(path);
    for (std::size_t cut :
         {std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{1000}, bytes.size() / 2}) {
        write_all(path, Bytes(bytes.begin(), bytes.end() - static_cast<std::ptrdiff_t>(cut)));
        EXPECT_FALSE(ArchiveReader::open(path).has_value()) << "truncated by " << cut;
    }
    Bytes extended = bytes;
    extended.push_back(0);
    write_all(path, extended);
    EXPECT_FALSE(ArchiveReader::open(path).has_value());
}

TEST(Archive, DetectsPayloadCorruptionPerBlock) {
    TempDir dir;
    const auto files = sample_files();
    const auto path = dir.path() / "a.pkra";
    ASSERT_TRUE(write_archive(path, files, 65536).has_value());
    Bytes bytes = read_all(path);
    BlockDesc b1;
    {
        auto clean = ArchiveReader::open(path);
        ASSERT_TRUE(clean.has_value());
        b1 = clean->index().blocks[1];
    }
    bytes[static_cast<std::size_t>(b1.offset + kBlockHeaderSize + 17)] ^= 0x01;
    write_all(path, bytes);
    {
        auto r = ArchiveReader::open(path); // the index is intact
        ASSERT_TRUE(r.has_value());
        auto blk = r->block(1);
        ASSERT_FALSE(blk.has_value());
        EXPECT_EQ(blk.error().code, ErrorCode::corrupt);
        EXPECT_TRUE(r->block(0).has_value()) << "undamaged blocks remain readable";
    }
    // Damage a block header instead.
    bytes[static_cast<std::size_t>(b1.offset + kBlockHeaderSize + 17)] ^= 0x01;
    bytes[static_cast<std::size_t>(b1.offset + 9)] ^= 0x01;
    write_all(path, bytes);
    auto r2 = ArchiveReader::open(path);
    ASSERT_TRUE(r2.has_value());
    EXPECT_FALSE(r2->check_block(1).has_value());
}

TEST(Archive, BlockCacheRespectsBudgetAndStillRestores) {
    TempDir dir;
    const auto files = sample_files();
    const auto path = dir.path() / "a.pkra";
    ASSERT_TRUE(write_archive(path, files, 4096).has_value());
    ReadLimits lim;
    lim.block_cache_bytes = 8192; // two blocks
    auto r = ArchiveReader::open(path, lim);
    ASSERT_TRUE(r.has_value());
    expect_restores(*r, files);
    expect_restores(*r, files);
}

TEST(Archive, MemoryLimitIsEnforcedBeforeDecoding) {
    TempDir dir;
    const auto path = dir.path() / "a.pkra";
    ASSERT_TRUE(write_archive(path, {pattern(100000, 9)}, 1 << 20).has_value());
    ReadLimits lim;
    lim.max_block_memory = 1000;
    auto r = ArchiveReader::open(path, lim);
    ASSERT_TRUE(r.has_value());
    auto b = r->block(0);
    ASSERT_FALSE(b.has_value());
    EXPECT_EQ(b.error().code, ErrorCode::limit_exceeded);
}

TEST(Pipeline, RejectsMalformedPipelines) {
    const Bytes data = pattern(100, 1);
    EXPECT_FALSE(encode_block(data, {}, {}).has_value());
    const StageSpec bad{&codecs::store(), {5}}; // store has no parameters
    EXPECT_FALSE(encode_block(data, std::span(&bad, 1), {}).has_value());
    const StageSpec good{&codecs::store(), {}};
    auto eb = encode_block(data, std::span(&good, 1), {});
    ASSERT_TRUE(eb.has_value());
    BlockDesc d;
    d.raw_size = 100;
    d.stages = eb->stages;
    Bytes out(100);
    ASSERT_TRUE(decode_block(eb->payload, d, out, {}).has_value());
    EXPECT_EQ(out, data);
    d.stages[0].method.id = method_id::bzip3_reserved;
    auto unsupported = decode_block(eb->payload, d, out, {});
    ASSERT_FALSE(unsupported.has_value());
    EXPECT_EQ(unsupported.error().code, ErrorCode::unsupported);
    EXPECT_NE(unsupported.error().message.find("bzip3"), std::string::npos);
}

// Blocks that read a dictionary are decoded ahead like others, with the same bytes and errors.
TEST(Archive, BlocksThatReadADictionaryAreDecodedAhead) {
    constexpr std::size_t kBlocks = 12;
    TempDir dir;
    const Bytes dictionary = pattern(4096, 1);
    for (const bool damaged : {false, true}) {
        const auto path = dir.path() / (damaged ? "damaged.pkra" : "a.pkra");
        WriterOptions opts;
        opts.uuid = fixed_uuid();
        auto w = ArchiveWriter::create(path, opts);
        ASSERT_TRUE(w.has_value());
        auto add = [&](const Bytes& b, std::string_view codec, std::vector<std::uint64_t> reads) {
            const auto* e = Registry::instance().find(codec);
            const StageSpec spec{e->block, default_params(e->info)};
            const ByteSpan dependency(dictionary);
            BlockContext ctx;
            if (!reads.empty())
                ctx.dependencies = std::span(&dependency, 1);
            auto eb = encode_block(b, std::span(&spec, 1), ctx);
            ASSERT_TRUE(eb.has_value());
            const bool other = damaged && reads.empty();
            auto id = w->add_block(*eb, std::move(reads));
            ASSERT_TRUE(id.has_value());
            const std::uint64_t chunk = w->index().chunks.size();
            w->index().chunks.push_back({*id, 0, b.size(), Blake3::hash(other ? Bytes{1} : b)});
            StreamDesc s;
            s.size = b.size();
            s.chunks = {{chunk, 1}};
            w->index().streams.push_back(s);
        };
        add(dictionary, "store", {});
        std::vector<Bytes> files;
        for (std::size_t i = 0; i < kBlocks; ++i) {
            files.push_back(pattern(1000 + i, static_cast<std::uint32_t>(i + 2)));
            files.back().insert(files.back().end(), dictionary.begin() + static_cast<std::ptrdiff_t>(64 * i),
                                dictionary.end());
            add(files.back(), "zstd", {0});
            Entry e;
            e.name = "file" + std::to_string(i);
            e.size = files.back().size();
            e.stream = i + 1;
            e.digest = Blake3::hash(files.back());
            w->index().entries.push_back(e);
        }
        ASSERT_TRUE(w->finish().has_value());

        auto r = ArchiveReader::open(path);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        ASSERT_LT(r->index().blocks[3].stored_size, 2000u) << "it reads the dictionary";
        std::vector<std::uint64_t> streams(kBlocks);
        std::iota(streams.begin(), streams.end(), std::uint64_t{1});
        std::mutex m;
        std::condition_variable cv;
        std::size_t done = 0;
        r->watch_decoding([&](std::uint64_t, bool ended) {
            std::lock_guard lock(m);
            done += ended;
            cv.notify_all();
        });
        r->decode_ahead(r->read_order(streams), 4, 64u << 20);
        if (!damaged) {
            std::unique_lock lock(m);
            ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(60), [&] { return done == kBlocks + 1; }))
                << done << " decoded before any was asked for";
        }
        auto plain = ArchiveReader::open(path);
        ASSERT_TRUE(plain.has_value());
        for (std::size_t i = 0; i < kBlocks; ++i) {
            const auto ahead = r->stream_bytes(i + 1);
            const auto want = plain->stream_bytes(i + 1);
            ASSERT_EQ(ahead.has_value(), !damaged);
            ASSERT_EQ(want.has_value(), !damaged);
            if (damaged) {
                EXPECT_EQ(ahead.error().code, want.error().code);
                EXPECT_EQ(ahead.error().message, want.error().message);
            } else {
                EXPECT_EQ(*ahead, files[i]);
            }
        }
        if (!damaged) {
            EXPECT_EQ(done, kBlocks + 1);
        }
    }
}

// D-0046: blocks decoded ahead on worker threads give the same bytes and the
// same errors as decoding on demand, whatever order the caller reads in, and
// with a budget below one block.
TEST(Archive, DecodingAheadGivesTheSameBytesAndErrorsInAnyOrder) {
    TempDir dir;
    const auto files = sample_files();
    const auto path = dir.path() / "a.pkra";
    ASSERT_TRUE(write_archive(path, files, 4096).has_value());
    Bytes bytes = read_all(path);
    std::uint64_t blocks = 0;
    {
        auto clean = ArchiveReader::open(path);
        ASSERT_TRUE(clean.has_value());
        blocks = clean->index().blocks.size();
        ASSERT_GT(blocks, 20u);
        const BlockDesc b = clean->index().blocks[7];
        bytes[static_cast<std::size_t>(b.offset + kBlockHeaderSize + 3)] ^= 0x40;
    }
    write_all(path, bytes);
    std::vector<std::uint64_t> streams;
    {
        auto r = ArchiveReader::open(path);
        ASSERT_TRUE(r.has_value());
        for (const auto& e : r->index().entries)
            streams.push_back(e.stream);
        std::vector<std::uint64_t> expect(blocks);
        for (std::uint64_t i = 0; i < blocks; ++i)
            expect[i] = i;
        EXPECT_EQ(r->read_order(streams), expect) << "first use, in reading order";
    }
    auto outcome = [](Result<Bytes> b) {
        return b ? std::string(b->begin(), b->end()) : "error: " + b.error().message;
    };
    std::vector<std::string> on_demand;
    {
        auto r = ArchiveReader::open(path);
        ASSERT_TRUE(r.has_value());
        for (const auto s : streams)
            on_demand.push_back(outcome(r->stream_bytes(s)));
    }
    ASSERT_TRUE(on_demand[3].starts_with("error: block 7: payload checksum mismatch"))
        << on_demand[3].substr(0, 80);
    for (const std::uint64_t budget : {std::uint64_t{1}, std::uint64_t{20000}, std::uint64_t{1} << 30}) {
        for (const bool reverse : {false, true}) {
            auto r = ArchiveReader::open(path);
            ASSERT_TRUE(r.has_value());
            r->decode_ahead(r->read_order(streams), 4, budget);
            std::vector<std::string> got(streams.size());
            for (std::size_t k = 0; k < streams.size(); ++k) {
                const std::size_t i = reverse ? streams.size() - 1 - k : k;
                got[i] = outcome(r->stream_bytes(streams[i]));
            }
            EXPECT_EQ(got, on_demand) << "budget " << budget << (reverse ? ", reverse order" : "");
        }
    }
    // Blocks taken out of order: earlier ones are passed over and decoded on demand.
    auto r = ArchiveReader::open(path);
    ASSERT_TRUE(r.has_value());
    r->decode_ahead(r->read_order(streams), 3, 1 << 20);
    for (const std::uint64_t b :
         {std::uint64_t{30}, std::uint64_t{2}, std::uint64_t{7}, std::uint64_t{31}, std::uint64_t{0}}) {
        auto plain = ArchiveReader::open(path);
        ASSERT_TRUE(plain.has_value());
        const auto want = plain->block(b);
        const auto have = r->block(b);
        ASSERT_EQ(want.has_value(), have.has_value()) << "block " << b;
        if (want) {
            EXPECT_EQ(**want, **have) << "block " << b;
        } else {
            EXPECT_EQ(want.error().message, have.error().message);
        }
    }
}

// A crafted archive can hold very many tiny blocks. Putting one into the cache
// must not look at all the others, whether one stream reads them or a step each.
TEST(Archive, FinishedBlocksAreFoundWithoutWalkingTheCache) {
    constexpr std::uint64_t kBlocks = 10000;
    TempDir dir;
    const auto path = dir.path() / "tiny.pkra";
    const auto written = write_tiny_blocks(path, kBlocks, {{0, kBlocks}});
    ASSERT_TRUE(written.has_value()) << written.error().message;
    Bytes all;
    for (std::uint64_t i = 0; i < kBlocks; ++i) {
        const Bytes b = pattern(4, static_cast<std::uint32_t>(i));
        all.insert(all.end(), b.begin(), b.end());
    }

    std::vector<std::uint64_t> each(kBlocks);
    std::iota(each.begin(), each.end(), std::uint64_t{0});
    std::vector<std::uint64_t> each_then_all = each;
    each_then_all.push_back(kBlocks);
    // The bytes held at the end: a block goes at the first put after its last step.
    const std::tuple<const char*, std::vector<std::uint64_t>, std::uint64_t> plans[] = {
        {"one stream of all blocks", {kBlocks}, all.size()},
        {"a step for each block, then all of them", each_then_all, all.size()},
        {"a step for each block", each, 4},
    };
    for (const auto& [name, plan, held] : plans) {
        auto r = ArchiveReader::open(path);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        r->plan_streams(plan);
        Bytes got;
        for (std::size_t step = 0; step < plan.size(); ++step) {
            r->set_stream_step(step);
            got.clear();
            const auto read = r->read_stream(plan[step], [&](ByteSpan b) -> Status {
                got.insert(got.end(), b.begin(), b.end());
                return {};
            });
            ASSERT_TRUE(read.has_value()) << name << ": " << read.error().message;
        }
        EXPECT_EQ(got, plan.back() == kBlocks ? all : pattern(4, kBlocks - 1)) << name;
        EXPECT_EQ(r->blocks_decoded(), kBlocks) << name;
        EXPECT_EQ(r->cached_bytes(), held) << name;
        EXPECT_LE(r->expiry_checks(), kBlocks) << name;
    }
}

// The same with a cache that holds half of the blocks, so that every other one
// needs another to go: whether all held blocks are still to be read, or only the
// last one is finished with, or all are. The work grows with the number of
// blocks, and not with its square.
TEST(Archive, WorkGrowsWithTheNumberOfTinyBlocks) {
    TempDir dir;
    for (const std::uint64_t blocks : {std::uint64_t{10000}, std::uint64_t{20000}}) {
        const std::uint64_t half = blocks / 2;
        const auto path = dir.path() / std::format("{}.pkra", blocks);
        const auto written = write_tiny_blocks(path, blocks, {{0, blocks}, {half, half}});
        ASSERT_TRUE(written.has_value()) << written.error().message;
        std::vector<std::uint64_t> first(half), each(blocks);
        std::iota(first.begin(), first.end(), std::uint64_t{0});
        std::iota(each.begin(), each.end(), std::uint64_t{0});
        std::vector<std::uint64_t> each_then_all = each;
        each_then_all.push_back(blocks);
        std::vector<std::uint64_t> around = first; // the second half in one stream, between two rounds
        around.push_back(blocks + 1);
        around.insert(around.end(), first.begin(), first.end());
        // The blocks decoded: those evicted before their last use are decoded again.
        const std::tuple<const char*, std::vector<std::uint64_t>, std::uint64_t> plans[] = {
            {"one stream of all blocks", {blocks}, blocks},
            {"a step for each block, then all of them", each_then_all, 2 * blocks},
            {"blocks kept for later around one stream", around, blocks + 1},
        };
        for (const auto& [name, plan, decoded] : plans) {
            const std::string what = std::format("{} blocks, {}", blocks, name);
            ReadLimits limits;
            limits.block_cache_bytes = 4 * half;
            auto r = ArchiveReader::open(path, limits);
            ASSERT_TRUE(r.has_value()) << r.error().message;
            r->plan_streams(plan);
            std::uint64_t chunks = 0;
            for (std::size_t step = 0; step < plan.size(); ++step) {
                r->set_stream_step(step);
                Blake3 h;
                const auto read = r->read_stream(plan[step], [&](ByteSpan b) -> Status {
                    h.update(b);
                    return {};
                });
                ASSERT_TRUE(read.has_value()) << what << ": " << read.error().message;
                const auto& index = r->index();
                ASSERT_EQ(h.finalize(), index.entries[static_cast<std::size_t>(plan[step])].digest) << what;
                chunks += index.streams[static_cast<std::size_t>(plan[step])].chunks[0].count;
            }
            EXPECT_EQ(r->blocks_decoded(), decoded) << what;
            EXPECT_EQ(r->chunk_lookups(), chunks) << what;
            EXPECT_LE(r->expiry_checks(), 4 * decoded) << what;
        }
    }
}

// Which block leaves a full cache: the longest unused one that no later step
// reads, or else the longest unused one. The same rule is written out here over
// a plain list, and both have to decode a block again at the same times.
TEST(Archive, TheLongestUnusedFinishedBlockIsEvictedFirst) {
    constexpr std::uint64_t kBlocks = 40, kHeld = 8;
    TempDir dir;
    const auto path = dir.path() / "blocks.pkra";
    std::mt19937 g(20261226);
    auto below = [&](std::uint64_t n) { return static_cast<std::uint64_t>(g() % n); };
    {
        auto w = ArchiveWriter::create(path, {.uuid = fixed_uuid()});
        ASSERT_TRUE(w.has_value()) << w.error().message;
        const StageSpec store{&codecs::store(), {}};
        std::vector<Bytes> data;
        for (std::uint64_t i = 0; i < kBlocks; ++i) {
            data.push_back(pattern(100, static_cast<std::uint32_t>(i)));
            const auto encoded = encode_block(data.back(), std::span(&store, 1), {});
            ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
            ASSERT_TRUE(w->add_block(*encoded).has_value());
            w->index().chunks.push_back({i, 0, 100, Blake3::hash(data.back())});
        }
        for (std::uint64_t s = 0; s < 30; ++s) { // streams that read blocks several times and in any order
            StreamDesc d;
            Bytes all;
            for (std::uint64_t n = 1 + below(12); n > 0; --n) {
                const std::uint64_t b = below(kBlocks);
                d.chunks.push_back({b, 1});
                all.insert(all.end(), data[b].begin(), data[b].end());
            }
            d.size = all.size();
            w->index().streams.push_back(d);
            Entry e;
            e.name = std::format("{:02}", s);
            e.size = all.size();
            e.stream = s;
            e.digest = Blake3::hash(all);
            w->index().entries.push_back(std::move(e));
        }
        ASSERT_TRUE(w->finish().has_value());
    }
    std::uint64_t evicted = 0;
    for (int round = 0; round < 50; ++round) {
        ReadLimits limits;
        limits.block_cache_bytes = kHeld * 100;
        auto r = ArchiveReader::open(path, limits);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        const auto& streams = r->index().streams;
        std::vector<std::uint64_t> plan(20); // without the last five streams
        std::ranges::generate(plan, [&] { return below(streams.size() - 5); });
        std::vector<std::size_t> last(kBlocks, 0);
        for (std::size_t step = 0; step < plan.size(); ++step)
            for (const auto& c : streams[plan[step]].chunks)
                last[c.first] = step + 1;
        r->plan_streams(plan);
        std::vector<std::uint64_t> held; // most recently used first
        std::uint64_t decoded = 0;
        auto read = [&](std::uint64_t stream, std::size_t step) {
            for (const auto& c : streams[stream].chunks) {
                if (const auto it = std::ranges::find(held, c.first); it != held.end()) {
                    std::rotate(held.begin(), it, it + 1);
                    continue;
                }
                ++decoded;
                std::erase_if(held, [&](std::uint64_t b) { return last[b] != 0 && last[b] <= step; });
                if (held.size() == kHeld) {
                    const auto finished =
                        std::find_if(held.rbegin(), held.rend(), [&](auto b) { return last[b] <= step + 1; });
                    held.erase(finished == held.rend() ? held.end() - 1 : std::prev(finished.base()));
                    ++evicted;
                }
                held.insert(held.begin(), c.first);
            }
            ASSERT_TRUE(r->stream_bytes(stream).has_value());
            ASSERT_EQ(r->blocks_decoded(), decoded) << "round " << round << ", step " << step;
            ASSERT_EQ(r->cached_bytes(), 100 * held.size()) << "round " << round << ", step " << step;
        };
        for (std::size_t step = 0; step < plan.size(); ++step) {
            r->set_stream_step(step);
            read(plan[step], step);
            if (below(4) == 0)
                read(streams.size() - 1 - below(5), step);
            if (testing::Test::HasFatalFailure())
                return;
        }
    }
    EXPECT_GT(evicted, 1000u);
}

// check_reconstruction() counts the inputs of a transform, not the blocks they
// lie in, so a small input must not keep its block in memory.
TEST(Archive, SmallTransformInputsLetTheirBlocksGo) {
    constexpr std::size_t kBlock = 256u << 10;
    TempDir dir;
    for (const std::size_t pieces : {std::size_t{8}, std::size_t{64}}) {
        const auto path = dir.path() / std::format("{}.pkra", pieces);
        const auto file = testsupport::write_scattered_archive(path, pieces, kBlock);
        ASSERT_TRUE(file.has_value()) << file.error().message;
        ReadLimits limits;
        limits.block_cache_bytes = 2 * kBlock;
        auto r = ArchiveReader::open(path, limits);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        ASSERT_EQ(r->index().blocks.size(), pieces + 1);
        // Before each read of a block: how many decoded ones are still in memory.
        std::vector<std::weak_ptr<const Bytes>> decoded;
        std::size_t most = 0;
        Result<Bytes> got = Bytes{};
        {
            const fault_support::FaultGuard guard(
                [&](fs::testing::IoOp, const stdfs::path&, std::uint64_t, std::size_t) {
                    if (r->blocks_decoded() > decoded.size())
                        decoded.emplace_back(*r->block(decoded.size())); // from the cache
                    most = std::max(most, static_cast<std::size_t>(std::ranges::count_if(
                                              decoded, [](const auto& b) { return !b.expired(); })));
                    return 0;
                });
            got = r->stream_bytes(r->index().streams.size() - 1);
        }
        ASSERT_TRUE(got.has_value()) << got.error().message;
        EXPECT_EQ(*got, *file);
        EXPECT_EQ(decoded.size(), pieces);
        EXPECT_EQ(most, 2u) << pieces << " pieces: more blocks in memory than the cache holds";
    }
}
