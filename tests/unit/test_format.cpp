#include "archive/codec.hpp"
#include "core/serialize.hpp"
#include "registry/method_ids.hpp"

#include <gtest/gtest.h>

using namespace packer;
using namespace packer::archive;

namespace {

Digest256 digest_of(std::string_view s) {
    return Blake3::hash(as_bytes(s));
}

// A small but feature-complete index: two blocks, shared chunk, a derived
// stream, every entry type, and every metadata record kind.
Index sample_index() {
    Index x;
    x.writer = "packer-test";
    x.required_methods = {{method_id::store, 1}, {method_id::deflate_rebuild, 1}};
    BlockDesc b0;
    b0.offset = kHeaderSize;
    b0.stored_size = 100;
    b0.raw_size = 100;
    b0.decode_memory = 100;
    b0.payload_checksum = 0x1122334455667788ull;
    b0.stages = {{{method_id::store, 1}, {0x00}, 100}};
    BlockDesc b1 = b0;
    b1.offset = kHeaderSize + kBlockHeaderSize + 100;
    b1.stored_size = 50;
    b1.raw_size = 50;
    b1.stages = {{{method_id::store, 1}, {0x00}, 50}};
    b1.dependencies = {0};
    x.blocks = {b0, b1};
    x.chunks = {{0, 0, 60, digest_of("a")}, {0, 60, 40, digest_of("b")}, {1, 0, 50, digest_of("c")}};
    StreamDesc s0; // chunks 0..1
    s0.size = 100;
    s0.chunks = {{0, 2}};
    StreamDesc s1; // chunk 2, shares nothing
    s1.size = 50;
    s1.chunks = {{2, 1}};
    StreamDesc s2; // re-uses chunk 1 (shared)
    s2.size = 40;
    s2.chunks = {{1, 1}};
    StreamDesc s3; // derived from s1
    s3.kind = StreamKind::derived;
    s3.size = 77;
    s3.method = {method_id::deflate_rebuild, 1};
    s3.params = {1, 2, 3};
    s3.inputs = {1};
    s3.digest = digest_of("derived");
    x.streams = {s0, s1, s2, s3};
    Entry dir;
    dir.type = EntryType::directory;
    dir.name = "dir";
    dir.meta.mtime_ns = -1234567890123;
    dir.meta.win_attributes = 0x10;
    Entry file;
    file.parent = 1;
    file.name = "f\xC3\xA9.bin";
    file.size = 100;
    file.stream = 0;
    file.digest = digest_of("file");
    file.meta.mtime_ns = 1700000000123456789;
    file.meta.btime_ns = 1600000000000000000;
    file.meta.atime_ns = 0;
    file.meta.posix_mode = 0644;
    file.meta.uid = 1000;
    file.meta.gid = 100;
    file.meta.owner = "alice";
    file.meta.group = "staff";
    file.meta.security_descriptor = Bytes{1, 0, 4, 0x80};
    file.meta.xattrs = {{"user.comment", Bytes{'h', 'i'}}};
    file.meta.alt_streams = {{"Zone.Identifier", 40, 2, digest_of("ads")}};
    file.meta.sparse_data_ranges = {{0, 10}, {90, 10}};
    file.meta.content_origin = ContentOrigin{1, 120, digest_of("original")};
    file.meta.unknown_optional = {{(99ull << 1) | 1, Bytes{9, 9}}};
    Entry wtf;
    wtf.parent = 1;
    wtf.name_encoding = NameEncoding::wtf8;
    wtf.name = "\xED\xA0\x80x";
    wtf.size = 77;
    wtf.stream = 3;
    Entry link;
    link.type = EntryType::symlink;
    link.name = "link";
    link.link_kind = LinkKind::symlink_dir;
    link.link_target = "dir";
    Entry hard;
    hard.type = EntryType::hardlink;
    hard.name = "hard";
    hard.hardlink_target = 1;
    Entry fifo;
    fifo.type = EntryType::special;
    fifo.name = "pipe";
    fifo.special = SpecialKind::fifo;
    Entry raw;
    raw.name_encoding = NameEncoding::raw_bytes;
    raw.name = std::string("\xFF\xFE", 2);
    raw.size = 50;
    raw.stream = 1;
    x.entries = {dir, file, wtf, link, hard, fifo, raw};
    x.mandatory_features =
        mandatory::shared_chunks | mandatory::derived_streams | mandatory::block_dependencies;
    return x;
}

constexpr std::uint64_t kDataEnd = kHeaderSize + 2 * kBlockHeaderSize + 150;

void expect_same(const Index& a, const Index& b) {
    // Re-encoding is canonical, so equal encodings imply equal content.
    EXPECT_EQ(encode_index_body(a), encode_index_body(b));
    ASSERT_EQ(a.entries.size(), b.entries.size());
    EXPECT_EQ(a.entries[1].meta.owner, b.entries[1].meta.owner);
    EXPECT_EQ(a.entries[1].meta.mtime_ns, b.entries[1].meta.mtime_ns);
    EXPECT_EQ(a.entries[2].name, b.entries[2].name);
    EXPECT_EQ(a.streams[3].params, b.streams[3].params);
}

} // namespace

