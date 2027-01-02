// Container decomposition and recursion (D-0033): container-split
// separates TAR members, stored ZIP entries, and nested sub-streams exactly;
// archives decompose containers level by level (ZIP-based documents, tar.gz,
// ZIP in ZIP) within the profile's depth and expansion limits, restore every
// file bit-exactly, and stay deterministic.
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "engine/analyze.hpp"
#include "engine/create.hpp"
#include "engine/decompose.hpp"
#include "engine/extract.hpp"
#include "engine/search_ahead.hpp"
#include "engine/selftest.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "filesystem/metadata.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <mutex>
#include <random>
#include <stop_token>
#include <string>
#include <tuple>

using namespace packer;
using namespace packer::testdata;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() {
    return transforms::container_split();
}

Bytes pattern(std::size_t n, std::uint8_t seed) {
    Bytes b(n);
    std::uint32_t s = seed;
    for (auto& c : b) {
        s = s * 1103515245u + 12345u;
        c = static_cast<std::uint8_t>(s >> 16);
    }
    return b;
}

Bytes text(std::size_t words) {
    static const char* w[] = {"<w:p>", "<w:r>", "<w:t>", "lorem ", "ipsum ", "dolor ", "</w:t>", "</w:r>"};
    Bytes out;
    std::uint32_t s = 7;
    for (std::size_t i = 0; i < words; ++i) {
        s = (s * 1103515245u + 12345u) & 0x7fffffffu;
        const std::string_view v = w[(s >> 16) & 7];
        out.insert(out.end(), v.begin(), v.end());
    }
    return out;
}

Bytes read_file(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

Bytes jpeg() {
    return read_file(stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg/baseline-444.jpg");
}

// An ar archive (static library) of the named members.
Bytes ar_file(const std::vector<std::pair<std::string, Bytes>>& members) {
    std::string out = "!<arch>\n";
    for (const auto& [name, data] : members) {
        out += std::format("{:<16}{:<12}{:<6}{:<6}{:<8}{:<10}`\n", name, 0, 0, 0, 644, data.size());
        out.append(data.begin(), data.end());
        if (data.size() & 1)
            out += '\n';
    }
    return Bytes(out.begin(), out.end());
}

// A COFF object file: an x64 file header, one section header, and `n` bytes
// of compressible section data.
Bytes coff(std::size_t n, std::uint8_t seed) {
    Bytes b(60, 0);
    b[0] = 0x64, b[1] = 0x86, b[2] = 1;
    std::memcpy(b.data() + 20, ".text", 5);
    const Bytes body = pattern(n, seed);
    for (std::size_t i = 0; i < n; ++i)
        b.push_back(body[i] & 7);
    return b;
}

std::optional<TransformOutput> forward(const Bytes& in, std::uint64_t max_expansion = 0) {
    TransformContext ctx;
    ctx.max_expansion = max_expansion;
    auto r = tf().forward(in, ctx);
    EXPECT_TRUE(r) << r.error().message;
    return r ? *r : std::nullopt;
}

Result<Bytes> inverse(const std::vector<Bytes>& parts, const Bytes& params, std::uint64_t size) {
    const std::vector<ByteSpan> spans(parts.begin(), parts.end());
    return tf().inverse(spans, params, size, {});
}

} // namespace

TEST(ContainerSplit, IsRegisteredAsAStableTransform) {
    const auto& i = tf().info();
    EXPECT_EQ(i.key, "container-split");
    EXPECT_EQ(i.kind, MethodKind::transform);
    EXPECT_TRUE(i.stable_public_format);
    EXPECT_TRUE(i.safe_for_untrusted);
    EXPECT_FALSE(i.pinned_encoder);
}

TEST(ContainerSplit, TarMembersAreSeparatedAndRestored) {
    const Bytes a = pattern(1000, 1), b = pattern(600, 2);
    const Bytes tar = tar_file({{"a.bin", a}, {"tiny", pattern(10, 3)}, {"dir/", {}, '5'}, {"b.bin", b}});
    const auto l = transforms::container_layout(tar);
    ASSERT_TRUE(l);
    EXPECT_EQ(l->kind, "TAR");
    // Members below 64 bytes and directories stay in the skeleton.
    ASSERT_EQ(l->pieces.size(), 2u);
    EXPECT_EQ(l->pieces[0].offset, 512u);
    EXPECT_EQ(l->pieces[0].length, 1000u);
    EXPECT_EQ(l->pieces[1].offset, 3584u);
    EXPECT_EQ(l->pieces[1].length, 600u);
    EXPECT_FALSE(l->deflated_entries);

    const auto out = forward(tar);
    ASSERT_TRUE(out);
    ASSERT_EQ(out->parts.size(), 3u);
    EXPECT_EQ(out->parts[0].size(), tar.size() - 1600);
    EXPECT_EQ(out->parts[1], a);
    EXPECT_EQ(out->parts[2], b);
    EXPECT_EQ(out->note, "TAR: 2 pieces separated (1600 bytes), skeleton " +
                             std::to_string(tar.size() - 1600) + " bytes");
    auto back = inverse(out->parts, out->params, tar.size());
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, tar);
}

TEST(ContainerSplit, StoredZipEntriesAreFoundBehindAStub) {
    const Bytes stored = pattern(500, 4);
    const Bytes zip = zip_file({{"s.bin", stored, false}, {"d.txt", text(3000), true}});
    const auto l = transforms::container_layout(zip);
    ASSERT_TRUE(l);
    EXPECT_EQ(l->kind, "ZIP");
    ASSERT_EQ(l->pieces.size(), 1u);
    EXPECT_EQ(l->pieces[0].offset, 30u + 5u);
    EXPECT_EQ(l->pieces[0].length, 500u);
    EXPECT_TRUE(l->deflated_entries);

    // A self-extracting stub before the archive shifts every entry.
    Bytes sfx;
    sfx.reserve(700 + zip.size());
    sfx.assign(700, 'M');
    sfx.insert(sfx.end(), zip.begin(), zip.end());
    const auto s = transforms::container_layout(sfx);
    ASSERT_TRUE(s);
    ASSERT_EQ(s->pieces.size(), 1u);
    EXPECT_EQ(s->pieces[0].offset, 700u + 35u);
    const auto out = forward(sfx);
    ASSERT_TRUE(out);
    EXPECT_EQ(out->parts[1], stored);
    auto back = inverse(out->parts, out->params, sfx.size());
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, sfx);
}

TEST(ContainerSplit, ArMembersAreSeparatedForSharing) {
    Bytes import(600, 0);
    import[2] = 0xFF, import[3] = 0xFF;
    const Bytes a = coff(941, 1), b = coff(700, 2);
    const Bytes lib = ar_file({{"/", pattern(100, 3)},
                               {"//", pattern(30, 4)},
                               {"a.obj/", a},
                               {"x.dll/", import},
                               {"small.obj/", coff(100, 5)},
                               {"/12", b}});
    const auto l = transforms::container_layout(lib);
    ASSERT_TRUE(l);
    EXPECT_EQ(l->kind, "ar");
    EXPECT_TRUE(l->for_deduplication);
    // The linker's tables, the import descriptor, and members under 512
    // bytes stay in the skeleton; the odd-sized member's padding too.
    ASSERT_EQ(l->pieces.size(), 2u);
    EXPECT_EQ(l->pieces[0].offset, 8u + 160 + 90 + 60);
    EXPECT_EQ(l->pieces[0].length, a.size());
    EXPECT_EQ(l->pieces[1].length, b.size());
    EXPECT_EQ(l->pieces[1].offset, lib.size() - b.size());

    const auto out = forward(lib);
    ASSERT_TRUE(out);
    ASSERT_EQ(out->parts.size(), 3u);
    EXPECT_EQ(out->parts[1], a);
    EXPECT_EQ(out->parts[2], b);
    auto back = inverse(out->parts, out->params, lib.size());
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, lib);

    // A damaged header ends the walk; the members before it remain pieces.
    Bytes cut = lib;
    cut[8 + 160 + 90 + 60 + a.size() + 1 + 58] = 'x';
    const auto c = transforms::container_layout(cut);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->pieces.size(), 1u);
    const std::string_view magic = "!<arch>\n";
    EXPECT_FALSE(transforms::container_layout(Bytes(magic.begin(), magic.end())));
}

TEST(ContainerSplit, CallerPiecesAreSeparatedExactly) {
    const Bytes in = pattern(5000, 5);
    const transforms::Piece pieces[] = {{0, 100}, {100, 900}, {4000, 1000}};
    auto out = transforms::container_split_output(in, pieces);
    ASSERT_TRUE(out) << out.error().message;
    ASSERT_EQ(out->parts.size(), 4u);
    EXPECT_EQ(out->parts[0], Bytes(in.begin() + 1000, in.begin() + 4000));
    auto back = inverse(out->parts, out->params, in.size());
    ASSERT_TRUE(back) << back.error().message;
    EXPECT_EQ(*back, in);
    // Overlapping, out-of-range, or no pieces are refused.
    const transforms::Piece overlap[] = {{0, 100}, {50, 100}};
    EXPECT_FALSE(transforms::container_split_output(in, overlap));
    const transforms::Piece beyond[] = {{4900, 200}};
    EXPECT_FALSE(transforms::container_split_output(in, beyond));
    EXPECT_FALSE(transforms::container_split_output(in, {}));
}

TEST(ContainerSplit, OtherInputsAreLeftAlone) {
    // Not a container, a ZIP without stored entries, an empty TAR, or more
    // than the expansion budget allows.
    EXPECT_FALSE(forward(text(2000)));
    EXPECT_FALSE(forward(zip_file({{"d.txt", text(3000), true}})));
    EXPECT_FALSE(forward(tar_file({})));
    const Bytes tar = tar_file({{"a.bin", pattern(1000, 1)}});
    EXPECT_FALSE(forward(tar, tar.size() - 1));
    EXPECT_TRUE(forward(tar, tar.size()));
    // A ZIP64 end record is not followed.
    Bytes zip = zip_file({{"s.bin", pattern(500, 4), false}});
    for (std::size_t i = zip.size() - 6; i < zip.size() - 2; ++i)
        zip[i] = 0xFF;
    EXPECT_FALSE(transforms::container_layout(zip));
}

TEST(ContainerSplit, InverseRejectsMalformedInput) {
    const Bytes tar = tar_file({{"a.bin", pattern(1000, 1)}, {"b.bin", pattern(600, 2)}});
    const auto out = forward(tar);
    ASSERT_TRUE(out);
    ASSERT_TRUE(inverse(out->parts, out->params, tar.size()));
    // Recorded size.
    EXPECT_FALSE(inverse(out->parts, out->params, tar.size() - 1));
    EXPECT_FALSE(inverse(out->parts, out->params, tar.size() + 1));
    // Part count.
    std::vector<Bytes> fewer(out->parts.begin(), out->parts.end() - 1);
    EXPECT_FALSE(inverse(fewer, out->params, tar.size() - 600));
    // Parameters: no pieces, trailing bytes, a gap beyond the skeleton, truncated.
    EXPECT_FALSE(inverse({out->parts[0]}, Bytes{0}, out->parts[0].size()));
    Bytes trailing = out->params;
    trailing.push_back(0);
    EXPECT_FALSE(inverse(out->parts, trailing, tar.size()));
    Bytes far{2};
    far.push_back(0x80);
    far.push_back(0x80);
    far.push_back(0x04); // 65536 > skeleton size
    far.push_back(0);
    auto r = inverse(out->parts, far, tar.size());
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::corrupt);
    EXPECT_FALSE(inverse(out->parts, Bytes(out->params.begin(), out->params.end() - 1), tar.size()));
    EXPECT_FALSE(inverse(out->parts, {}, tar.size()));
}

// ---- Archives ---------------------------------------------------------------

