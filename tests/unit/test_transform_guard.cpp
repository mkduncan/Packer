// The guard on stream transforms (D-0061): an item goes through its
// transforms only when its parts are estimated smaller than the item as it
// is, under the profile's own block selection; otherwise it is stored as
// it is.
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "test_support.hpp"

#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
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

using packer::testsupport::TempDir;

// Log lines: timestamps, levels, and messages with numbers.
Bytes log_text(std::size_t n) {
    static const char* levels[] = {"INFO", "WARN", "DEBUG", "ERROR"};
    static const char* words[] = {"request", "served",   "cache",   "miss",  "user",  "session",
                                  "opened",  "closed",   "timeout", "retry", "queue", "worker",
                                  "started", "finished", "bytes",   "ms"};
    std::mt19937 g(7);
    std::string s;
    for (std::uint32_t line = 0; s.size() < n; ++line) {
        s += std::format("2026-11-24 12:{:02}:{:02}.{:03} {} ", line / 60 % 60, line % 60, g() % 1000,
                         levels[g() % 4]);
        for (int w = 0, k = 3 + static_cast<int>(g() % 6); w < k; ++w)
            s += std::string(words[g() % 16]) + ' ';
        s += std::format("id={} took={}\n", g() % 100000, g() % 5000);
    }
    s.resize(n);
    return Bytes(s.begin(), s.end());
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

const engine::TransformRecord* top_record(const engine::CreateReport& r, std::string_view method) {
    for (const auto& t : r.transforms)
        if (t.method == method && t.depth == 1)
            return &t;
    return nullptr;
}

} // namespace

// A gzip file of log text that repeats every 96 KiB, beyond DEFLATE's
// 32 KiB window. Balanced's zstd sees the repeats in the inflated text, so
// deflate-rebuild is kept. With LZ4 as the only codec, chunk deduplication
// still finds them, so it is kept too; without deduplication LZ4's 64 KiB
// window does not, and its output would exceed the DEFLATE stream, so the
// file is stored as it is: in the blocks of an archive made with the
// transform turned off (file metadata such as access times may change the
// index by a few bytes between the runs).
TEST(TransformGuard, KeepsATransformOnlyWhenItsPartsAreSmaller) {
    TempDir t;
    const Bytes part = log_text(96u << 10);
    Bytes text;
    for (int i = 0; i < 8; ++i)
        text.insert(text.end(), part.begin(), part.end());
    const Bytes gz = gzip_member(text, 9, "service.log");
    write_file(t / "in/service.log.gz", gz);
    const config::Profile balanced = *config::find_builtin("Balanced");
    config::Profile lz4 = balanced;
    lz4.codecs["zstd"].enabled = false;
    lz4.codecs["lzma2"].enabled = false;
    config::Profile lz4_only = lz4;
    lz4_only.deduplication.enabled = false;
    config::Profile off = lz4_only;
    off.transforms["deflate-rebuild"] = false;
    config::Profile unguarded = lz4_only;
    unguarded.optimization.transform_guard = false;
    auto kept = create(balanced, t / "in", t / "balanced.pkra");
    auto deduped = create(lz4, t / "in", t / "lz4.pkra");
    auto dropped = create(lz4_only, t / "in", t / "lz4-only.pkra");
    auto plain = create(off, t / "in", t / "off.pkra");
    auto forced = create(unguarded, t / "in", t / "unguarded.pkra");
    ASSERT_TRUE(kept) << kept.error().message;
    ASSERT_TRUE(deduped) << deduped.error().message;
    ASSERT_TRUE(dropped) << dropped.error().message;
    ASSERT_TRUE(plain) << plain.error().message;
    ASSERT_TRUE(forced) << forced.error().message;
    const engine::TransformRecord* k = top_record(*kept, "deflate-rebuild");
    const engine::TransformRecord* l = top_record(*deduped, "deflate-rebuild");
    const engine::TransformRecord* d = top_record(*dropped, "deflate-rebuild");
    ASSERT_TRUE(k && l && d);
    EXPECT_TRUE(k->applied) << k->note;
    EXPECT_LT(kept->archive_bytes, gz.size());
    EXPECT_TRUE(l->applied) << l->note;
    EXPECT_LT(deduped->archive_bytes, gz.size());
    EXPECT_FALSE(d->applied);
    EXPECT_NE(d->note.find("not kept: its parts would take about"), std::string::npos) << d->note;
    EXPECT_EQ(dropped->blocks, plain->blocks);
    EXPECT_EQ(dropped->stored_blocks, plain->stored_blocks);
    EXPECT_LE(dropped->archive_bytes, plain->archive_bytes + 16);
    EXPECT_LE(dropped->archive_bytes, gz.size() + 1024);
    // Without the guard the transform is applied, and the archive is larger.
    const engine::TransformRecord* f = top_record(*forced, "deflate-rebuild");
    ASSERT_TRUE(f);
    EXPECT_TRUE(f->applied) << f->note;
    EXPECT_GT(forced->archive_bytes, dropped->archive_bytes);
    for (const char* name : {"balanced.pkra", "lz4.pkra", "lz4-only.pkra", "unguarded.pkra"}) {
        stdfs::remove_all(t / "out");
        engine::ExtractOptions eo;
        eo.archive = t / name;
        eo.destination = t / "out";
        engine::Progress pr;
        auto x = engine::extract_archive(eo, pr);
        ASSERT_TRUE(x) << name << ": " << x.error().message;
        EXPECT_EQ(read_file(t / "out/in/service.log.gz"), gz) << name;
    }
}

// Most of this ZIP file is as small as it gets, and LZ4 alone would store it
// inflated. What repeats lies where the four windows of the small sample look,
// which took the whole for it and made the archive larger (D-0112).
TEST(TransformGuard, ALargeZipFileIsMeasuredOnEightMiB) {
    TempDir t;
    constexpr std::size_t kSize = std::size_t{16} << 20, kNear = std::size_t{400} << 10;
    Bytes raw(kSize);
    std::mt19937 g(3);
    for (auto& b : raw)
        b = static_cast<std::uint8_t>(g() & 0x7F);
    for (std::size_t k = 0; k < 4; ++k) {
        const std::size_t window = std::size_t{256} << 10, at = k * (kSize - window) / 3;
        const std::size_t lo = at < kNear ? 0 : at - kNear, hi = std::min(kSize, at + window + kNear);
        std::fill(raw.begin() + static_cast<std::ptrdiff_t>(lo),
                  raw.begin() + static_cast<std::ptrdiff_t>(hi), std::uint8_t{'x'});
    }
    const Bytes zip = zip_file({{"data.bin", raw}});
    write_file(t / "in/data.zip", zip);
    config::Profile p = *config::find_builtin("Balanced");
    p.codecs["zstd"].enabled = false;
    p.codecs["lzma2"].enabled = false;
    p.deduplication.enabled = false;
    auto made = create(p, t / "in", t / "made.pkra");
    ASSERT_TRUE(made) << made.error().message;
    const engine::TransformRecord* r = top_record(*made, "deflate-rebuild");
    ASSERT_TRUE(r);
    EXPECT_FALSE(r->applied) << r->note;
    EXPECT_NE(r->note.find("not kept: its parts would take about"), std::string::npos) << r->note;
    EXPECT_LE(made->archive_bytes, zip.size() + 4096);
}
