// Container decomposition and recursion (Section 11, D-0033): container-split
// separates TAR members, stored ZIP entries, and nested sub-streams exactly;
// archives decompose containers level by level (ZIP-based documents, tar.gz,
// ZIP in ZIP) within the profile's depth and expansion limits, restore every
// file bit-exactly, and stay deterministic.
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/profile.hpp"
#include "engine/analyze.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/verify.hpp"
#include "transforms/transforms.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <tuple>

using namespace packer;
using namespace packer::testdata;
namespace stdfs = std::filesystem;

namespace {

const StreamTransform& tf() { return transforms::container_split(); }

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

Bytes jpeg() { return read_file(stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg/baseline-444.jpg"); }

// An ar archive (static library) of the named members.
Bytes ar_file(const std::vector<std::pair<std::string, Bytes>>& members) {
    std::string out = "!<arch>\n";
    for (const auto& [name, data] : members) {
        out += std::format("{:<16}{:<12}{:<6}{:<6}{:<8}{:<10}`\n", name, 0, 0, 0, 644, data.size());
        out.append(data.begin(), data.end());
        if (data.size() & 1) out += '\n';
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
    for (std::size_t i = 0; i < n; ++i) b.push_back(body[i] & 7);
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
    EXPECT_EQ(out->note, "TAR: 2 pieces separated (1600 bytes), skeleton " + std::to_string(tar.size() - 1600) + " bytes");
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
    Bytes sfx(700, 'M');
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
    for (std::size_t i = zip.size() - 6; i < zip.size() - 2; ++i) zip[i] = 0xFF;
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

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ = stdfs::temp_directory_path() / ("packer-dc-" + std::to_string(rd()) + std::to_string(rd()));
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

void put(const stdfs::path& p, const Bytes& b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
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

Bytes tar_gz() { return gzip_member(tar_file({{"photo.jpg", jpeg()}, {"notes.txt", text(5000)}}), 6, "bundle.tar"); }

Bytes stored_jpeg_zip() { return zip_file({{"photo.jpg", jpeg(), false}, {"readme.txt", text(5000), true}}); }

Bytes zip_in_zip() {
    const Bytes inner = zip_file({{"photo.jpg", jpeg(), false}, {"a.txt", text(50), false}});
    return zip_file({{"inner.zip", inner, false}, {"b.txt", text(5000), true}});
}

Result<engine::CreateReport> create(const config::Profile& p, const stdfs::path& in, const stdfs::path& out,
                                    unsigned threads = 0) {
    engine::CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = p;
    o.threads = threads;
    o.deterministic = true;
    engine::Progress pr;
    return engine::create_archive(o, pr);
}

using Step = std::tuple<std::string, std::string, std::uint32_t>; // method, part, depth

std::vector<Step> applied(const engine::CreateReport& r) {
    std::vector<Step> v;
    for (const auto& t : r.transforms)
        if (t.applied) v.emplace_back(t.method, t.part, t.depth);
    return v;
}

std::string notes(const engine::CreateReport& r) {
    std::string s;
    for (const auto& t : r.transforms)
        s += std::format("{} [{}] d{} {}: {}\n", t.method, t.part, t.depth, t.applied ? "applied" : "-", t.note);
    return s;
}

std::uint32_t max_depth(const stdfs::path& archive) {
    auto r = archive::ArchiveReader::open(archive);
    EXPECT_TRUE(r) << r.error().message;
    std::uint32_t d = 0;
    if (r)
        for (std::uint64_t i = 0; i < r->index().streams.size(); ++i) d = std::max(d, r->graph().depth(i));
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
        if (!e.is_regular_file()) continue;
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
    if (!c) return std::nullopt;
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
    EXPECT_EQ(applied(r->report), (std::vector<Step>{{"deflate-rebuild", "", 1},
                                                     {"container-split", "2", 2},
                                                     {"jpeg-brunsli", "2/2", 3}}))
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
    EXPECT_EQ(applied(r->report), (std::vector<Step>{{"deflate-rebuild", "", 1},
                                                     {"container-split", "2", 2},
                                                     {"jpeg-brunsli", "2/2", 3}}))
        << notes(r->report);
    EXPECT_EQ(r->depth, 3u);
}

TEST(Decomposition, StoredZipEntriesAreSeparatedAndTheSkeletonRebuilt) {
    // The stored image is separated and repacked; the skeleton keeps the
    // deflated text entry, which deflate-rebuild then inflates.
    const auto r = run("photos.zip", stored_jpeg_zip());
    ASSERT_TRUE(r);
    EXPECT_EQ(applied(r->report), (std::vector<Step>{{"container-split", "", 1},
                                                     {"deflate-rebuild", "1", 2},
                                                     {"jpeg-brunsli", "2", 2}}))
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
    EXPECT_EQ(tar->report.transforms[0].note, "not applied: none of the 2 TAR pieces has a transformation to try");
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
    for (const auto& d : c->decisions) EXPECT_EQ(d.lane, "object");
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
    EXPECT_EQ(zip->report.transforms.front().note,
              "not applied: the nesting depth limit (resources.max_nesting_depth) leaves no level to transform its "
              "pieces")
        << notes(zip->report);
}

// Section 15.5: depth rules limit nested processing per format (e.g. the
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
    for (const auto& s : applied(two->report)) EXPECT_NE(std::get<0>(s), "jpeg-brunsli") << notes(two->report);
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

TEST(Decomposition, AnalyzeEstimatesTheDecomposedArchive) {
    // analyze decomposes candidate streams as create does, so a sample budget
    // covering everything gives an estimate of the real archive.
    TempDir t;
    put(t / "in/report.docx", docx());
    put(t / "in/bundle.tar.gz", tar_gz());
    put(t / "in/photos.zip", stored_jpeg_zip());
    put(t / "in/outer.zip", zip_in_zip());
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
    auto c = create(p, t / "in", t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_LE(e.size_low, c->archive_bytes);
    EXPECT_GE(e.size_high, c->archive_bytes);
    EXPECT_LT(std::abs(static_cast<double>(e.size_expected) - static_cast<double>(c->archive_bytes)), 512.0)
        << e.size_expected << " vs " << c->archive_bytes;
}