namespace {

using packer::testsupport::TempDir;

void put(const stdfs::path& p, const Bytes& b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary)
        .write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

// These tests check how decomposition works, on inputs too small for the
// transforms to pay; the guard (D-0061, test_transform_guard.cpp) would keep
// them as they are, so it is turned off.
config::Profile builtin(std::string_view name) {
    config::Profile p = *config::find_builtin(name);
    p.optimization.transform_guard = false;
    return p;
}

// A word-processing document: deflated XML parts and a deflated JPEG.
Bytes docx() {
    return zip_file({{"[Content_Types].xml", text(400), true},
                     {"word/document.xml", text(6000), true},
                     {"word/media/image1.jpeg", jpeg(), true}});
}

Bytes tar_gz() {
    return gzip_member(tar_file({{"photo.jpg", jpeg()}, {"notes.txt", text(5000)}}), 6, "bundle.tar");
}

Bytes stored_jpeg_zip() {
    return zip_file({{"photo.jpg", jpeg(), false}, {"readme.txt", text(5000), true}});
}

Bytes zip_in_zip() {
    const Bytes inner = zip_file({{"photo.jpg", jpeg(), false}, {"a.txt", text(50), false}});
    return zip_file({{"inner.zip", inner, false}, {"b.txt", text(5000), true}});
}

Result<engine::CreateReport> create(const config::Profile& p, const stdfs::path& in, const stdfs::path& out,
                                    unsigned threads = 0, bool deterministic = true) {
    engine::CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = p;
    o.threads = threads;
    o.deterministic = deterministic;
    engine::Progress pr;
    return engine::create_archive(o, pr);
}

using Step = std::tuple<std::string, std::string, std::uint32_t>; // method, part, depth

std::vector<Step> applied(const engine::CreateReport& r) {
    std::vector<Step> v;
    for (const auto& t : r.transforms)
        if (t.applied)
            v.emplace_back(t.method, t.part, t.depth);
    return v;
}

std::string notes(const engine::CreateReport& r) {
    std::string s;
    for (const auto& t : r.transforms)
        s += std::format("{} [{}] d{} {}: {}\n", t.method, t.part, t.depth, t.applied ? "applied" : "-",
                         t.note);
    return s;
}

std::uint32_t max_depth(const stdfs::path& archive) {
    auto r = archive::ArchiveReader::open(archive);
    EXPECT_TRUE(r) << r.error().message;
    std::uint32_t d = 0;
    if (r)
        for (std::uint64_t i = 0; i < r->index().streams.size(); ++i)
            d = std::max(d, r->graph().depth(i));
    return d;
}

// Verifies the archive and checks that extraction restores `in` exactly.
void restores(const stdfs::path& archive, const stdfs::path& in, const stdfs::path& out) {
    engine::Progress pr;
    auto v = engine::verify_archive(archive, {}, pr);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->problems.empty());
    engine::ExtractOptions eo;
    eo.archive = archive;
    eo.destination = out;
    auto x = engine::extract_archive(eo, pr);
    ASSERT_TRUE(x) << x.error().message;
    for (const auto& e : stdfs::recursive_directory_iterator(in)) {
        if (!e.is_regular_file())
            continue;
        const auto rel = stdfs::relative(e.path(), in.parent_path());
        EXPECT_EQ(read_file(out / rel), read_file(e.path())) << rel.string();
    }
}

// One file through the Balanced profile (optionally changed): the steps
// applied, the archive restoring it, and the deepest derived stream.
struct Run {
    engine::CreateReport report;
    std::uint32_t depth = 0;
};

std::optional<Run> run(const char* name, const Bytes& file, const config::Profile& p = builtin("Balanced")) {
    TempDir t;
    put(t / "in" / name, file);
    auto c = create(p, t / "in", t / "x.pkra");
    EXPECT_TRUE(c) << c.error().message;
    if (!c)
        return std::nullopt;
    restores(t / "x.pkra", t / "in", t / "out");
    return Run{std::move(*c), max_depth(t / "x.pkra")};
}

} // namespace

TEST(Decomposition, DocumentImageIsReachedThroughTheDeflateData) {
    // The document's entries are inflated (deflate-rebuild); the inflated
    // data is split at the entry boundaries around the image (container-split),
    // and the image is repacked (jpeg-brunsli), three levels deep.
    const auto r = run("report.docx", docx());
    ASSERT_TRUE(r);
    EXPECT_EQ(applied(r->report),
              (std::vector<Step>{
                  {"deflate-rebuild", "", 1}, {"container-split", "2", 2}, {"jpeg-brunsli", "2/2", 3}}))
        << notes(r->report);
    EXPECT_EQ(r->depth, 3u);
    for (const auto& t : r->report.transforms) {
        if (t.method == "container-split" && t.applied) {
            EXPECT_TRUE(t.note.starts_with("nested streams: 1 piece separated")) << t.note;
        }
        if (!t.applied) {
            EXPECT_EQ(t.note, "not applied: the ZIP holds no stored members to separate");
        }
    }
}

TEST(Decomposition, TarInsideGzipIsSplitAfterInflating) {
    const auto r = run("bundle.tar.gz", tar_gz());
    ASSERT_TRUE(r);
    EXPECT_EQ(applied(r->report),
              (std::vector<Step>{
                  {"deflate-rebuild", "", 1}, {"container-split", "2", 2}, {"jpeg-brunsli", "2/2", 3}}))
        << notes(r->report);
    EXPECT_EQ(r->depth, 3u);
}

TEST(Decomposition, StoredZipEntriesAreSeparatedAndTheSkeletonRebuilt) {
    // The stored image is separated and repacked; the skeleton keeps the
    // deflated text entry, which deflate-rebuild then inflates.
    const auto r = run("photos.zip", stored_jpeg_zip());
    ASSERT_TRUE(r);
    EXPECT_EQ(applied(r->report),
              (std::vector<Step>{
                  {"container-split", "", 1}, {"deflate-rebuild", "1", 2}, {"jpeg-brunsli", "2", 2}}))
        << notes(r->report);
    EXPECT_EQ(r->depth, 2u);
}

TEST(Decomposition, ZipInsideZipIsDecomposedLevelByLevel) {
    const auto r = run("outer.zip", zip_in_zip());
    ASSERT_TRUE(r);
    EXPECT_EQ(applied(r->report), (std::vector<Step>{{"container-split", "", 1},
                                                     {"deflate-rebuild", "1", 2},
                                                     {"container-split", "2", 2},
                                                     {"jpeg-brunsli", "2/2", 3}}))
        << notes(r->report);
    EXPECT_EQ(r->depth, 3u);
}

TEST(Decomposition, PlainContainersAreStoredAsBefore) {
    // Nothing inside has a transformation to try: no split.
    const auto tar = run("plain.tar", tar_file({{"a.txt", text(3000)}, {"b.bin", pattern(4000, 9)}}));
    ASSERT_TRUE(tar);
    EXPECT_TRUE(applied(tar->report).empty()) << notes(tar->report);
    ASSERT_EQ(tar->report.transforms.size(), 1u);
    EXPECT_EQ(tar->report.transforms[0].note,
              "not applied: none of the 2 TAR pieces has a transformation to try");
    EXPECT_EQ(tar->depth, 0u);
}