TEST(Format, HeaderRoundTripAndCorruption) {
    Header h;
    h.mandatory_features = mandatory::shared_chunks;
    h.optional_features = optional_feature::redundant_index;
    for (int i = 0; i < 16; ++i)
        h.uuid[i] = static_cast<std::uint8_t>(i * 7);
    const Bytes enc = encode_header(h);
    ASSERT_EQ(enc.size(), kHeaderSize);
    auto dec = decode_header(enc);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    EXPECT_EQ(dec->uuid, h.uuid);
    EXPECT_EQ(dec->mandatory_features, h.mandatory_features);
    for (std::size_t i = 0; i < enc.size(); ++i) {
        Bytes bad = enc;
        bad[i] ^= 0x01;
        EXPECT_FALSE(decode_header(bad).has_value()) << "flip at byte " << i;
    }
}

TEST(Format, HeaderRejectsNewerReaderAndUnknownMandatoryFeatures) {
    Header h;
    h.min_reader_major = 2;
    auto r = decode_header(encode_header(h));
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::unsupported);
    Header h2;
    h2.mandatory_features = 1ull << 33; // reserved
    auto r2 = decode_header(encode_header(h2));
    ASSERT_FALSE(r2.has_value());
    EXPECT_EQ(r2.error().code, ErrorCode::unsupported);
}

TEST(Format, TrailerAndBlockHeaderRoundTrip) {
    Trailer t;
    t.primary_index_offset = 1000;
    t.secondary_index_offset = 2000;
    t.index_record_size = 1000;
    t.archive_size = 3064;
    t.uuid[3] = 9;
    auto td = decode_trailer(encode_trailer(t));
    ASSERT_TRUE(td.has_value());
    EXPECT_EQ(td->secondary_index_offset, 2000u);
    Bytes tb = encode_trailer(t);
    tb[20] ^= 0x80;
    EXPECT_FALSE(decode_trailer(tb).has_value());

    BlockHeader bh{7, 100, 200, 0xABCDEFull};
    const Bytes b = encode_block_header(bh, 42);
    auto bd = decode_block_header(b, 42);
    ASSERT_TRUE(bd.has_value());
    EXPECT_EQ(bd->raw_size, 200u);
    // The checksum is seeded by the archive identifier: a block header copied
    // from another archive does not validate.
    EXPECT_FALSE(decode_block_header(b, 43).has_value());
}

TEST(Format, IndexBodyRoundTrip) {
    const Index x = sample_index();
    ASSERT_TRUE(validate_index(x, kHeaderSize, kDataEnd).has_value());
    const Bytes body = encode_index_body(x);
    auto dec = decode_index_body(body);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    expect_same(x, *dec);
    EXPECT_TRUE(validate_index(*dec, kHeaderSize, kDataEnd).has_value());
}

