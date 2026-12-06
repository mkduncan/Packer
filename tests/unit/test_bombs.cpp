// Archive bombs (D-0062): inputs that inflate far beyond their size are
// archived within the decomposition budget, every byte a transform inflates
// counts against that budget whether or not it is kept, and an archive that
// would write more than the destination holds, or than a set limit, is
// refused before anything is written.
#include "archive/pipeline.hpp"
#include "archive/writer.hpp"
#include "archive_builders.hpp"
#include "codecs/codecs.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/inspect.hpp"
#include "registry/registry.hpp"
#include "transforms/transforms.hpp"

#include <bzlib.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <libdeflate.h>
#include <random>
#include <string>

using namespace packer;
using namespace packer::testdata;
namespace stdfs = std::filesystem;

namespace {

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

void write_file(const stdfs::path& p, ByteSpan b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ =
            stdfs::temp_directory_path() / ("packer-bombs-" + std::to_string(rd()) + std::to_string(rd()));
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

// Words in lines: DEFLATE stores it in about a fifth of its size.
Bytes text(std::size_t n, unsigned seed) {
    static const char* words[] = {"archive", "block", "stream", "chunk", "index", "entry", "codec", "filter",
                                  "budget",  "limit", "bytes",  "file",  "data",  "check", "write", "read"};
    std::mt19937 g(seed);
    std::string s;
    while (s.size() < n) {
        for (int w = 0, k = 4 + static_cast<int>(g() % 8); w < k; ++w)
            s += std::string(words[g() % 16]) + ' ';
        s += std::to_string(g() % 100000) + '\n';
    }
    s.resize(n);
    return Bytes(s.begin(), s.end());
}

// Zeros with a marker, so each copy differs and none is shared with another.
Bytes zeros(std::size_t n, std::uint32_t marker) {
    Bytes b(n, 0);
    for (int i = 0; i < 4; ++i)
        b[n / 2 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(marker >> (8 * i));
    return b;
}

// A gzip member whose DEFLATE data has a mid-stream Z_SYNC_FLUSH, which
// single-pass encoders do not reproduce.
Bytes foreign_gzip(const Bytes& data) {
    z_stream zs{};
    EXPECT_EQ(deflateInit2(&zs, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY), Z_OK);
    Bytes body(data.size() + data.size() / 16 + 1024);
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
    Bytes g{0x1F, 0x8B, 8, 0, 0, 0, 0, 0, 2, 3};
    g.insert(g.end(), body.begin(), body.end());
    le32(g, crc(data));
    le32(g, static_cast<std::uint32_t>(data.size()));
    return g;
}

Bytes bz2(const Bytes& data) {
    const MethodEntry* e = Registry::instance().find("bzip2");
    auto r = e->block->encode(data, default_params(e->info), {});
    EXPECT_TRUE(r) << r.error().message;
    return r ? *r : Bytes{};
}

// A valid bzip2 stream libbzip2 does not write on its own: a flush ends the
// first block early.
Bytes flushed_bz2(const Bytes& data) {
    bz_stream s{};
    EXPECT_EQ(BZ2_bzCompressInit(&s, 9, 0, 30), BZ_OK);
    Bytes out(data.size() + data.size() / 50 + 1200);
    s.next_out = reinterpret_cast<char*>(out.data());
    s.avail_out = static_cast<unsigned>(out.size());
    const std::size_t half = data.size() / 2;
    s.next_in = const_cast<char*>(reinterpret_cast<const char*>(data.data()));
    s.avail_in = static_cast<unsigned>(half);
    while (BZ2_bzCompress(&s, BZ_FLUSH) == BZ_FLUSH_OK) {
    }
    s.avail_in = static_cast<unsigned>(data.size() - half);
    while (BZ2_bzCompress(&s, BZ_FINISH) == BZ_FINISH_OK) {
    }
    out.resize(out.size() - s.avail_out);
    BZ2_bzCompressEnd(&s);
    return out;
}

Bytes cat(const std::vector<Bytes>& parts) {
    Bytes out;
    for (const auto& p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

Result<engine::CreateReport> create(const config::Profile& p, const stdfs::path& in, const stdfs::path& out) {
    engine::CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = p;
    o.deterministic = true;
    engine::Progress pr;
    return engine::create_archive(o, pr);
}

Result<engine::ExtractReport> extract(const stdfs::path& archive, const stdfs::path& dest,
                                      engine::ExtractOptions o = {}) {
    o.archive = archive;
    o.destination = dest;
    engine::Progress pr;
    return engine::extract_archive(o, pr);
}

std::size_t count(const engine::CreateReport& r, std::string_view method, bool applied) {
    std::size_t n = 0;
    for (const auto& t : r.transforms)
        n += t.method == method && t.applied == applied;
    return n;
}

std::string notes(const engine::CreateReport& r) {
    std::string s;
    for (const auto& t : r.transforms)
        s += std::format("{} {} {}: {}\n", t.part, t.method, t.applied, t.note);
    return s;
}

// The item's file is archived and extracted exactly; the archive takes at
// most `slack` bytes more than the file.
void archives_exactly(const config::Profile& p, const std::string& name, const Bytes& file,
                      std::uint64_t slack, engine::CreateReport* report = nullptr) {
    TempDir t;
    write_file(t / "in" / name.c_str(), file);
    auto c = create(p, t / "in", t / "a.pkra");
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_LE(c->archive_bytes, file.size() + slack) << notes(*c);
    auto x = extract(t / "a.pkra", t / "out");
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(read_file(t / "out/in" / name.c_str()), file);
    if (report)
        *report = std::move(*c);
}

} // namespace

// 256 MiB of zeros in a gzip file of about 256 KiB: inflating it would take
// 1,000 times its size, beyond the 64 times of the decomposition budget, so
// it is stored as it is.
TEST(Bombs, GzipBombIsStoredAsItIs) {
    const Bytes gz = gzip_member(zeros(256u << 20, 1), 9);
    ASSERT_LT(gz.size(), 512u << 10);
    engine::CreateReport r;
    archives_exactly(*config::find_builtin("Maximum"), "zeros.gz", gz, 4096, &r);
    EXPECT_EQ(count(r, "deflate-rebuild", true), 0u) << notes(r);
}

TEST(Bombs, Bzip2BombIsStoredAsItIs) {
    const Bytes bz = bz2(zeros(64u << 20, 2));
    ASSERT_LT(bz.size(), 64u << 10);
    engine::CreateReport r;
    archives_exactly(*config::find_builtin("Maximum"), "zeros.bz2", bz, 4096, &r);
    EXPECT_EQ(count(r, "bzip2-rebuild", true), 0u) << notes(r);
}

// A ZIP of 8 stored ZIP files, each of 8 stored gzip files of 4 MiB of
// zeros (256 MiB in a file of about 290 KiB, like the layers of 42.zip):
// the parts of every level share one budget of 64 times the file, so at
// most 4 of the 64 gzip files are inflated, and the ZIP files after them
// are not separated.
TEST(Bombs, NestedZipBombStaysWithinTheBudget) {
    std::vector<ZipEntry> outer;
    for (std::uint32_t i = 0; i < 8; ++i) {
        std::vector<ZipEntry> inner;
        for (std::uint32_t k = 0; k < 8; ++k)
            inner.push_back({std::format("{}.gz", k), gzip_member(zeros(4u << 20, i * 8 + k), 9), false});
        outer.push_back({std::format("{}.zip", i), zip_file(inner), false});
    }
    const Bytes zip = zip_file(outer);
    ASSERT_LT(zip.size(), 512u << 10);
    config::Profile p = *config::find_builtin("Balanced");
    p.optimization.transform_guard = false; // what the budget allows, not what pays (D-0061)
    engine::CreateReport r;
    archives_exactly(p, "layers.zip", zip, 64u << 10, &r);
    EXPECT_LE(count(r, "deflate-rebuild", true), 4u) << notes(r);
    bool refused = false;
    for (const auto& t : r.transforms)
        refused |= t.note.find("remaining decomposition budget") != std::string::npos;
    EXPECT_TRUE(refused) << notes(r);
}

// Overlapping entries (Fifield's construction): 64 central directory entries
// name one local file, whose 256 KiB of text would be 16 MiB if each entry
// were inflated. The file is scanned in order, so its DEFLATE data is
// inflated once.
TEST(Bombs, OverlappingZipEntriesAreInflatedOnce) {
    const Bytes data = text(256u << 10, 3);
    Bytes zip = zip_file({{"kernel.txt", data, true, 6}});
    const std::size_t eocd = zip.size() - 22, cd = eocd - (46 + 10);
    const Bytes local(zip.begin(), zip.begin() + static_cast<std::ptrdiff_t>(cd));
    const Bytes entry(zip.begin() + static_cast<std::ptrdiff_t>(cd),
                      zip.begin() + static_cast<std::ptrdiff_t>(eocd));
    Bytes central;
    for (int i = 0; i < 64; ++i)
        central.insert(central.end(), entry.begin(), entry.end());
    zip = local;
    zip.insert(zip.end(), central.begin(), central.end());
    le32(zip, 0x06054B50);
    le16(zip, 0);
    le16(zip, 0);
    le16(zip, 64);
    le16(zip, 64);
    le32(zip, static_cast<std::uint32_t>(central.size()));
    le32(zip, static_cast<std::uint32_t>(local.size()));
    le16(zip, 0);
    config::Profile p = *config::find_builtin("Balanced");
    p.optimization.transform_guard = false; // what is inflated, not what pays (D-0061)
    engine::CreateReport r;
    archives_exactly(p, "overlap.zip", zip, 4096, &r);
    ASSERT_EQ(count(r, "deflate-rebuild", true), 1u) << notes(r);
    for (const auto& t : r.transforms)
        if (t.method == "deflate-rebuild" && t.applied) {
            EXPECT_NE(
                t.note.find(std::format("1 DEFLATE stream rebuilt with zlib 1.3.1: {} compressed bytes, {} "
                                        "inflated",
                                        local.size() - 30 - 10, data.size())),
                std::string::npos)
                << t.note;
        }
}

// Streams that inflate but that zlib does not reproduce use the budget too:
// with 4 MiB to spare, three of sixteen 1 MiB streams are inflated after
// the first, and the scan ends at the fourth.
TEST(Bombs, StreamsKeptAsTheyAreUseTheDeflateBudget) {
    std::vector<Bytes> members{gzip_member(text(64u << 10, 4), 6)};
    for (std::uint32_t i = 0; i < 16; ++i)
        members.push_back(foreign_gzip(zeros(1u << 20, i)));
    const Bytes in = cat(members);
    TransformContext ctx;
    ctx.max_expansion = in.size() + (4u << 20);
    auto f = transforms::deflate_rebuild().forward(in, ctx);
    ASSERT_TRUE(f) << f.error().message;
    ASSERT_TRUE(*f);
    EXPECT_NE((*f)->note.find("; 3 streams not reproducible by zlib 1.3.1 kept as is"), std::string::npos)
        << (*f)->note;
}

TEST(Bombs, StreamsKeptAsTheyAreUseTheBzip2Budget) {
    std::vector<Bytes> members{bz2(text(64u << 10, 5))};
    for (std::uint32_t i = 0; i < 16; ++i)
        members.push_back(flushed_bz2(zeros(1u << 20, i)));
    const Bytes in = cat(members);
    TransformContext ctx;
    ctx.max_expansion = in.size() + (4u << 20);
    auto f = Registry::instance().find("bzip2-rebuild")->transform->forward(in, ctx);
    ASSERT_TRUE(f) << f.error().message;
    ASSERT_TRUE(*f);
    EXPECT_NE((*f)->note.find("; 3 streams not reproducible by libbzip2 1.0.8 kept as is"), std::string::npos)
        << (*f)->note;
}

// An archive of a few kilobytes whose 1,024 entries each name one stream of
// 4,096 references to a 64 MiB chunk of zeros: 256 TiB to write. Extraction
// refuses it before anything is written, on free space by default and on a
// set limit without the free-space check; a dry run reports the same.
TEST(Bombs, ReferenceAmplificationIsRefusedBeforeWriting) {
    using namespace packer::archive;
    TempDir t;
    const stdfs::path path = t / "amplified.pkra";
    WriterOptions o;
    o.uuid = std::array<std::uint8_t, 16>{9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
    o.deterministic = true;
    auto w = ArchiveWriter::create(path, o);
    ASSERT_TRUE(w) << w.error().message;
    const Bytes chunk(64u << 20, 0);
    const StageSpec zstd[] = {{&codecs::zstd(), default_params(codecs::zstd().info())}};
    auto eb = encode_block(chunk, zstd, {});
    ASSERT_TRUE(eb) << eb.error().message;
    auto blk = w->add_block(*eb);
    ASSERT_TRUE(blk) << blk.error().message;
    Index& x = w->index();
    x.chunks.push_back({*blk, 0, chunk.size(), Blake3::hash(chunk)});
    StreamDesc s;
    s.size = std::uint64_t{4096} * chunk.size();
    s.chunks.assign(4096, ChunkRange{0, 1});
    x.streams.push_back(s);
    for (int i = 0; i < 1024; ++i) {
        Entry e;
        e.name = std::format("copy-{:04}", i);
        e.size = s.size;
        e.stream = 0;
        e.meta.mtime_ns = 1700000000000000000;
        x.entries.push_back(e);
    }
    ASSERT_TRUE(w->finish());
    const std::uint64_t total = std::uint64_t{1024} * s.size;
    ASSERT_LT(stdfs::file_size(path), 64u << 10);

    auto r = ArchiveReader::open(path);
    ASSERT_TRUE(r) << r.error().message;
    const engine::ArchiveSummary sum = engine::summarize(*r);
    EXPECT_EQ(sum.content_bytes, total);
    EXPECT_NE(engine::summary_to_text(sum).find("times the archive"), std::string::npos);

    const stdfs::path dest = t / "out";
    auto x1 = extract(path, dest);
    ASSERT_FALSE(x1);
    EXPECT_EQ(x1.error().code, ErrorCode::limit_exceeded);
    EXPECT_NE(x1.error().message.find(std::format("would write {} bytes", total)), std::string::npos)
        << x1.error().message;
    EXPECT_NE(x1.error().message.find("free at the destination"), std::string::npos) << x1.error().message;
    EXPECT_FALSE(stdfs::exists(dest));

    engine::ExtractOptions dry;
    dry.dry_run = true;
    auto x2 = extract(path, dest, dry);
    ASSERT_FALSE(x2);
    EXPECT_EQ(x2.error().code, ErrorCode::limit_exceeded);

    engine::ExtractOptions capped;
    capped.check_free_space = false;
    capped.max_output_bytes = 1u << 30;
    auto x3 = extract(path, dest, capped);
    ASSERT_FALSE(x3);
    EXPECT_EQ(x3.error().code, ErrorCode::limit_exceeded);
    EXPECT_NE(x3.error().message.find("more than the output limit of 1073741824 bytes"), std::string::npos)
        << x3.error().message;
    EXPECT_FALSE(stdfs::exists(dest));
}

// The limit counts what this run writes: the selected files and the hard
// links written as copies, not the files the existing-file policy keeps.
TEST(Bombs, OutputLimitCountsWhatTheRunWrites) {
    TempDir t;
    const Bytes a = text(100u << 10, 6), b = text(50u << 10, 7);
    write_file(t / "in/a.txt", a);
    write_file(t / "in/b.txt", b);
    auto c = create(*config::find_builtin("Balanced"), t / "in", t / "a.pkra");
    ASSERT_TRUE(c) << c.error().message;
    const std::uint64_t total = a.size() + b.size();

    engine::ExtractOptions o;
    o.max_output_bytes = total - 1;
    auto refused = extract(t / "a.pkra", t / "out", o);
    ASSERT_FALSE(refused);
    EXPECT_EQ(refused.error().code, ErrorCode::limit_exceeded);
    EXPECT_FALSE(stdfs::exists(t / "out"));

    o.max_output_bytes = total;
    auto done = extract(t / "a.pkra", t / "out", o);
    ASSERT_TRUE(done) << done.error().message;
    EXPECT_EQ(done->planned_bytes, total);
    EXPECT_EQ(read_file(t / "out/in/a.txt"), a);

    // With a.txt in place, skipping existing files leaves only b.txt to write.
    stdfs::remove(t / "out/in/b.txt");
    o.max_output_bytes = b.size();
    o.existing = engine::ExistingPolicy::skip;
    auto rest = extract(t / "a.pkra", t / "out", o);
    ASSERT_TRUE(rest) << rest.error().message;
    EXPECT_EQ(rest->planned_bytes, b.size());
    EXPECT_EQ(read_file(t / "out/in/b.txt"), b);
}