TEST(Decomposition, LibraryMembersShareTheObjectFilesStream) {
    // A static library and the object files it was built from: each member
    // is stored once, in the object lane, whatever the depth limit.
    const Bytes a = coff(20000, 6), b = coff(30001, 7);
    config::Profile p = builtin("Balanced");
    p.resources.max_nesting_depth = 1;
    TempDir t;
    put(t / "in/a.obj", a);
    put(t / "in/b.obj", b);
    put(t / "in/lib/x.lib", ar_file({{"/", pattern(400, 8)}, {"a.obj/", a}, {"b.obj/", b}}));
    auto c = create(p, t / "in", t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_EQ(applied(*c), (std::vector<Step>{{"container-split", "", 1}})) << notes(*c);
    EXPECT_EQ(c->dedup.shared_streams, 2u);
    EXPECT_EQ(c->dedup.shared_stream_bytes, a.size() + b.size());
    for (const auto& d : c->decisions)
        EXPECT_EQ(d.lane, "object");
    restores(t / "x.pkra", t / "in", t / "out");
}

TEST(Decomposition, DepthLimitEndsTheDescent) {
    config::Profile p = builtin("Balanced");
    p.resources.max_nesting_depth = 1;
    auto one = run("report.docx", docx(), p);
    ASSERT_TRUE(one);
    EXPECT_EQ(applied(one->report), (std::vector<Step>{{"deflate-rebuild", "", 1}})) << notes(one->report);
    EXPECT_EQ(one->depth, 1u);
    // Two levels: the inflated data could be split, but its pieces could not
    // be transformed, so it is not.
    p.resources.max_nesting_depth = 2;
    auto two = run("report.docx", docx(), p);
    ASSERT_TRUE(two);
    EXPECT_EQ(applied(two->report), (std::vector<Step>{{"deflate-rebuild", "", 1}})) << notes(two->report);
    p.resources.max_nesting_depth = 3;
    auto three = run("report.docx", docx(), p);
    ASSERT_TRUE(three);
    EXPECT_EQ(applied(three->report).size(), 3u) << notes(three->report);
    // A stored-member ZIP at depth 1: the split would leave no level for the image.
    p.resources.max_nesting_depth = 1;
    auto zip = run("photos.zip", stored_jpeg_zip(), p);
    ASSERT_TRUE(zip);
    EXPECT_EQ(
        zip->report.transforms.front().note,
        "not applied: the nesting depth limit (resources.max_nesting_depth) leaves no level to transform its "
        "pieces")
        << notes(zip->report);
}

// Depth rules limit nested processing per format (e.g. the
// archives of untrusted inputs), wherever the format is found.
TEST(Decomposition, FormatRulesLimitNestedProcessingPerType) {
    config::Profile p = builtin("Balanced");
    p.format_rules = {{"type:zip", "no_transforms"}};
    auto none = run("outer.zip", zip_in_zip(), p);
    ASSERT_TRUE(none);
    EXPECT_TRUE(applied(none->report).empty()) << notes(none->report);
    EXPECT_EQ(none->depth, 0u);
    // Two levels below any ZIP: the inner ZIP's image (three levels deep
    // without the rule) is not reached.
    p.format_rules = {{"type:zip", "depth:2"}};
    auto two = run("outer.zip", zip_in_zip(), p);
    ASSERT_TRUE(two);
    EXPECT_GE(two->depth, 1u) << notes(two->report);
    EXPECT_LE(two->depth, 2u) << notes(two->report);
    for (const auto& s : applied(two->report))
        EXPECT_NE(std::get<0>(s), "jpeg-brunsli") << notes(two->report);
}

TEST(Decomposition, BudgetCountsThePartsOfEveryLevel) {
    // With parts limited to the item's own size, the split uses the whole
    // budget and nothing below it is tried.
    config::Profile p = builtin("Balanced");
    p.resources.max_expansion_ratio = 1;
    auto r = run("photos.zip", stored_jpeg_zip(), p);
    ASSERT_TRUE(r);
    EXPECT_EQ(applied(r->report), (std::vector<Step>{{"container-split", "", 1}})) << notes(r->report);
    std::size_t refused = 0;
    for (const auto& t : r->report.transforms)
        if (!t.applied) {
            EXPECT_NE(t.note.find("decomposition budget is used up"), std::string::npos) << t.note;
            ++refused;
        }
    EXPECT_EQ(refused, 2u) << notes(r->report);
}

TEST(Decomposition, NestedArchivesAreDeterministic) {
    TempDir t;
    put(t / "in/report.docx", docx());
    put(t / "in/bundle.tar.gz", tar_gz());
    put(t / "in/photos.zip", stored_jpeg_zip());
    put(t / "in/outer.zip", zip_in_zip());
    config::Profile p = builtin("Balanced");
    // Deterministic runs ignore the per-item deadline.
    p.resources.item_deadline_seconds = 1;
    auto one = create(p, t / "in", t / "one.pkra", 1);
    auto many = create(p, t / "in", t / "many.pkra", 4);
    ASSERT_TRUE(one) << one.error().message;
    ASSERT_TRUE(many) << many.error().message;
    // 13 steps without deduplication; the JPEG embedded in three of the
    // inputs is decomposed once and its later copies share it (D-0034).
    EXPECT_EQ(applied(*one).size(), 10u) << notes(*one);
    EXPECT_EQ(read_file(t / "one.pkra"), read_file(t / "many.pkra"));
    restores(t / "one.pkra", t / "in", t / "out");
}

void pin_tree_times(const stdfs::path& root) {
    archive::Metadata m;
    m.mtime_ns = 1704067200'000'000'000LL;
    m.btime_ns = 1704067200'000'000'000LL;
    const fs::RestorePolicy policy{
        .timestamps = true, .attributes = false, .security = false, .special_bits = false};
    std::vector<stdfs::path> files;
    std::vector<stdfs::path> dirs;
    for (const auto& entry : stdfs::recursive_directory_iterator(root)) {
        if (entry.is_directory())
            dirs.push_back(entry.path());
        else if (entry.is_regular_file())
            files.push_back(entry.path());
    }
    for (const auto& p : files)
        (void)fs::apply_metadata(p, m, archive::EntryType::file, policy);
    // Apply directory timestamps bottom-up so child updates do not alter them.
    std::sort(dirs.begin(), dirs.end(), [](const stdfs::path& a, const stdfs::path& b) {
        return a.native().size() > b.native().size();
    });
    for (const auto& p : dirs)
        (void)fs::apply_metadata(p, m, archive::EntryType::directory, policy);
    (void)fs::apply_metadata(root, m, archive::EntryType::directory, policy);
}

TEST(Decomposition, AnalyzeEstimatesTheDecomposedArchive) {
    // analyze decomposes candidate streams as create does, so a sample budget
    // covering everything gives an estimate of the real archive.
    TempDir t;
    put(t / "in/report.docx", docx());
    put(t / "in/bundle.tar.gz", tar_gz());
    put(t / "in/photos.zip", stored_jpeg_zip());
    put(t / "in/outer.zip", zip_in_zip());
    pin_tree_times(t / "in");
    const config::Profile p = builtin("Balanced");
    engine::AnalyzeOptions o;
    o.inputs = {t / "in"};
    o.profiles = {p};
    o.sample_budget = 32ull << 20;
    engine::Progress pr;
    auto a = engine::analyze_inputs(o, pr);
    ASSERT_TRUE(a) << a.error().message;
    ASSERT_EQ(a->estimates.size(), 1u);
    const auto& e = a->estimates[0];
    EXPECT_NE(e.basis.find("4 streams"), std::string::npos) << e.basis;
    EXPECT_NE(e.basis.find("estimated after their stream transform"), std::string::npos) << e.basis;
    // analyze_inputs models standard (non-deterministic) creation with timestamps preserved;
    // deterministic mode omits filesystem timestamps per D-0088.
    auto c = create(p, t / "in", t / "x.pkra", 0, false);
    ASSERT_TRUE(c) << c.error().message;
    engine::Progress pr2;
    auto a2 = engine::analyze_inputs(o, pr2);
    ASSERT_TRUE(a2) << a2.error().message;
    ASSERT_EQ(a2->estimates.size(), 1u);
    EXPECT_EQ(a2->estimates[0].size_low, e.size_low);
    EXPECT_EQ(a2->estimates[0].size_expected, e.size_expected);
    EXPECT_EQ(a2->estimates[0].size_high, e.size_high);
    EXPECT_LE(e.size_low, c->archive_bytes);
    EXPECT_GE(e.size_high, c->archive_bytes);
    EXPECT_LT(std::abs(static_cast<double>(e.size_expected) - static_cast<double>(c->archive_bytes)), 512.0)
        << e.size_expected << " vs " << c->archive_bytes;

    // Second fixed fixture: 4 decomposed containers sharing the identical inner
    // JPEG stream alongside 24 small files routed to distinct solid groups via
    // format rules (each producing its own exact-lane BlockDesc). Without
    // modeling exact-lane BlockDescs (and shared derived streams) inside
    // fixed_overhead(), size_low overshoots archive_bytes on every run.
    const Bytes jpg = jpeg();
    for (int i = 0; i < 2; ++i) {
        put(t / "in2" / std::format("s_{}.zip", i),
            zip_file({{"photo.jpg", jpg, false}, {"note.txt", text(160 + 15 * i), true}}));
        put(t / "in2" / std::format("n_{}.zip", i),
            zip_file({{"inner.zip", zip_file({{"photo.jpg", jpg, false}, {"tag.txt", text(40 + i), false}}),
                       false},
                      {"body.txt", text(180 + 15 * i), true}}));
    }
    config::Profile p2 = builtin("Balanced");
    for (int i = 0; i < 24; ++i) {
        put(t / "in2" / std::format("f_{}.dat", i), pattern(256, static_cast<std::uint8_t>(10 + i)));
        p2.format_rules.push_back({std::format("f_{}.dat", i), std::format("solid:g{}", i), 0, {}});
    }
    pin_tree_times(t / "in2");

    fs::ScanOptions scan2;
    scan2.capture_security = false;
    scan2.capture_ownership = false;
    scan2.capture_xattrs = false;
    engine::AnalyzeOptions o2;
    o2.inputs = {t / "in2"};
    o2.profiles = {p2};
    o2.scan = scan2;
    o2.sample_budget = 32ull << 20;
    engine::Progress pr_a;
    auto a_m = engine::analyze_inputs(o2, pr_a);
    ASSERT_TRUE(a_m) << a_m.error().message;
    ASSERT_EQ(a_m->estimates.size(), 1u);
    const auto& e2 = a_m->estimates[0];
    engine::CreateOptions co2;
    co2.inputs = {t / "in2"};
    co2.output = t / "x2.pkra";
    co2.profile = p2;
    co2.scan = scan2;
    co2.deterministic = false;
    engine::Progress pr_c;
    auto c2 = engine::create_archive(co2, pr_c);
    ASSERT_TRUE(c2) << c2.error().message;
    engine::Progress pr_a2;
    auto a_m2 = engine::analyze_inputs(o2, pr_a2);
    ASSERT_TRUE(a_m2) << a_m2.error().message;
    ASSERT_EQ(a_m2->estimates.size(), 1u);
    EXPECT_EQ(a_m2->estimates[0].size_low, e2.size_low);
    EXPECT_EQ(a_m2->estimates[0].size_expected, e2.size_expected);
    EXPECT_EQ(a_m2->estimates[0].size_high, e2.size_high);
    EXPECT_LE(e2.size_low, c2->archive_bytes) << e2.size_low << " vs " << c2->archive_bytes;
    EXPECT_GE(e2.size_high, c2->archive_bytes) << e2.size_high << " vs " << c2->archive_bytes;
    EXPECT_LT(std::abs(static_cast<double>(e2.size_expected) - static_cast<double>(c2->archive_bytes)), 512.0)
        << e2.size_expected << " vs " << c2->archive_bytes;
}

// ---- Expanded container formats & ImageFilter -------------------------------

namespace {

void put_le16_b(Bytes& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
}
void put_le32_b(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_le64_b(Bytes& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void put_both16(Bytes& b, std::uint16_t v) {
    put_le16_b(b, v);
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v));
}
void put_both32(Bytes& b, std::uint32_t v) {
    put_le32_b(b, v);
    for (int i = 3; i >= 0; --i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}

Bytes make_bmp(std::uint32_t w, std::uint32_t h, std::uint16_t bpp, bool noisy = false) {
    const std::uint32_t ch = bpp / 8;
    const std::uint32_t rb = w * ch, stride = (rb + 3) & ~3u;
    const std::uint32_t pal = bpp == 8 ? 1024u : 0u;
    Bytes out{'B', 'M'};
    put_le32_b(out, 54 + pal + stride * h);
    put_le32_b(out, 0);
    put_le32_b(out, 54 + pal);
    put_le32_b(out, 40);
    put_le32_b(out, w);
    put_le32_b(out, h);
    put_le16_b(out, 1);
    put_le16_b(out, bpp);
    put_le32_b(out, 0);
    put_le32_b(out, stride * h);
    put_le32_b(out, 2835);
    put_le32_b(out, 2835);
    put_le32_b(out, bpp == 8 ? 256 : 0);
    put_le32_b(out, 0);
    for (std::uint32_t i = 0; i < pal / 4; ++i) {
        out.insert(out.end(), {static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(i),
                               static_cast<std::uint8_t>(i), 0});
    }
    std::uint32_t rng = 99991;
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            for (std::uint32_t c = 0; c < ch; ++c) {
                rng = rng * 1664525u + 1013904223u;
                const std::uint8_t v =
                    noisy ? static_cast<std::uint8_t>(rng >> 24)
                          : static_cast<std::uint8_t>(25 * c + 4 * x + 3 * y + ((rng >> 24) & 3));
                out.push_back(v);
            }
        }
        for (std::uint32_t p = rb; p < stride; ++p)
            out.push_back(static_cast<std::uint8_t>(0xD0u + y + p));
    }
    return out;
}

Bytes make_tga(std::uint16_t w, std::uint16_t h, std::uint8_t bpp, bool v2_footer) {
    const std::uint32_t ch = bpp / 8;
    Bytes out(18, 0);
    out[2] = bpp == 8 ? 3 : 2;
    out[12] = static_cast<std::uint8_t>(w);
    out[13] = static_cast<std::uint8_t>(w >> 8);
    out[14] = static_cast<std::uint8_t>(h);
    out[15] = static_cast<std::uint8_t>(h >> 8);
    out[16] = bpp;
    out[17] = bpp == 32 ? 8 : 0;
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x)
            for (std::uint32_t c = 0; c < ch; ++c)
                out.push_back(static_cast<std::uint8_t>(20 * c + 3 * x + 5 * y));
    if (v2_footer) {
        out.insert(out.end(), 8, 0);
        const std::string_view sig = "TRUEVISION-XFILE.";
        out.insert(out.end(), sig.begin(), sig.end());
        out.push_back(0);
    }
    return out;
}

Bytes make_pnm(bool color, std::uint32_t w, std::uint32_t h) {
    const std::string hdr = std::format("{}\n# comment line\n{} {}\n255\n", color ? "P6" : "P5", w, h);
    Bytes out(hdr.begin(), hdr.end());
    const std::uint32_t ch = color ? 3u : 1u;
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x)
            for (std::uint32_t c = 0; c < ch; ++c)
                out.push_back(static_cast<std::uint8_t>(15 * c + 5 * x + 4 * y));
    return out;
}

Bytes make_cpio(const char* magic, const std::vector<std::pair<std::string, Bytes>>& files) {
    std::string out;
    std::uint32_t ino = 1;
    auto entry = [&](std::string_view name, ByteSpan data, std::uint32_t mode) {
        out += std::format("{}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}{:08X}",
                           magic, ino++, mode, 0u, 0u, 1u, 0u, static_cast<std::uint32_t>(data.size()), 0u,
                           0u, 0u, 0u, static_cast<std::uint32_t>(name.size() + 1), 0u);
        out.append(name.data(), name.size());
        out.push_back('\0');
        while (out.size() & 3)
            out.push_back('\0');
        out.append(reinterpret_cast<const char*>(data.data()), data.size());
        while (out.size() & 3)
            out.push_back('\0');
    };
    for (const auto& [name, data] : files)
        entry(name, data, 0100644u);
    entry("TRAILER!!!", {}, 0);
    return Bytes(out.begin(), out.end());
}

} // namespace

TEST(ImageFilter, DecorrelatesBmpTgaAndPnmRastersBitExactly) {
    const MethodEntry* e = Registry::instance().find("image-filter");
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->info.id, method_id::image_filter);
    EXPECT_EQ(e->info.version, 2);
    EXPECT_TRUE(e->info.stable_public_format);
    EXPECT_FALSE(e->info.pinned_encoder);

    const StreamTransform& img_tf = transforms::image_filter();
    for (const Bytes& img :
         {make_bmp(33, 24, 24), make_bmp(32, 24, 32), make_bmp(35, 24, 8), make_tga(32, 24, 24, false),
          make_tga(32, 24, 32, true), make_pnm(false, 32, 24), make_pnm(true, 32, 24)}) {
        auto f = img_tf.forward(img, {});
        ASSERT_TRUE(f) << f.error().message;
        ASSERT_TRUE(*f);
        std::vector<ByteSpan> spans((*f)->parts.begin(), (*f)->parts.end());
        auto back = img_tf.inverse(spans, (*f)->params, img.size(), {});
        ASSERT_TRUE(back) << back.error().message;
        EXPECT_EQ(*back, img);
    }

    // Incompressible noise raster is left untouched.
    const Bytes noisy = make_bmp(32, 24, 24, true);
    auto nf = img_tf.forward(noisy, {});
    ASSERT_TRUE(nf);
    EXPECT_FALSE(*nf);

    // Malformed inverse inputs are rejected cleanly.
    const Bytes good_bmp = make_bmp(25, 16, 24);
    auto gf = img_tf.forward(good_bmp, {});
    ASSERT_TRUE(gf && *gf);
    std::vector<ByteSpan> good_spans((*gf)->parts.begin(), (*gf)->parts.end());
    EXPECT_FALSE(img_tf.inverse(good_spans, (*gf)->params, good_bmp.size() + 1, {}));
    Bytes bad_p = (*gf)->params;
    bad_p.back() = 99; // invalid predictor
    EXPECT_FALSE(img_tf.inverse(good_spans, bad_p, good_bmp.size(), {}));

    // End-to-end archive creation and extraction of BMP, TGA, and PPM files.
    TempDir t;
    const Bytes bmp = make_bmp(65, 48, 24);
    const Bytes tga = make_tga(64, 48, 24, true);
    const Bytes ppm = make_pnm(true, 64, 48);
    put(t / "in/sprite.bmp", bmp);
    put(t / "in/hud.tga", tga);
    put(t / "in/tex.ppm", ppm);
    config::Profile p = builtin("Maximum");
    auto cr = create(p, t / "in", t / "img.pkra");
    ASSERT_TRUE(cr) << cr.error().message;
    std::size_t count = 0;
    for (const auto& x : cr->transforms)
        if (x.method == "image-filter" && x.applied)
            ++count;
    EXPECT_EQ(count, 3u) << notes(*cr);
    restores(t / "img.pkra", t / "in", t / "out");
}