TEST(Format, CompactIndexImpliesSizesOffsetsAndDigests) {
    Index x = sample_index();
    x.entries[2].digest = x.streams[3].digest; // a derived stream
    x.entries[6].digest = x.chunks[2].digest;  // a stored stream of one whole chunk
    const Bytes full = encode_index_body(x);
    x.mandatory_features |= mandatory::compact_index;
    const Bytes body = encode_index_body(x);
    EXPECT_LT(body.size() + 64, full.size());
    auto dec = decode_index_body(body);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    ASSERT_EQ(dec->chunks.size(), x.chunks.size());
    for (std::size_t i = 0; i < x.chunks.size(); ++i)
        EXPECT_EQ(dec->chunks[i].offset, x.chunks[i].offset) << i;
    for (std::size_t i = 0; i < x.streams.size(); ++i)
        EXPECT_EQ(dec->streams[i].size, x.streams[i].size) << i;
    for (std::size_t i = 0; i < x.entries.size(); ++i)
        EXPECT_EQ(dec->entries[i].size, x.entries[i].size) << i;
    EXPECT_EQ(dec->entries[1].digest, x.entries[1].digest);
    EXPECT_EQ(dec->entries[2].digest, x.streams[3].digest);
    EXPECT_EQ(dec->entries[6].digest, x.chunks[2].digest);
    expect_same(x, *dec);
    EXPECT_TRUE(validate_index(*dec, kHeaderSize, kDataEnd).has_value());
    // The body ends with the last entry's stream reference (stream 1, three
    // before the stream after the previous file's, digest implied: 11) and an
    // empty metadata list. Stream 0 instead (15) has two chunks and no digest
    // to give.
    Bytes bad = body;
    ASSERT_EQ(bad[bad.size() - 2], 0x0B);
    bad[bad.size() - 2] = 0x0F;
    auto r = decode_index_body(bad);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::corrupt);
}

TEST(Format, IndexRecordRoundTripAndChecksums) {
    const Index x = sample_index();
    auto rec = encode_index_record(x, 99);
    ASSERT_TRUE(rec.has_value());
    auto dec = decode_index_record(*rec, 99, 1 << 20);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    expect_same(x, *dec);
    EXPECT_FALSE(decode_index_record(*rec, 98, 1 << 20).has_value()) << "wrong seed";
    EXPECT_FALSE(decode_index_record(*rec, 99, 16).has_value()) << "raw size above limit";
    for (std::size_t i = 0; i < rec->size(); i += 3) {
        Bytes bad = *rec;
        bad[i] ^= 0x10;
        EXPECT_FALSE(decode_index_record(bad, 99, 1 << 20).has_value()) << "flip at byte " << i;
    }
}

TEST(Format, EveryTruncationOfTheIndexBodyIsRejected) {
    const Bytes body = encode_index_body(sample_index());
    for (std::size_t n = 0; n < body.size(); ++n)
        EXPECT_FALSE(decode_index_body(ByteSpan(body).first(n)).has_value()) << "prefix " << n;
}

TEST(Format, UnknownSections) {
    const Bytes body = encode_index_body(sample_index());
    // Append an optional section with a higher number: ignored.
    Writer opt;
    opt.raw(body);
    opt.varint((40ull << 1) | 1);
    opt.str("future optional data");
    auto ok = decode_index_body(opt.data());
    ASSERT_TRUE(ok.has_value()) << ok.error().message;
    // The same section marked mandatory must be refused as unsupported.
    Writer mand;
    mand.raw(body);
    mand.varint(40ull << 1);
    mand.str("future mandatory data");
    auto bad = decode_index_body(mand.data());
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, ErrorCode::unsupported);
}