TEST(ContainerSplit, Zip64PaxTarCpioIsoPakWadAndPckSplitAndRestoreBitExactly) {
    const Bytes a = jpeg();
    const Bytes b = pattern(900, 17);

    // 1. Valid ZIP64 container (0x06064B50 record + 0x07064B50 locator + 0x0001 extra fields).
    {
        Bytes z;
        const std::string name = "photo.jpg";
        put_le32_b(z, 0x04034B50u);
        put_le16_b(z, 45);
        put_le16_b(z, 0);
        put_le16_b(z, 0); // stored
        put_le16_b(z, 0);
        put_le16_b(z, 0);
        put_le32_b(z, crc(a));
        put_le32_b(z, 0xFFFFFFFFu);
        put_le32_b(z, 0xFFFFFFFFu);
        put_le16_b(z, static_cast<std::uint16_t>(name.size()));
        put_le16_b(z, 20);
        z.insert(z.end(), name.begin(), name.end());
        put_le16_b(z, 0x0001);
        put_le16_b(z, 16);
        put_le64_b(z, a.size());
        put_le64_b(z, a.size());
        z.insert(z.end(), a.begin(), a.end());

        const std::uint64_t cd_off = z.size();
        Bytes cd;
        put_le32_b(cd, 0x02014B50u);
        put_le16_b(cd, 45);
        put_le16_b(cd, 45);
        put_le16_b(cd, 0);
        put_le16_b(cd, 0);
        put_le16_b(cd, 0);
        put_le16_b(cd, 0);
        put_le32_b(cd, crc(a));
        put_le32_b(cd, 0xFFFFFFFFu);
        put_le32_b(cd, 0xFFFFFFFFu);
        put_le16_b(cd, static_cast<std::uint16_t>(name.size()));
        put_le16_b(cd, 28);
        put_le16_b(cd, 0);
        put_le16_b(cd, 0);
        put_le16_b(cd, 0);
        put_le32_b(cd, 0);
        put_le32_b(cd, 0xFFFFFFFFu);
        cd.insert(cd.end(), name.begin(), name.end());
        put_le16_b(cd, 0x0001);
        put_le16_b(cd, 24);
        put_le64_b(cd, a.size());
        put_le64_b(cd, a.size());
        put_le64_b(cd, 0);
        z.insert(z.end(), cd.begin(), cd.end());

        const std::uint64_t z64_off = z.size();
        put_le32_b(z, 0x06064B50u);
        put_le64_b(z, 44);
        put_le16_b(z, 45);
        put_le16_b(z, 45);
        put_le32_b(z, 0);
        put_le32_b(z, 0);
        put_le64_b(z, 1);
        put_le64_b(z, 1);
        put_le64_b(z, cd.size());
        put_le64_b(z, cd_off);

        put_le32_b(z, 0x07064B50u);
        put_le32_b(z, 0);
        put_le64_b(z, z64_off);
        put_le32_b(z, 1);

        put_le32_b(z, 0x06054B50u);
        put_le16_b(z, 0);
        put_le16_b(z, 0);
        put_le16_b(z, 0xFFFF);
        put_le16_b(z, 0xFFFF);
        put_le32_b(z, 0xFFFFFFFFu);
        put_le32_b(z, 0xFFFFFFFFu);
        put_le16_b(z, 0);

        const auto out = forward(z);
        ASSERT_TRUE(out);
        EXPECT_EQ(out->parts[1], a);
        auto back = inverse(out->parts, out->params, z.size());
        ASSERT_TRUE(back && *back == z);
    }

    // 2. PAX TAR ('x' extended header overriding zero octal size) + GNU 'L' longname.
    {
        const std::string pax_body = std::format(" size={}\n", a.size());
        std::size_t pax_len = pax_body.size() + 1;
        if (std::to_string(pax_len).size() + pax_body.size() != pax_len)
            pax_len = pax_body.size() + std::to_string(pax_len + 1).size();
        const std::string pax_rec = std::format("{}{}", pax_len, pax_body);
        const std::string long_name(120, 'q');
        Bytes pax_tar;
        auto add_hdr = [&](std::string_view name, char type, std::size_t hdr_sz, ByteSpan payload) {
            Bytes h(512, 0);
            std::memcpy(h.data(), name.data(), std::min<std::size_t>(name.size(), 99));
            std::memcpy(h.data() + 100, "0000644", 7);
            const std::string osz = std::format("{:011o}", hdr_sz);
            std::memcpy(h.data() + 124, osz.data(), 11);
            h[156] = static_cast<std::uint8_t>(type);
            std::memcpy(h.data() + 257, "ustar", 5);
            std::memset(h.data() + 148, ' ', 8);
            unsigned sum = 0;
            for (const auto c : h)
                sum += c;
            const std::string csum = std::format("{:06o}", sum);
            std::memcpy(h.data() + 148, csum.data(), 6);
            h[154] = 0;
            pax_tar.insert(pax_tar.end(), h.begin(), h.end());
            pax_tar.insert(pax_tar.end(), payload.begin(), payload.end());
            pax_tar.resize((pax_tar.size() + 511) / 512 * 512, 0);
        };
        add_hdr("PaxHeader/photo.jpg", 'x', pax_rec.size(), as_bytes(pax_rec));
        add_hdr("photo.jpg", '0', 0, a); // octal size = 0, overridden by PAX size=
        Bytes long_payload(long_name.begin(), long_name.end());
        long_payload.push_back(0);
        add_hdr("././@LongLink", 'L', long_payload.size(), long_payload);
        add_hdr("truncated", '0', b.size(), b);
        pax_tar.resize(pax_tar.size() + 1024, 0);

        const auto out = forward(pax_tar);
        ASSERT_TRUE(out);
        ASSERT_EQ(out->parts.size(), 3u);
        EXPECT_EQ(out->parts[1], a);
        EXPECT_EQ(out->parts[2], b);
        auto back = inverse(out->parts, out->params, pax_tar.size());
        ASSERT_TRUE(back && *back == pax_tar);
    }

    // 3. CPIO newc ("070701") and crc ("070702").
    for (const char* magic : {"070701", "070702"}) {
        const Bytes cpio = make_cpio(magic, {{"usr/share/photo.jpg", a}, {"etc/blob.bin", b}});
        const auto out = forward(cpio);
        ASSERT_TRUE(out) << magic;
        ASSERT_EQ(out->parts.size(), 3u);
        EXPECT_EQ(out->parts[1], a);
        EXPECT_EQ(out->parts[2], b);
        auto back = inverse(out->parts, out->params, cpio.size());
        ASSERT_TRUE(back && *back == cpio);
    }

    // 4. ISO 9660 with a subdirectory and a self-referential directory cycle (visited guard).
    {
        const std::uint32_t a_sectors = static_cast<std::uint32_t>((a.size() + 2047) / 2048);
        const std::uint32_t b_lba = 20 + a_sectors;
        const std::uint32_t b_sectors = static_cast<std::uint32_t>((b.size() + 2047) / 2048);
        Bytes iso((b_lba + b_sectors) * 2048, 0);
        // Primary Volume Descriptor at sector 16 (0x8000)
        iso[0x8000] = 0x01;
        std::memcpy(iso.data() + 0x8001, "CD001\x01", 6);
        Bytes bs;
        put_both16(bs, 2048);
        std::memcpy(iso.data() + 0x8000 + 128, bs.data(), 4);
        // Root directory record at PVD+156 -> sector 18, len 2048
        auto write_dir_rec = [&](std::size_t at, std::uint32_t lba, std::uint32_t len, std::uint8_t flags,
                                 std::string_view name) {
            const auto rlen = static_cast<std::uint8_t>((33 + name.size() + 1) & ~1u);
            iso[at] = rlen;
            Bytes pair;
            put_both32(pair, lba);
            put_both32(pair, len);
            std::memcpy(iso.data() + at + 2, pair.data(), 16);
            iso[at + 25] = flags;
            iso[at + 32] = static_cast<std::uint8_t>(name.size());
            std::memcpy(iso.data() + at + 33, name.data(), name.size());
            return rlen;
        };
        write_dir_rec(0x8000 + 156, 18, 2048, 0x02, std::string_view("\0", 1));
        iso[0x8800] = 0xFF;
        std::memcpy(iso.data() + 0x8801, "CD001\x01", 6);

        // Sector 18: root dir with "." (18), "SUB" (19), and "PHOTO.JPG;1" (20)
        std::size_t dp = 18 * 2048;
        dp += write_dir_rec(dp, 18, 2048, 0x02, std::string_view("\0", 1));
        dp += write_dir_rec(dp, 19, 2048, 0x02, "SUB");
        dp += write_dir_rec(dp, 20, static_cast<std::uint32_t>(a.size()), 0x00, "PHOTO.JPG;1");

        // Sector 19: SUB dir with malicious cycle pointing back to sector 18 ("LOOP") + "BLOB.BIN;1" at b_lba
        std::size_t sp = 19 * 2048;
        sp += write_dir_rec(sp, 18, 2048, 0x02, "LOOP");
        sp += write_dir_rec(sp, b_lba, static_cast<std::uint32_t>(b.size()), 0x00, "BLOB.BIN;1");

        std::memcpy(iso.data() + 20 * 2048, a.data(), a.size());
        std::memcpy(iso.data() + b_lba * 2048, b.data(), b.size());

        const auto out = forward(iso);
        ASSERT_TRUE(out);
        ASSERT_EQ(out->parts.size(), 3u);
        EXPECT_EQ(out->parts[1], a);
        EXPECT_EQ(out->parts[2], b);
        auto back = inverse(out->parts, out->params, iso.size());
        ASSERT_TRUE(back && *back == iso);
    }

    // 5. Quake PAK ("PACK").
    {
        Bytes pak{'P', 'A', 'C', 'K'};
        const std::uint32_t a_off = 12;
        const std::uint32_t b_off = static_cast<std::uint32_t>(12 + a.size());
        const std::uint32_t dir_off = static_cast<std::uint32_t>(b_off + b.size());
        put_le32_b(pak, dir_off);
        put_le32_b(pak, 128);
        pak.insert(pak.end(), a.begin(), a.end());
        pak.insert(pak.end(), b.begin(), b.end());
        auto pak_ent = [&](std::string_view name, std::uint32_t off, std::uint32_t len) {
            const std::size_t base = pak.size();
            pak.resize(base + 56, 0);
            std::memcpy(pak.data() + base, name.data(), name.size());
            put_le32_b(pak, off);
            put_le32_b(pak, len);
        };
        pak_ent("gfx/env.jpg", a_off, static_cast<std::uint32_t>(a.size()));
        pak_ent("maps/e1m1.bsp", b_off, static_cast<std::uint32_t>(b.size()));

        const auto out = forward(pak);
        ASSERT_TRUE(out);
        ASSERT_EQ(out->parts.size(), 3u);
        EXPECT_EQ(out->parts[1], a);
        EXPECT_EQ(out->parts[2], b);
        auto back = inverse(out->parts, out->params, pak.size());
        ASSERT_TRUE(back && *back == pak);
    }

    // 6. Doom WAD ("IWAD").
    {
        Bytes wad{'I', 'W', 'A', 'D'};
        const std::uint32_t a_off = 12;
        const std::uint32_t b_off = static_cast<std::uint32_t>(12 + a.size());
        const std::uint32_t dir_off = static_cast<std::uint32_t>(b_off + b.size());
        put_le32_b(wad, 3); // 3 lumps (including a 0-byte marker lump)
        put_le32_b(wad, dir_off);
        wad.insert(wad.end(), a.begin(), a.end());
        wad.insert(wad.end(), b.begin(), b.end());
        auto wad_ent = [&](std::uint32_t off, std::uint32_t len, const char* name8) {
            put_le32_b(wad, off);
            put_le32_b(wad, len);
            const std::size_t base = wad.size();
            wad.resize(base + 8, 0);
            std::memcpy(wad.data() + base, name8, std::strlen(name8));
        };
        wad_ent(12, 0, "E1M1");
        wad_ent(a_off, static_cast<std::uint32_t>(a.size()), "TITLEPIC");
        wad_ent(b_off, static_cast<std::uint32_t>(b.size()), "LINEDEFS");

        const auto out = forward(wad);
        ASSERT_TRUE(out);
        ASSERT_EQ(out->parts.size(), 3u);
        EXPECT_EQ(out->parts[1], a);
        EXPECT_EQ(out->parts[2], b);
        auto back = inverse(out->parts, out->params, wad.size());
        ASSERT_TRUE(back && *back == wad);
    }

    // 7. Godot PCK ("GDPC" v2).
    {
        Bytes pck{'G', 'D', 'P', 'C'};
        put_le32_b(pck, 2); // pack format v2
        put_le32_b(pck, 4);
        put_le32_b(pck, 3);
        put_le32_b(pck, 0);
        put_le32_b(pck, 0); // pack_flags = 0 (unencrypted)
        const std::uint64_t file_base = 256;
        put_le64_b(pck, file_base);
        pck.resize(96, 0);  // reserved words up to offset 96
        put_le32_b(pck, 2); // 2 files
        auto pck_ent = [&](std::string_view path, std::uint64_t rel_ofs, std::uint64_t len) {
            const std::uint32_t plen = static_cast<std::uint32_t>((path.size() + 4) & ~3u);
            put_le32_b(pck, plen);
            const std::size_t base = pck.size();
            pck.resize(base + plen, 0);
            std::memcpy(pck.data() + base, path.data(), path.size());
            put_le64_b(pck, rel_ofs);
            put_le64_b(pck, len);
            pck.insert(pck.end(), 16, 0xAA); // MD5
            put_le32_b(pck, 0);              // entry flags = 0
        };
        pck_ent("res://icon.jpg", 0, a.size());
        pck_ent("res://data.bin", a.size(), b.size());
        ASSERT_LE(pck.size(), file_base);
        pck.resize(static_cast<std::size_t>(file_base), 0);
        pck.insert(pck.end(), a.begin(), a.end());
        pck.insert(pck.end(), b.begin(), b.end());

        const auto out = forward(pck);
        ASSERT_TRUE(out);
        ASSERT_EQ(out->parts.size(), 3u);
        EXPECT_EQ(out->parts[1], a);
        EXPECT_EQ(out->parts[2], b);
        auto back = inverse(out->parts, out->params, pck.size());
        ASSERT_TRUE(back && *back == pck);
    }

    // 8. Multi-level RPM -> XZ -> CPIO -> JPEG decomposition in archive creation!
    {
        TempDir t;
        const Bytes cpio =
            make_cpio("070701", {{"usr/share/photo.jpg", a}, {"usr/share/doc.txt", text(3000)}});
        const auto xz_cpio = transforms::pinned_xz_stream(cpio, 3, false, 4);
        ASSERT_TRUE(xz_cpio);
        Bytes rpm(96, 0);
        rpm[0] = 0xED, rpm[1] = 0xAB, rpm[2] = 0xEE, rpm[3] = 0xDB;
        rpm[4] = 3; // RPM v3 lead
        rpm.insert(rpm.end(), xz_cpio->begin(), xz_cpio->end());

        put(t / "in/assets.rpm", rpm);
        config::Profile p = builtin("Maximum");
        p.transforms["xz-rebuild"] = true; // off in the profile (D-0111)
        auto cr = create(p, t / "in", t / "rpm.pkra");
        ASSERT_TRUE(cr) << cr.error().message;
        bool saw_xz = false, saw_split = false, saw_brunsli = false;
        for (const auto& step : applied(*cr)) {
            if (std::get<0>(step) == "xz-rebuild")
                saw_xz = true;
            if (std::get<0>(step) == "container-split")
                saw_split = true;
            if (std::get<0>(step) == "jpeg-brunsli")
                saw_brunsli = true;
        }
        EXPECT_TRUE(saw_xz && saw_split && saw_brunsli) << notes(*cr);
        restores(t / "rpm.pkra", t / "in", t / "out");
    }
}

TEST(Decomposition, PicturesAndSoundInPdfAndOleFilesAreSplitAndRoundTrip) {
    const Bytes jpg = jpeg();
    Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    {
        auto add_chunk = [&](const char* type, ByteSpan data) {
            be32(png, static_cast<std::uint32_t>(data.size()));
            const std::size_t t0 = png.size();
            png.insert(png.end(), type, type + 4);
            png.insert(png.end(), data.begin(), data.end());
            be32(png, crc(ByteSpan(png).subspan(t0)));
        };
        const Bytes ihdr{0, 0, 0, 128, 0, 0, 0, 128, 8, 2, 0, 0, 0}; // 128x128 RGB8
        add_chunk("IHDR", ihdr);
        Bytes raw;
        raw.reserve(128 * (1 + 128 * 3));
        for (std::uint32_t y = 0; y < 128; ++y) {
            raw.push_back(0);
            for (std::uint32_t x = 0; x < 128; ++x) {
                raw.push_back(static_cast<std::uint8_t>((x * 2 + (y & 7u)) & 0xFFu));
                raw.push_back(static_cast<std::uint8_t>((y * 2 + (x & 3u)) & 0xFFu));
                raw.push_back(static_cast<std::uint8_t>(((x ^ y) & 15u) * 8u));
            }
        }
        const Bytes zbody = body(raw, 6);
        Bytes z{0x78, 0x9C};
        z.insert(z.end(), zbody.begin(), zbody.end());
        be32(z, adler(raw));
        add_chunk("IDAT", z);
        add_chunk("IEND", {});
    }
    const Bytes wav = engine::wav_flac_kat_input();
    ASSERT_GT(jpg.size(), 512u);
    ASSERT_GT(png.size(), 256u);
    ASSERT_GT(wav.size(), 512u);

    auto has_step = [](const engine::CreateReport& r, std::string_view method) {
        return std::any_of(r.transforms.begin(), r.transforms.end(),
                           [&](const auto& t) { return t.applied && t.method == method; });
    };

    // 1. PDF with a valid JPEG plus a fake JPEG signature (corrupt marker payload).
    {
        Bytes fake_jpg = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10};
        fake_jpg.insert(fake_jpg.end(), 700, 0xAB);
        fake_jpg.insert(fake_jpg.end(), {0xFF, 0xD9});
        const std::string pre = "%PDF-1.7\n1 0 obj << /Length 999 >>\nstream\n";
        const std::string mid = "\nendstream\n2 0 obj << /Filter /DCTDecode >>\nstream\n";
        const std::string post = "\nendstream\nendobj\n%%EOF\n";
        Bytes pdf(pre.begin(), pre.end());
        pdf.insert(pdf.end(), fake_jpg.begin(), fake_jpg.end());
        pdf.insert(pdf.end(), mid.begin(), mid.end());
        const std::size_t jpg_off = pdf.size();
        pdf.insert(pdf.end(), jpg.begin(), jpg.end());
        pdf.insert(pdf.end(), post.begin(), post.end());

        const auto layout = transforms::container_layout(pdf);
        ASSERT_TRUE(layout);
        EXPECT_EQ(layout->kind, "PDF");
        ASSERT_EQ(layout->pieces.size(), 1u);
        EXPECT_EQ(layout->pieces[0].offset, jpg_off);
        EXPECT_EQ(layout->pieces[0].length, jpg.size());

        const auto r = run("scan.pdf", pdf, builtin("Maximum"));
        ASSERT_TRUE(r);
        EXPECT_TRUE(has_step(r->report, "container-split")) << notes(r->report);
        EXPECT_TRUE(has_step(r->report, "jpeg-brunsli")) << notes(r->report);
    }

    // 2. Minimal OLE/CFB v3 file with embedded PNG and WAV inside a FAT stream.
    {
        Bytes stream(64, 0x33);
        stream.insert(stream.end(), png.begin(), png.end());
        stream.insert(stream.end(), 64, 0x44);
        stream.insert(stream.end(), wav.begin(), wav.end());
        if (stream.size() < 4096)
            stream.resize(4096, 0);
        const std::uint32_t data_secs = static_cast<std::uint32_t>((stream.size() + 511) / 512);
        Bytes ole((3 + data_secs) * 512, 0);
        auto w16 = [&](std::size_t at, std::uint16_t v) {
            ole[at] = static_cast<std::uint8_t>(v);
            ole[at + 1] = static_cast<std::uint8_t>(v >> 8);
        };
        auto w32 = [&](std::size_t at, std::uint32_t v) {
            for (int i = 0; i < 4; ++i)
                ole[at + i] = static_cast<std::uint8_t>(v >> (8 * i));
        };
        static constexpr std::uint8_t kSig[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
        std::memcpy(ole.data(), kSig, 8);
        w16(24, 0x003E);
        w16(26, 3);
        w16(28, 0xFFFE);
        w16(30, 9);
        w16(32, 6);
        w32(44, 1);
        w32(48, 1);
        w32(56, 4096);
        w32(60, 0xFFFFFFFE);
        w32(68, 0xFFFFFFFE);
        for (std::size_t i = 0; i < 109; ++i)
            w32(76 + i * 4, i == 0 ? 0u : 0xFFFFFFFFu);
        for (std::size_t i = 0; i < 128; ++i)
            w32(512 + i * 4, 0xFFFFFFFFu);
        w32(512 + 0, 0xFFFFFFFD);
        w32(512 + 4, 0xFFFFFFFE);
        for (std::uint32_t i = 0; i < data_secs; ++i)
            w32(512 + (2 + i) * 4, (i + 1 == data_secs) ? 0xFFFFFFFEu : (3 + i));
        ole[1024 + 66] = 5;
        const std::size_t e1 = 1024 + 128;
        static constexpr std::uint8_t kName[10] = {'D', 0, 'a', 0, 't', 0, 'a', 0, 0, 0};
        std::memcpy(ole.data() + e1, kName, sizeof(kName));
        w16(e1 + 64, 10);
        ole[e1 + 66] = 2;
        w32(e1 + 116, 2);
        w32(e1 + 120, static_cast<std::uint32_t>(stream.size()));
        std::memcpy(ole.data() + 3 * 512, stream.data(), stream.size());

        const auto layout = transforms::container_layout(ole);
        ASSERT_TRUE(layout);
        EXPECT_EQ(layout->kind, "OLE");
        EXPECT_EQ(layout->pieces.size(), 2u);

        const auto r = run("deck.ppt", ole, builtin("Maximum"));
        ASSERT_TRUE(r);
        EXPECT_TRUE(has_step(r->report, "container-split")) << notes(r->report);
        EXPECT_TRUE(has_step(r->report, "png-unfilter") || has_step(r->report, "deflate-rebuild"))
            << notes(r->report);
        EXPECT_TRUE(has_step(r->report, "wav-takx")) << notes(r->report);
    }
}

// A page mask of `size` bytes that deflates to a 60th or so.
Bytes page_mask(std::size_t size, unsigned seed) {
    std::mt19937 g(seed);
    Bytes mask(size, 0);
    for (std::size_t i = 0; i < mask.size(); i += 160)
        mask[i] = static_cast<std::uint8_t>(g());
    return mask;
}

Bytes pdf_with(const std::vector<Bytes>& streams) {
    const std::string_view head = "%PDF-1.7\n%\xE2\xE3\xCF\xD3\n";
    Bytes pdf(head.begin(), head.end());
    for (const Bytes& s : streams) {
        const std::string open = std::format("obj << /Filter /FlateDecode /Length {} >>\nstream\n", s.size());
        pdf.insert(pdf.end(), open.begin(), open.end());
        pdf.insert(pdf.end(), s.begin(), s.end());
        const std::string_view close = "\nendstream\nendobj\n";
        pdf.insert(pdf.end(), close.begin(), close.end());
    }
    return pdf;
}