// Record 14 (D-0069) is optional, so readers that predate it keep it as an
// unknown optional record and extract the stored content.
TEST(Format, ContentOriginIsAnOptionalRecord) {
    Index x = sample_index();
    auto dec = decode_index_body(encode_index_body(x));
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    const auto& o = dec->entries[1].meta.content_origin;
    ASSERT_TRUE(o);
    EXPECT_EQ(o->kind, 1u);
    EXPECT_EQ(o->size, 120u);
    EXPECT_EQ(o->digest, digest_of("original"));
    // Written by hand with the tag of the specification.
    Writer v;
    v.varint(1);
    v.varint(7);
    v.fixed(digest_of("other"));
    x.entries[1].meta.content_origin.reset();
    x.entries[1].meta.unknown_optional = {{(14ull << 1) | 1, v.take()}};
    dec = decode_index_body(encode_index_body(x));
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    EXPECT_TRUE(dec->entries[1].meta.unknown_optional.empty());
    ASSERT_TRUE(dec->entries[1].meta.content_origin);
    EXPECT_EQ(dec->entries[1].meta.content_origin->size, 7u);
    EXPECT_EQ(dec->entries[1].meta.content_origin->digest, digest_of("other"));
}

TEST(Format, UnknownMandatoryMetadataIsRefusedOptionalIsPreserved) {
    Index x = sample_index();
    auto dec = decode_index_body(encode_index_body(x));
    ASSERT_TRUE(dec.has_value());
    ASSERT_EQ(dec->entries[1].meta.unknown_optional.size(), 1u);
    EXPECT_EQ(dec->entries[1].meta.unknown_optional[0].first, (99ull << 1) | 1);
    x.entries[1].meta.unknown_optional = {{98ull << 1, Bytes{1}}};
    EXPECT_FALSE(decode_index_body(encode_index_body(x)).has_value());
}

TEST(Format, DependencyChainsAreBoundedInDepth) {
    // Block i depends on the stream held in block i - 1, so decoding it
    // nests i levels of dependency decoding.
    const auto chain = [](std::uint64_t n) {
        Index x;
        x.writer = "packer-test";
        x.required_methods = {{method_id::store, 1}};
        for (std::uint64_t i = 0; i < n; ++i) {
            BlockDesc b;
            b.offset = kHeaderSize + i * (kBlockHeaderSize + 10);
            b.stored_size = 10;
            b.raw_size = 10;
            b.decode_memory = 10;
            b.stages = {{{method_id::store, 1}, {0x00}, 10}};
            if (i > 0)
                b.dependencies = {i - 1};
            x.blocks.push_back(b);
            x.chunks.push_back({i, 0, 10, digest_of("c")});
            StreamDesc s;
            s.size = 10;
            s.chunks = {{i, 1}};
            x.streams.push_back(s);
        }
        x.mandatory_features = mandatory::block_dependencies;
        return x;
    };
    const auto end = [](std::uint64_t n) { return kHeaderSize + n * (kBlockHeaderSize + 10); };
    EXPECT_TRUE(validate_index(chain(limits::max_dependency_depth + 1), kHeaderSize,
                               end(limits::max_dependency_depth + 1))
                    .has_value());
    EXPECT_FALSE(validate_index(chain(limits::max_dependency_depth + 2), kHeaderSize,
                                end(limits::max_dependency_depth + 2))
                     .has_value());
    // Through a derived stream the chain is as deep.
    Index x = chain(limits::max_dependency_depth + 2);
    StreamDesc d;
    d.kind = StreamKind::derived;
    d.size = 1;
    d.method = {method_id::deflate_rebuild, 1};
    d.inputs = {limits::max_dependency_depth};
    x.streams.push_back(d);
    x.required_methods.push_back({method_id::deflate_rebuild, 1});
    x.blocks.back().dependencies = {x.streams.size() - 1};
    EXPECT_FALSE(validate_index(x, kHeaderSize, end(limits::max_dependency_depth + 2)).has_value());
}