// PDF files hold page images and masks that inflate to dozens of times their
// size. Those streams stay compressed above a ratio that depends on the
// profile; other files are inflated whatever the ratio.
TEST(Decomposition, StreamsThatInflateALotStayCompressedInDocuments) {
    const Bytes mask = page_mask(400000, 5);
    const Bytes z = zlib_stream(mask);
    ASSERT_GE(mask.size(), z.size() * 48);
    ASSERT_LT(mask.size(), z.size() * 100);
    std::mt19937 g(5);
    std::string page;
    for (int i = 0; i < 900; ++i)
        page += std::format("{} {} Td ({}) Tj\n", g() % 600, g() % 800, g());
    const Bytes pdf = pdf_with({zlib_stream(Bytes(page.begin(), page.end())), z});
    const auto balanced = run("page.pdf", pdf);
    ASSERT_TRUE(balanced);
    EXPECT_EQ(notes(balanced->report).find("kept as is"), std::string::npos) << notes(balanced->report);
    const auto maximum = run("page.pdf", pdf, builtin("Maximum"));
    ASSERT_TRUE(maximum);
    EXPECT_NE(notes(maximum->report).find("1 stream inflating 48 times or more kept as is"),
              std::string::npos)
        << notes(maximum->report);
    const auto other = run("mask.gz", gzip_member(mask));
    ASSERT_TRUE(other);
    EXPECT_NE(notes(other->report).find("1 DEFLATE stream rebuilt"), std::string::npos)
        << notes(other->report);
}

TEST(Decomposition, ScatteredOleStreamStaysWithinThePieceLimit) {
    // One stream whose sectors lie in descending order, so that each is a run of its own, and each
    // starts like a gzip file. The header names up to 109 FAT sectors directly.
    auto ole_with = [](const Bytes& data, const std::vector<std::uint32_t>& order) {
        const std::uint32_t data_secs = static_cast<std::uint32_t>(data.size() / 512);
        std::uint32_t fat_secs = 1;
        while (fat_secs * 128 < fat_secs + 1 + data_secs)
            ++fat_secs;
        const std::uint32_t dir = fat_secs, first = fat_secs + 1;
        Bytes ole((1 + first + data_secs) * std::size_t{512}, 0);
        auto w16 = [&](std::size_t at, std::uint32_t v) {
            ole[at] = static_cast<std::uint8_t>(v);
            ole[at + 1] = static_cast<std::uint8_t>(v >> 8);
        };
        auto w32 = [&](std::size_t at, std::uint32_t v) {
            w16(at, v & 0xFFFFu);
            w16(at + 2, v >> 16);
        };
        static constexpr std::uint8_t kSig[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
        std::memcpy(ole.data(), kSig, 8);
        w16(26, 3);
        w16(28, 0xFFFE);
        w16(30, 9);
        w32(44, fat_secs);
        w32(48, dir);
        w32(56, 4096);
        w32(68, 0xFFFFFFFE);
        for (std::uint32_t i = 0; i < 109; ++i)
            w32(76 + i * std::size_t{4}, i < fat_secs ? i : 0xFFFFFFFFu);
        auto fat = [&](std::uint32_t sector, std::uint32_t next) {
            w32(512 + sector * std::size_t{4}, next);
        };
        for (std::uint32_t i = 0; i < fat_secs; ++i)
            fat(i, 0xFFFFFFFD);
        fat(dir, 0xFFFFFFFE);
        for (std::size_t i = 0; i < order.size(); ++i)
            fat(first + order[i], i + 1 < order.size() ? first + order[i + 1] : 0xFFFFFFFEu);
        const std::size_t entry = (1 + dir) * std::size_t{512};
        ole[entry + 66] = 2;
        w32(entry + 116, first + order.front());
        w32(entry + 120, static_cast<std::uint32_t>(data.size()));
        std::memcpy(ole.data() + (1 + first) * std::size_t{512}, data.data(), data.size());
        return ole;
    };
    auto gzip_at = [](Bytes& data, std::size_t at) {
        data[at] = 0x1F;
        data[at + 1] = 0x8B;
        data[at + 2] = 0x08;
    };

    constexpr std::uint32_t kRuns = 6000;
    Bytes data(kRuns * std::size_t{512}, 0x33);
    std::vector<std::uint32_t> order;
    for (std::uint32_t i = 0; i < kRuns; ++i) {
        gzip_at(data, i * std::size_t{512});
        order.push_back(kRuns - 1 - i);
    }
    const auto many = transforms::container_layout(ole_with(data, order));
    ASSERT_TRUE(many);
    EXPECT_EQ(many->pieces.size(), 4096u);

    // Three runs, the one in the middle around a picture: the picture stays, its run does not.
    const Bytes jpg = jpeg();
    const std::uint32_t mid = static_cast<std::uint32_t>((64 + jpg.size() + 511) / 512);
    Bytes three((mid + 16) * std::size_t{512}, 0x33);
    for (const std::size_t at : {std::size_t{0}, std::size_t{8}, std::size_t{8} + mid})
        gzip_at(three, at * 512);
    std::memcpy(three.data() + 8 * 512 + 64, jpg.data(), jpg.size());
    order.clear();
    for (std::uint32_t i = 0; i < 8; ++i)
        order.push_back(8 + mid + i);
    for (std::uint32_t i = 0; i < mid; ++i)
        order.push_back(8 + i);
    for (std::uint32_t i = 0; i < 8; ++i)
        order.push_back(i);
    const Bytes ole = ole_with(three, order);
    const auto layout = transforms::container_layout(ole);
    ASSERT_TRUE(layout);
    ASSERT_EQ(layout->pieces.size(), 3u);
    EXPECT_EQ(layout->pieces[0].length, 8 * 512u);
    EXPECT_EQ(layout->pieces[1].length, jpg.size());
    EXPECT_EQ(layout->pieces[2].length, 8 * 512u);
}

// Documents with pictures and other rebuilt files are read back ahead of use,
// in any order, and no block is decoded twice.
TEST(Decomposition, DocumentsWithPicturesAreRebuiltAhead) {
    for (const bool others : {true, false}) {
        TempDir t;
        for (unsigned i = 0; i < 4; ++i) {
            put(t.path() / std::format("in/{}.pdf", i), pdf_with({zlib_stream(page_mask(60000, i)), jpeg()}));
            if (others)
                put(t.path() / std::format("in/{}.z", i), pdf_with({zlib_stream(page_mask(90000, 10 + i))}));
        }
        const auto c = create(builtin("Balanced"), t / "in", t / "x.pkra");
        ASSERT_TRUE(c) << c.error().message;
        restores(t / "x.pkra", t / "in", t / "out");
        for (const bool backwards : {false, true}) {
            auto r = archive::ArchiveReader::open(t / "x.pkra");
            ASSERT_TRUE(r) << r.error().message;
            const auto& x = r->index();
            std::map<std::uint64_t, std::string> names;
            std::size_t pictures = 0;
            for (const auto& e : x.entries)
                if (e.type == archive::EntryType::file)
                    names[e.stream] = e.name;
            for (const auto& s : x.streams)
                if (s.kind == archive::StreamKind::derived &&
                    Registry::instance().transform(s.method.id)->info().key == "jpeg-brunsli")
                    ++pictures;
            ASSERT_GT(pictures, 0u) << notes(*c);
            std::vector<std::uint64_t> streams;
            for (const auto& [id, name] : names)
                streams.push_back(id);
            r->plan_streams(streams);
            r->decode_ahead(r->read_order(streams), 4, 64u << 20);
            r->prefetch_derived(streams, 4, 16u << 20);
            if (backwards)
                std::reverse(streams.begin(), streams.end());
            for (const auto id : streams) {
                const auto got = r->stream_bytes(id);
                ASSERT_TRUE(got) << got.error().message;
                EXPECT_EQ(*got, read_file(t / "in" / names[id])) << names[id];
            }
            EXPECT_LE(r->blocks_decoded(), x.blocks.size());
        }
    }
}

// A gray baseline JPEG of `side` by `side` blocks, with `detail` coefficients
// in each besides the first.
Bytes photo(unsigned side, unsigned detail, unsigned seed) {
    Bytes out{0xFF, 0xD8, 0xFF, 0xDB, 0, 67, 0};
    out.insert(out.end(), 64, 16);
    const auto hi = static_cast<std::uint8_t>(side * 8 >> 8), lo = static_cast<std::uint8_t>(side * 8);
    for (const int b : {0xFF, 0xC0, 0, 11, 8, +hi, +lo, +hi, +lo, 1, 1, 0x11, 0})
        out.push_back(static_cast<std::uint8_t>(b));
    // DC: "0" is a difference of 3 bits. AC: "0" ends the block, "10" is a coefficient of 8 bits.
    for (const int b : {0xFF, 0xC4, 0, 20, 0x00, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3})
        out.push_back(static_cast<std::uint8_t>(b));
    for (const int b : {0xFF, 0xC4, 0, 21, 0x10, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 8})
        out.push_back(static_cast<std::uint8_t>(b));
    for (const int b : {0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0})
        out.push_back(static_cast<std::uint8_t>(b));
    unsigned bits = 0, count = 0;
    auto put_bits = [&](unsigned value, unsigned n) {
        bits = bits << n | value;
        for (count += n; count >= 8; count -= 8) {
            out.push_back(static_cast<std::uint8_t>(bits >> (count - 8)));
            if (out.back() == 0xFF)
                out.push_back(0);
        }
    };
    std::mt19937 g(seed);
    unsigned step = 0;
    for (unsigned i = 0; i < side * side; ++i) {
        step = i % 2 == 0 ? 4 + g() % 4 : step ^ 7; // up, and down again by as much
        put_bits(step, 4);
        for (unsigned k = 0; k < detail; ++k)
            put_bits(0x280 + g() % 2, 10);
        put_bits(0, 1);
    }
    put_bits(0x7F, 7);
    out.push_back(0xFF);
    out.push_back(0xD9);
    return out;
}

// The pictures of a document are rebuilt side by side, also when it is the only
// file, and one that needs more memory than they may have together is rebuilt
// too.
TEST(Decomposition, PicturesOfADocumentAreRebuiltTogether) {
    const Bytes large = photo(512, 0, 1);
    const auto coefficients = [](const Bytes& jpg) {
        const auto packed = transforms::jpeg_brunsli().forward(jpg, {});
        EXPECT_TRUE(packed && *packed);
        const Bytes& repacked = (*packed)->parts.at(0);
        const std::vector<ByteSpan> parts{repacked};
        return transforms::jpeg_brunsli().working_memory(parts);
    };
    EXPECT_EQ(coefficients(photo(128, 12, 1)), 128u * 128u * 130u);
    EXPECT_EQ(coefficients(large), 512u * 512u * 130u); // more than 24 MiB
    // A picture made from a derived stream is not rebuilt before what it needs is known.
    EXPECT_EQ(transforms::jpeg_brunsli().working_memory({}), std::nullopt);
    for (const unsigned files : {1u, 3u}) {
        TempDir t;
        for (unsigned i = 0; i < files; ++i)
            put(t.path() / std::format("in/{}.pdf", i),
                pdf_with({zlib_stream(page_mask(60000, i)), photo(128, 12, 10 * i + 2), large,
                          photo(100, 12, 10 * i + 3), photo(128, 12, 10 * i + 4)}));
        const auto c = create(builtin("Balanced"), t / "in", t / "x.pkra");
        ASSERT_TRUE(c) << c.error().message;
        for (const unsigned threads : {1u, 2u, 3u, 4u, 8u}) {
            auto r = archive::ArchiveReader::open(t / "x.pkra");
            ASSERT_TRUE(r) << r.error().message;
            const auto& x = r->index();
            EXPECT_GE(
                std::ranges::count_if(x.streams,
                                      [](const auto& s) {
                                          return s.kind == archive::StreamKind::derived &&
                                                 Registry::instance().transform(s.method.id)->info().key ==
                                                     "jpeg-brunsli";
                                      }),
                3 * static_cast<std::ptrdiff_t>(files) + 1)
                << notes(*c);
            std::vector<std::uint64_t> streams;
            for (const auto& e : x.entries)
                if (e.type == archive::EntryType::file)
                    streams.push_back(e.stream);
            r->plan_streams(streams);
            EXPECT_TRUE(r->plans_large_buffers());
            r->decode_ahead(r->read_order(streams), threads, 64u << 20);
            r->prefetch_derived(streams, threads, 16u << 20);
            for (const auto& e : x.entries) {
                if (e.type != archive::EntryType::file)
                    continue;
                const auto got = r->stream_bytes(e.stream);
                ASSERT_TRUE(got) << got.error().message;
                EXPECT_TRUE(*got == read_file(t / "in" / e.name)) << e.name << ", " << threads << " threads";
            }
            EXPECT_LE(r->blocks_decoded(), x.blocks.size());
        }
    }
}

// A document rebuilt from many times its size is extracted after the other
// files, whatever block it starts in.
TEST(Decomposition, BulkyDocumentsAreExtractedLast) {
    archive::Index x;
    auto stored = [&](std::uint64_t size) {
        archive::ChunkDesc c;
        c.block = x.blocks.size();
        archive::StreamDesc s;
        s.size = size;
        s.chunks.push_back({x.chunks.size(), 1});
        x.chunks.push_back(c);
        x.blocks.emplace_back();
        x.streams.push_back(s);
        return x.streams.size() - 1;
    };
    auto rebuilt = [&](std::uint64_t size, std::vector<std::uint64_t> inputs) {
        archive::StreamDesc s;
        s.kind = archive::StreamKind::derived;
        s.size = size;
        s.inputs = std::move(inputs);
        x.streams.push_back(s);
        return x.streams.size() - 1;
    };
    const auto mask = stored(20u << 20);
    const auto text = stored(1000);
    const auto photo = stored(20u << 20);
    const auto scan = rebuilt(1u << 20, {mask});
    const auto picture = rebuilt(10u << 20, {photo});
    const auto pos = archive::stream_positions(x);
    EXPECT_LT(pos[mask], pos[text]);
    EXPECT_LT(pos[text], pos[picture]);
    EXPECT_LT(pos[picture], pos[scan]);
    EXPECT_EQ(pos[picture].first, 2u);
}

// The parts of one large file are rebuilt side by side, within the budget, and
// what goes wrong is said as with one thread.
TEST(Decomposition, AKeptSliceLetsGoOfItsBlock) {
    const auto block = std::make_shared<const Bytes>(Bytes{1, 2, 3, 4, 5, 6});
    PartView slice{ByteSpan(*block).subspan(2, 3), block};
    slice.keep_only_bytes();
    const PartView kept = std::move(slice);
    EXPECT_EQ(block.use_count(), 1);
    EXPECT_TRUE(Bytes(kept.bytes.begin(), kept.bytes.end()) == (Bytes{3, 4, 5}));

    PartView whole{*block, block};
    whole.keep_only_bytes();
    EXPECT_EQ(whole.bytes.data(), block->data());
    EXPECT_EQ(block.use_count(), 2);
}

TEST(Decomposition, PartsOfAFileAreRebuiltSideBySide) {
    std::vector<TarEntry> parts;
    for (unsigned i = 0; i < 40; ++i) {
        std::mt19937 g(i);
        Bytes b(i == 7 ? 3'000'000 : 100'000);
        for (auto& c : b)
            c = static_cast<std::uint8_t>('a' + g() % 4);
        parts.push_back({std::format("{}.gz", i), gzip_member(b)});
    }
    const Bytes tar = tar_file(parts);
    TempDir t;
    put(t / "in/a.tar", tar);
    const auto c = create(builtin("Balanced"), t / "in", t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    ASSERT_FALSE(applied(*c).empty()) << notes(*c);
    const auto open = [&](unsigned threads, std::uint64_t budget) {
        auto r = archive::ArchiveReader::open(t / "x.pkra");
        EXPECT_TRUE(r) << r.error().message;
        r->decode_ahead({}, threads, budget);
        return std::move(*r);
    };
    const auto file_of = [](const archive::ArchiveReader& r) {
        for (const auto& e : r.index().entries)
            if (e.type == archive::EntryType::file)
                return e.stream;
        return std::uint64_t{0};
    };
    {
        const auto r = open(1, 0);
        const auto& x = r.index();
        ASSERT_EQ(std::ranges::count_if(
                      x.streams[file_of(r)].inputs,
                      [&](std::uint64_t in) { return x.streams[in].kind == archive::StreamKind::derived; }),
                  40)
            << notes(*c);
    }
    for (const unsigned threads : {1u, 2u, 4u, 9u})
        for (const std::uint64_t budget :
             {std::uint64_t{0}, std::uint64_t{3} << 20, std::uint64_t{64} << 20}) {
            SCOPED_TRACE(std::format("{} threads, {} bytes", threads, budget));
            auto r = open(threads, budget);
            const auto got = r.stream_bytes(file_of(r));
            ASSERT_TRUE(got) << got.error().message;
            EXPECT_TRUE(*got == tar);
            // The text of the largest alone takes all of the smaller budget
            EXPECT_EQ(r.inputs_shared(), threads == 1 || budget == 0 ? 0u : budget >> 20 == 3 ? 39u : 40u);
            EXPECT_EQ(r.blocks_decoded(), r.index().blocks.size());
        }

    // The block that is read last cannot be read
    std::uint64_t last = 0;
    {
        const auto r = open(1, 0);
        for (const auto& b : r.index().blocks)
            last = std::max(last, b.offset);
    }
    std::vector<std::string> said;
    for (const unsigned threads : {1u, 4u}) {
        auto r = open(threads, 64u << 20);
        fs::testing::set_fault_hook(
            [&](fs::testing::IoOp op, const stdfs::path&, std::uint64_t offset, std::size_t) {
                return op == fs::testing::IoOp::read && offset == last ? EIO : 0;
            });
        const auto got = r.stream_bytes(file_of(r));
        fs::testing::set_fault_hook({});
        ASSERT_FALSE(got);
        said.push_back(got.error().message);
    }
    EXPECT_EQ(said[0], said[1]);

    auto r = open(4, 64u << 20);
    std::stop_source stop;
    stop.request_stop();
    const auto got = r.stream_bytes(file_of(r), stop.get_token());
    ASSERT_FALSE(got);
    EXPECT_EQ(got.error().code, ErrorCode::cancelled);
}

// A small document whose streams inflate to more than one block: they get
// blocks of their own, and reading it back holds one of them at a time. The
// last stream repeats the start of the first.
TEST(Decomposition, BulkyDocumentsAreReadABlockAtATime) {
    const Bytes pdf = pdf_with({zlib_stream(page_mask(9u << 20, 1)), zlib_stream(page_mask(9u << 20, 2)),
                                zlib_stream(page_mask(1u << 20, 1))});
    ASSERT_LT(pdf.size(), 1u << 20);
    TempDir t;
    put(t / "in/scan.pdf", pdf);
    const auto c = create(builtin("Balanced"), t / "in", t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    ASSERT_FALSE(applied(*c).empty()) << notes(*c);
    restores(t / "x.pkra", t / "in", t / "out");

    auto r = archive::ArchiveReader::open(t / "x.pkra");
    ASSERT_TRUE(r) << r.error().message;
    std::uint64_t raw = 0;
    for (const auto& b : r->index().blocks) {
        EXPECT_LE(b.raw_size, engine::kBulkBlock);
        raw += b.raw_size;
    }
    ASSERT_GT(raw, engine::kBulkBlock);
    for (const auto& s : r->index().streams) {
        std::uint64_t last = 0;
        for (const auto& range : s.chunks)
            for (std::uint64_t id = range.first; id < range.first + range.count; ++id) {
                const std::uint64_t block = r->index().chunks[static_cast<std::size_t>(id)].block;
                EXPECT_GE(block, last) << "a stream returns to an earlier block";
                last = block;
            }
    }
    std::vector<std::uint64_t> streams;
    for (const auto& e : r->index().entries)
        if (e.type == archive::EntryType::file)
            streams.push_back(e.stream);
    ASSERT_EQ(streams.size(), 1u);
    r->plan_streams(streams);
    r->decode_ahead(r->read_order(streams), 4, 512u << 20);
    r->set_stream_step(0);
    Bytes back;
    const auto read = r->read_stream(streams[0], [&](ByteSpan b) -> Status {
        back.insert(back.end(), b.begin(), b.end());
        return {};
    });
    ASSERT_TRUE(read) << read.error().message;
    EXPECT_EQ(back, pdf);
    EXPECT_EQ(r->blocks_decoded(), r->index().blocks.size());
    EXPECT_EQ(r->cached_bytes(), 0u);
}

// Its pictures are rebuilt before the blocks of the inflated data are read, and
// the block that holds them is gone by then.
TEST(Decomposition, PicturesOfABulkyDocumentLeaveNoBlock) {
    const Bytes pdf = pdf_with({zlib_stream(page_mask(9u << 20, 1)), photo(64, 12, 1),
                                zlib_stream(page_mask(9u << 20, 2)), photo(64, 12, 2)});
    TempDir t;
    put(t / "in/scan.pdf", pdf);
    const auto c = create(builtin("Balanced"), t / "in", t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    for (const unsigned threads : {1u, 2u, 4u}) {
        auto r = archive::ArchiveReader::open(t / "x.pkra");
        ASSERT_TRUE(r) << r.error().message;
        const auto& x = r->index();
        std::map<std::uint64_t, std::uint64_t> bulk; // blocks of the inflated data, by offset
        for (std::uint64_t i = 0; i < x.blocks.size(); ++i)
            if (x.blocks[static_cast<std::size_t>(i)].raw_size > (1u << 20))
                bulk.emplace(x.blocks[static_cast<std::size_t>(i)].offset, i);
        ASSERT_GE(bulk.size(), 2u);
        ASSERT_GT(x.blocks.size(), bulk.size()) << "the pictures have no block of their own";
        std::vector<std::uint64_t> streams;
        for (const auto& e : x.entries)
            if (e.type == archive::EntryType::file)
                streams.push_back(e.stream);
        ASSERT_EQ(streams.size(), 1u);
        r->plan_streams(streams);
        EXPECT_TRUE(r->plans_large_buffers());
        r->decode_ahead(r->read_order(streams), threads, 512u << 20);
        r->prefetch_derived(streams, threads, 16u << 20);
        r->set_stream_step(0);
        std::size_t reads = 0;
        std::uint64_t held = 0, before = 0; // bytes at each read, and blocks decoded before the first
        fs::testing::set_fault_hook(
            [&](fs::testing::IoOp op, const stdfs::path&, std::uint64_t offset, std::size_t) {
                if (op == fs::testing::IoOp::read && bulk.contains(offset)) {
                    if (reads++ == 0)
                        before = r->blocks_decoded();
                    held = std::max(held, r->cached_bytes());
                }
                return 0;
            });
        Bytes back;
        const auto read = r->read_stream(streams[0], [&](ByteSpan b) -> Status {
            back.insert(back.end(), b.begin(), b.end());
            return {};
        });
        fs::testing::set_fault_hook({});
        ASSERT_TRUE(read) << read.error().message;
        EXPECT_TRUE(back == pdf) << threads << " threads";
        EXPECT_GE(reads, bulk.size());
        EXPECT_EQ(before, x.blocks.size() - bulk.size()) << threads << " threads: pictures left for later";
        EXPECT_EQ(held, 0u) << threads << " threads: blocks held while another is read";
    }
}

// Files of the kinds whose transforms take time, with copies, text, and a file
// that is larger than all others.
void put_many_files(const stdfs::path& in) {
    for (unsigned i = 0; i < 12; ++i) {
        put(in / std::format("a/{}.docx", i),
            zip_file({{"word/document.xml", page_mask(40000 + 1000 * i, i), true},
                      {"word/media/image1.jpg", photo(20, 12, i), false}}));
        put(in / std::format("b/{}.gz", i), gzip_member(page_mask(60000, 100 + i), 9));
        put(in / std::format("c/{}.pdf", i),
            pdf_with({zlib_stream(page_mask(50000, 200 + i)), photo(16, 12, i)}));
        put(in / std::format("d/{}.txt", i), text(300 + i));
        put(in / std::format("f/{}.jpg", i), photo(40 + i, 12, 50 + i));
    }
    put(in / "b/copy.gz", read_file(in / "b/3.gz"));
    put(in / "c/large.pdf", pdf_with({zlib_stream(page_mask(3u << 20, 1), 1), photo(128, 12, 77),
                                      zlib_stream(pattern(300000, 5))}));
    put(in / "e/outer.zip", zip_in_zip());
}

// Files are searched side by side, and the archive does not depend on it.
TEST(SearchAhead, TheArchiveIsTheSameWithAnyNumberOfThreads) {
    TempDir t;
    put_many_files(t / "in");
    for (const char* name : {"Balanced", "Maximum"}) {
        const auto one = create(builtin(name), t / "in", t / "1.pkra", 1);
        ASSERT_TRUE(one) << one.error().message;
        EXPECT_GT(applied(*one).size(), 30u) << notes(*one);
        const Bytes want = read_file(t / "1.pkra");
        for (const unsigned threads : {2u, 3u, 8u}) {
            const auto out = t.path() / std::format("{}.pkra", threads);
            const auto many = create(builtin(name), t / "in", out, threads);
            ASSERT_TRUE(many) << many.error().message;
            EXPECT_TRUE(read_file(out) == want) << name << ", " << threads << " threads";
            EXPECT_EQ(notes(*many), notes(*one)) << name << ", " << threads << " threads";
            stdfs::remove(out);
        }
        restores(t / "1.pkra", t / "in", t.path() / name);
        stdfs::remove(t / "1.pkra");
    }
}

class SinkThatCounts final : public engine::DecompositionSink {
public:
    Result<std::uint64_t> store(const Bytes& b, const analysis::Classification&) override {
        h_.update(b);
        return next_++;
    }
    Result<std::uint64_t> derive(const StreamTransform& tf, Bytes params, std::vector<std::uint64_t> inputs,
                                 std::uint64_t size, const Digest256& digest) override {
        h_.update(as_bytes(std::format("{} {} {}", tf.info().key, inputs.size(), size)));
        h_.update(params);
        h_.update(digest);
        return next_++;
    }
    Digest256 digest() { return h_.finalize(); }

private:
    Blake3 h_;
    std::uint64_t next_ = 0;
};

struct Searched {
    Digest256 digest{};
    std::uint64_t left = 0; // bytes found and not used
};

Searched search_with(const Bytes& file, std::string_view name, const config::Profile& p,
                     const engine::OptimizerConfig& guard, engine::Findings* found) {
    SinkThatCounts sink;
    std::vector<engine::TransformRecord> records;
    std::vector<engine::SkippedCandidate> skipped;
    engine::Decomposer d(sink, records, p, name, std::nullopt, {}, file.size(), 2, &guard, &skipped);
    d.use(found);
    const Digest256 digest = Blake3::hash(file);
    const auto id = d.put(file, analysis::classify(file, file.size(), name), &digest, 0, {});
    EXPECT_TRUE(id) << id.error().message;
    return {sink.digest(), found ? found->bytes() : 0};
}

// What is found saves the caller its work, and changes nothing when the file is
// another one by then. Text, and one of two copies, are left to the caller.
TEST(SearchAhead, WhatIsFoundIsUsedForTheSameBytesOnly) {
    TempDir t;
    put_many_files(t / "in");
    const config::Profile p = builtin("Balanced");
    const auto guard = engine::make_optimizer_config(p, true, std::chrono::steady_clock::now());
    const std::vector<std::string> names{"a/0.docx",    "b/3.gz",  "d/5.txt",  "b/copy.gz",
                                         "c/1.pdf",     "b/4.gz",  "a/7.docx", "c/large.pdf",
                                         "e/outer.zip", "f/1.jpg", "f/2.jpg",  "f/3.jpg"};
    std::vector<stdfs::path> paths;
    std::vector<engine::SearchAhead::File> files;
    paths.reserve(names.size());
    for (const auto& n : names) {
        paths.push_back(t / "in" / n);
        files.push_back({&paths.back(), n, stdfs::file_size(paths.back())});
    }
    for (const std::uint64_t budget : {std::uint64_t{1} << 30, std::uint64_t{600} << 10}) {
        engine::SearchAhead ahead(files, p, guard, false, 0, 3, budget, {});
        std::size_t found = 0, copies = 0;
        for (std::size_t i = 0; i < names.size(); ++i) {
            SCOPED_TRACE(names[i] + std::format(", {} bytes", budget));
            const auto f = ahead.take(i);
            const bool large = files[i].size > budget / 8;
            EXPECT_EQ(large, budget < (1u << 30) && i == 7);
            if (names[i] == "d/5.txt" || large) {
                EXPECT_EQ(f, nullptr);
                continue;
            }
            const Bytes file = read_file(paths[i]);
            const Searched plain = search_with(file, names[i], p, guard, nullptr);
            if (!f) // the caller was first
                continue;
            ++found;
            copies += names[i] == "b/3.gz" || names[i] == "b/copy.gz" ? 1 : 0;
            const std::uint64_t held = f->bytes();
            EXPECT_GT(held, 0u);
            Bytes other = file;
            other.back() ^= 1;
            EXPECT_EQ(search_with(other, names[i], p, guard, f.get()).digest,
                      search_with(other, names[i], p, guard, nullptr).digest);
            const Searched with = search_with(file, names[i], p, guard, f.get());
            EXPECT_EQ(with.digest, plain.digest);
            EXPECT_LT(with.left, held);
        }
        EXPECT_GE(found, 4u);
        EXPECT_LE(copies, 1u);
    }
}

// A sink that holds one part already.
class SinkThatHolds final : public engine::DecompositionSink {
public:
    explicit SinkThatHolds(const Bytes& part) : held_(Blake3::hash(part)) {}
    Result<std::uint64_t> store(const Bytes&, const analysis::Classification&) override { return ++next_; }
    Result<std::uint64_t> derive(const StreamTransform&, Bytes, std::vector<std::uint64_t>, std::uint64_t,
                                 const Digest256&) override {
        return ++next_;
    }
    bool shares_parts() const override { return true; }
    std::optional<std::uint64_t> find(const Digest256& d, std::uint64_t,
                                      const analysis::Classification&) override {
        return d == held_ ? std::optional<std::uint64_t>(0) : std::nullopt;
    }

private:
    Digest256 held_;
    std::uint64_t next_ = 0;
};

// The parts behind one that the archive holds are not searched again.
TEST(SearchAhead, WhatIsFoundServesAFileThatSharesAPart) {
    std::vector<Bytes> parts;
    for (unsigned i = 0; i < 4; ++i)
        parts.push_back(gzip_member(page_mask(60000, 300 + i), 9));
    Bytes large(300000); // the file may expand to more than the parts can
    std::mt19937 g(7);
    std::ranges::generate(large, [&] { return static_cast<std::uint8_t>(g() >> 24); });
    const Bytes file = zip_file({{"0.gz", parts[0], false},
                                 {"1.gz", parts[1], false},
                                 {"2.gz", parts[2], false},
                                 {"3.gz", parts[3], false},
                                 {"large.bin", large, false}});
    const config::Profile p = builtin("Balanced");
    const auto cls = analysis::classify(file, file.size(), "x.zip");
    const Digest256 digest = Blake3::hash(file);
    engine::Findings found;
    const auto search = [&](const Bytes& held, bool fill) {
        SinkThatHolds sink(held);
        std::vector<engine::TransformRecord> records;
        engine::Decomposer d(sink, records, p, "x.zip", std::nullopt, {}, file.size(), 1);
        if (fill)
            d.fill(found);
        else
            d.use(&found);
        const auto id = d.put(file, cls, &digest, 0, {});
        EXPECT_TRUE(id) << id.error().message;
    };
    search({}, true);
    EXPECT_GE(found.bytes(), 4 * 60000u);
    search(parts[1], false);
    EXPECT_GE(found.bytes(), 60000u); // what was found for the part that is held
    EXPECT_LT(found.bytes(), 2 * 60000u);
}

// What the DEFLATE streams of a WOFF file hold are the tables of a font, which say nothing of that.
TEST(Decomposition, TheTablesOfAWebFontAreAFont) {
    Bytes font{'w', 'O', 'F', 'F'};
    font.resize(44 + 2 * 20, 0);
    for (const std::uint8_t seed : {std::uint8_t{3}, std::uint8_t{4}}) {
        Bytes table = pattern(60000, seed);
        for (auto& c : table)
            c &= 15;
        const Bytes z = zlib_stream(table);
        font.insert(font.end(), z.begin(), z.end());
    }
    config::Profile p = builtin("Balanced");
    for (auto& [key, setting] : p.codecs)
        setting.enabled = key == "lzma2" || key == "store";
    const auto made = run("a.woff", font, p);
    ASSERT_TRUE(made);
    EXPECT_TRUE(std::ranges::any_of(made->report.decisions, [](const auto& d) {
        return d.setting == "fonts: pb 1";
    })) << notes(made->report);
}

// SearchAhead holds the files within its budget by what they say here.
TEST(SearchAhead, WhatFillingTakesIsTold) {
    const Bytes file = zip_file({{"0.gz", gzip_member(page_mask(60000, 1), 9), false},
                                 {"1.gz", gzip_member(page_mask(70000, 2), 9), false}});
    const config::Profile p = builtin("Balanced");
    const auto guard = engine::make_optimizer_config(p, true, std::chrono::steady_clock::now());
    SinkThatCounts sink;
    std::vector<engine::TransformRecord> records;
    std::vector<engine::SkippedCandidate> skipped;
    engine::Findings found;
    std::mutex m;
    std::int64_t taken = 0, most = 0;
    found.watch([&](std::int64_t more) {
        const std::lock_guard lock(m);
        taken += more;
        most = std::max(most, taken);
    });
    engine::Decomposer d(sink, records, p, "x.zip", std::nullopt, {}, file.size(), 2, &guard, &skipped);
    d.fill(found);
    ASSERT_TRUE(d.put(file, analysis::classify(file, file.size(), "x.zip"), nullptr, 0, {}));
    EXPECT_GE(found.bytes(), 130000u);
    EXPECT_GE(taken, static_cast<std::int64_t>(found.bytes()));
    EXPECT_GT(most, taken + (1 << 20)); // the encoders of the measurements
}

// Nothing is waited for when the caller skips files or the job ends.
TEST(SearchAhead, EndsAtOnceWhenItIsNotNeeded) {
    TempDir t;
    put_many_files(t / "in");
    const config::Profile p = builtin("Balanced");
    const auto guard = engine::make_optimizer_config(p, true, std::chrono::steady_clock::now());
    std::vector<stdfs::path> paths;
    std::vector<engine::SearchAhead::File> files;
    paths.reserve(12);
    for (unsigned i = 0; i < 12; ++i) {
        paths.push_back(t.path() / std::format("in/a/{}.docx", i));
        files.push_back({&paths.back(), "x.docx", stdfs::file_size(paths.back())});
    }
    files[5].size += 9; // it was larger when it was listed
    {
        engine::SearchAhead ahead(files, p, guard, true, 0, 4, 4u << 20, {});
        (void)ahead.take(2);
        EXPECT_EQ(ahead.take(5), nullptr);
        (void)ahead.take(11);
    }
    {
        engine::SearchAhead one(files, p, guard, true, 0, 1, 4u << 20, {});
        EXPECT_EQ(one.take(0), nullptr);
    }
    std::stop_source stop;
    engine::SearchAhead ahead(files, p, guard, true, 0, 4, 4u << 20, stop.get_token());
    stop.request_stop();
    for (std::size_t i = 0; i < files.size(); ++i)
        (void)ahead.take(i);
}

// The window moves on: files behind what it holds at once are rebuilt ahead
// too, also when some of them are skipped or read twice.
TEST(Decomposition, FilesAreRebuiltAheadToTheEnd) {
    TempDir t;
    constexpr unsigned kFiles = 40;
    for (unsigned i = 0; i < kFiles; ++i) {
        Bytes b = pattern(100000 + i, static_cast<std::uint8_t>(i));
        for (auto& c : b)
            c &= 15; // packs to half of it
        put(t.path() / std::format("in/{}.gz", i), gzip_member(b, 9));
    }
    config::Profile p = builtin("Balanced");
    p.optimization.transform_guard = false;
    p.dictionaries.enabled = false; // a stream whose block needs one is left to the reader
    p.solid.block_mib = 1;
    const auto c = create(p, t / "in", t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    ASSERT_EQ(applied(*c).size(), kFiles) << notes(*c);
    for (const bool skip : {false, true})
        for (const unsigned threads : {2u, 8u}) {
            auto r = archive::ArchiveReader::open(t / "x.pkra");
            ASSERT_TRUE(r) << r.error().message;
            std::vector<std::uint64_t> streams;
            std::map<std::uint64_t, std::string> names;
            for (const auto& e : r->index().entries)
                if (e.type == archive::EntryType::file) {
                    streams.push_back(e.stream);
                    names[e.stream] = e.name;
                }
            streams.push_back(streams[streams.size() - 3]);
            r->plan_streams(streams);
            r->decode_ahead(r->read_order(streams), threads, 64u << 20);
            r->prefetch_derived(streams, threads, 768u << 10); // a third of the files
            std::size_t reads = 0;
            for (std::size_t step = 0; step < streams.size(); ++step) {
                r->set_stream_step(step);
                if (skip && step % 4 == 1)
                    continue;
                const auto got = r->stream_bytes(streams[step]);
                ASSERT_TRUE(got) << got.error().message;
                EXPECT_TRUE(*got == read_file(t / "in" / names[streams[step]])) << step;
                ++reads;
            }
            EXPECT_EQ(r->streams_ahead(), reads) << threads << " threads";
            EXPECT_LE(r->blocks_decoded(), r->index().blocks.size());
        }
}