TEST(Format, ValidationRejectsInconsistentIndexes) {
    const auto check_bad = [](auto mutate, const char* what) {
        Index x = sample_index();
        mutate(x);
        EXPECT_FALSE(validate_index(x, kHeaderSize, kDataEnd).has_value()) << what;
    };
    check_bad([](Index& x) { x.blocks[1].offset = kHeaderSize + 10; }, "overlapping blocks");
    check_bad([](Index& x) { x.blocks[1].stored_size = 1000; }, "block beyond data region");
    check_bad([](Index& x) { x.blocks[0].stages[0].input_size = 99; }, "stage size mismatch");
    check_bad([](Index& x) { x.blocks[0].stages[0].method = {method_id::zstd, 1}; }, "unlisted method");
    check_bad([](Index& x) { x.blocks[0].dependencies = {0}; }, "self dependency");
    check_bad([](Index& x) { x.blocks[1].dependencies = {1}; }, "dependency on own stream");
    check_bad([](Index& x) { x.chunks[1].length = 41; }, "chunk outside block");
    check_bad([](Index& x) { x.chunks[2].block = 5; }, "chunk block out of range");
    check_bad([](Index& x) { x.streams[0].size = 99; }, "stream size mismatch");
    check_bad([](Index& x) { x.streams[0].chunks = {{2, 5}}; }, "chunk range out of bounds");
    check_bad([](Index& x) { x.streams[3].inputs = {3}; }, "derived self reference");
    check_bad([](Index& x) { x.streams[3].inputs = {}; }, "derived without inputs");
    check_bad([](Index& x) { x.entries[1].parent = 5; }, "parent after child");
    check_bad([](Index& x) { x.entries[2].parent = 2; }, "parent is not a directory");
    check_bad([](Index& x) { x.entries[1].size = 1; }, "file size differs from stream");
    check_bad([](Index& x) { x.entries[1].stream = 17; }, "file stream out of range");
    check_bad([](Index& x) { x.entries[4].hardlink_target = 0; }, "hard link to a directory");
    check_bad([](Index& x) { x.entries[4].hardlink_target = 4; }, "hard link to itself");
    check_bad([](Index& x) { x.entries[3].name.clear(); }, "empty name");
    check_bad([](Index& x) { x.entries[1].meta.alt_streams[0].size = 1; }, "alternate stream size");
}

TEST(Format, RepeatedChunkRangesValidateInTimeOfTheirCount) {
    // 100,000 one-byte chunks and a stream repeating a range over all of them
    // 100,000 times: 10^10 chunk references, which validation does not walk.
    constexpr std::uint64_t n = 100000;
    Index x;
    x.required_methods = {{method_id::store, 1}};
    BlockDesc b;
    b.offset = kHeaderSize;
    b.stored_size = n;
    b.raw_size = n;
    b.decode_memory = n;
    b.stages = {{{method_id::store, 1}, {0x00}, n}};
    x.blocks = {b};
    for (std::uint64_t i = 0; i < n; ++i)
        x.chunks.push_back({0, i, 1, {}});
    StreamDesc s;
    s.size = n * n;
    s.chunks.assign(n, ChunkRange{0, n});
    x.streams = {s};
    x.mandatory_features = mandatory::shared_chunks;
    const std::uint64_t data_end = kHeaderSize + kBlockHeaderSize + n;
    EXPECT_TRUE(validate_index(x, kHeaderSize, data_end).has_value());
    x.streams[0].size = n * n - 1;
    EXPECT_FALSE(validate_index(x, kHeaderSize, data_end).has_value());
}

TEST(Format, DerivedStreamDepthIsBounded) {
    Index x = sample_index();
    // Chain derived streams beyond the format limit.
    for (std::uint64_t i = 0; i < limits::max_derived_depth + 1; ++i) {
        StreamDesc s = x.streams.back();
        s.inputs = {x.streams.size() - 1};
        x.streams.push_back(s);
    }
    EXPECT_FALSE(validate_index(x, kHeaderSize, kDataEnd).has_value());
}

TEST(Format, HugeCountsAreRejectedBeforeAllocation) {
    // A blocks section claiming 2^31 blocks in a few bytes must fail fast.
    Writer w;
    w.reserve(64);
    w.u8(1);
    w.varint(0);
    w.varint(0);
    w.str("");
    Writer sec;
    sec.varint(limits::max_blocks);
    w.varint(2ull << 1);
    w.bytes(sec.data());
    auto r = decode_index_body(w.data());
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::corrupt);
}
