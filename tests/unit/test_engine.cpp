// Engine jobs: creation, extraction safety, verification, and
// policy reporting. Archives with hostile contents are crafted directly with
// the writer, since a real file system cannot produce them.
#include "archive/pipeline.hpp"
#include "archive/writer.hpp"
#include "codecs/codecs.hpp"
#include "config/profile.hpp"
#include "engine/content_map.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/report_json.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "registry/method_ids.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <latch>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <stop_token>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace packer;
using namespace packer::engine;
namespace stdfs = std::filesystem;

namespace {

using packer::testsupport::TempDir;

void put(const stdfs::path& p, std::string_view s) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}

std::string get(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

config::Profile profile() {
    return *config::find_builtin("Balanced");
}

Result<CreateReport> make(const std::vector<stdfs::path>& inputs, const stdfs::path& out) {
    CreateOptions o;
    o.inputs = inputs;
    o.output = out;
    o.profile = profile();
    Progress p;
    return create_archive(o, p);
}

Result<ExtractReport> unpack(ExtractOptions o) {
    Progress p;
    return extract_archive(o, p);
}

// An entry for crafted archives: parent is the 1-based index of a directory
// (0 = root); files carry content.
struct Spec {
    std::string name;
    std::uint64_t parent = 0;
    archive::EntryType type = archive::EntryType::file;
    std::string content;
};

void craft(const stdfs::path& path, const std::vector<Spec>& specs, const BlockMethod* method = nullptr,
           std::uint16_t fake_method = 0) {
    using namespace archive;
    WriterOptions wo;
    auto w = ArchiveWriter::create(path, wo);
    ASSERT_TRUE(w) << w.error().message;
    Bytes block;
    for (const auto& s : specs)
        block.insert(block.end(), s.content.begin(), s.content.end());
    std::uint64_t block_id = 0;
    if (!block.empty()) {
        const StageSpec spec{method ? method : &codecs::store(),
                             method ? default_params(method->info()) : ParamValues{}};
        auto eb = encode_block(block, std::span(&spec, 1), {});
        ASSERT_TRUE(eb);
        if (fake_method)
            eb->stages[0].method = {fake_method, 1};
        auto id = w->add_block(*eb);
        ASSERT_TRUE(id) << id.error().message;
        block_id = *id;
    }
    std::uint64_t off = 0;
    for (const auto& s : specs) {
        Entry e;
        e.name = s.name;
        e.parent = s.parent;
        e.type = s.type;
        if (s.type == EntryType::file) {
            StreamDesc sd;
            sd.size = s.content.size();
            if (!s.content.empty()) {
                ChunkDesc c;
                c.block = block_id;
                c.offset = off;
                c.length = s.content.size();
                c.digest = Blake3::hash(as_bytes(s.content));
                sd.chunks.push_back({w->index().chunks.size(), 1});
                w->index().chunks.push_back(c);
            }
            off += s.content.size();
            e.stream = w->index().streams.size();
            w->index().streams.push_back(sd);
            e.size = s.content.size();
            e.digest = Blake3::hash(as_bytes(s.content));
        }
        w->index().entries.push_back(std::move(e));
    }
    auto f = w->finish();
    ASSERT_TRUE(f) << f.error().message;
}

bool contains(const std::vector<ItemIssue>& v, std::string_view text) {
    for (const auto& i : v)
        if (i.message.find(text) != std::string::npos || i.path.find(text) != std::string::npos)
            return true;
    return false;
}

} // namespace

TEST(Engine, CreateVerifyExtractRoundTrip) {
    TempDir t;
    put(t / "in/a.txt", "alpha");
    put(t / "in/sub/b.txt", std::string(100000, 'b'));
    stdfs::create_directories(t / "in/empty");
    auto c = make({t / "in"}, t / "x.pkra");
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_EQ(c->files, 2u);
    EXPECT_EQ(c->directories, 3u);
    EXPECT_TRUE(c->post_write_verified);

    Progress p;
    auto v = verify_archive(t / "x.pkra", {}, p);
    ASSERT_TRUE(v);
    EXPECT_TRUE(v->ok());
    EXPECT_EQ(v->bytes_checked, 100005u);

    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    auto x = unpack(o);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(get(t / "out/in/a.txt"), "alpha");
    EXPECT_EQ(get(t / "out/in/sub/b.txt"), std::string(100000, 'b'));
    EXPECT_TRUE(stdfs::is_directory(t / "out/in/empty"));
}

TEST(Engine, TheSecondIndexCopyCanBeLeftOut) {
    TempDir t;
    for (int i = 0; i < 50; ++i)
        put(t / "in" / ("f" + std::to_string(i) + ".txt"), "file " + std::to_string(i));
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "two.pkra";
    o.profile = profile();
    o.deterministic = true;
    Progress p;
    auto two = create_archive(o, p);
    ASSERT_TRUE(two) << two.error().message;
    o.output = t / "one.pkra";
    o.profile.verification.redundant_index = false;
    auto one = create_archive(o, p);
    ASSERT_TRUE(one) << one.error().message;
    auto r2 = archive::ArchiveReader::open(t / "two.pkra");
    auto r1 = archive::ArchiveReader::open(t / "one.pkra");
    ASSERT_TRUE(r2 && r1);
    EXPECT_NE(r2->trailer().secondary_index_offset, 0u);
    EXPECT_EQ(r1->trailer().secondary_index_offset, 0u);
    EXPECT_EQ(stdfs::file_size(t / "two.pkra") - stdfs::file_size(t / "one.pkra"),
              r2->trailer().index_record_size);
    ExtractOptions x;
    x.archive = t / "one.pkra";
    x.destination = t / "out";
    auto e = unpack(x);
    ASSERT_TRUE(e) << e.error().message;
    EXPECT_TRUE(e->ok());
    EXPECT_EQ(get(t / "out/in/f7.txt"), "file 7");
}

TEST(Engine, ExistingFilePolicies) {
    TempDir t;
    put(t / "in/a.txt", "new");
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));
    put(t / "out/in/a.txt", "old");
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    auto x = unpack(o); // default: fail
    ASSERT_TRUE(x);
    EXPECT_FALSE(x->ok());
    EXPECT_EQ(get(t / "out/in/a.txt"), "old");

    o.existing = ExistingPolicy::skip;
    x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(x->skipped, 1u);
    EXPECT_EQ(get(t / "out/in/a.txt"), "old");

    o.existing = ExistingPolicy::overwrite;
    x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(get(t / "out/in/a.txt"), "new");
}

// An interrupted extraction continues: complete files are kept (by size and
// digest, not by name), anything else is rewritten, and kept files still get
// their recorded metadata.
TEST(Engine, ResumeKeepsCompleteFilesAndRewritesTheRest) {
    TempDir t;
    put(t / "in/a.txt", "alpha");
    put(t / "in/b.txt", std::string(70000, 'b'));
    put(t / "in/sub/c.txt", "gamma");
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    auto x = unpack(o);
    ASSERT_TRUE(x && x->ok());
    const auto stamp = stdfs::last_write_time(t / "out/in/a.txt");
    // a.txt complete but its timestamp not yet restored; b.txt the same size
    // with other bytes; c.txt never written.
    stdfs::last_write_time(t / "out/in/a.txt", stamp - std::chrono::hours(48));
    put(t / "out/in/b.txt", std::string(70000, 'x'));
    stdfs::remove(t / "out/in/sub/c.txt");

    o.existing = ExistingPolicy::resume;
    x = unpack(o);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(x->files, 3u);
    EXPECT_EQ(x->resumed, 1u);
    EXPECT_EQ(x->skipped, 0u);
    EXPECT_EQ(x->bytes_written, 70005u);
    EXPECT_EQ(get(t / "out/in/a.txt"), "alpha");
    EXPECT_EQ(get(t / "out/in/b.txt"), std::string(70000, 'b'));
    EXPECT_EQ(get(t / "out/in/sub/c.txt"), "gamma");
    EXPECT_EQ(stdfs::last_write_time(t / "out/in/a.txt"), stamp);

    // Everything in place: nothing is written.
    x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(x->resumed, 3u);
    EXPECT_EQ(x->bytes_written, 0u);
}

TEST(Engine, DryRunWritesNothing) {
    TempDir t;
    put(t / "in/a.txt", "a");
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    o.dry_run = true;
    auto x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(x->files, 1u);
    EXPECT_FALSE(stdfs::exists(t / "out"));
}

TEST(Engine, SelectiveExtraction) {
    TempDir t;
    put(t / "in/keep/k.txt", "k");
    put(t / "in/drop/d.txt", "d");
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    o.select = {"in/keep"};
    auto x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(stdfs::exists(t / "out/in/keep/k.txt"));
    EXPECT_FALSE(stdfs::exists(t / "out/in/drop"));
    o.select = {"in/missing"};
    auto bad = unpack(o);
    ASSERT_FALSE(bad);
    EXPECT_EQ(bad.error().code, ErrorCode::not_found);
}

TEST(Engine, UnsafeNamesAreRejectedOrMappedNeverEscape) {
    TempDir t;
    craft(t / "x.pkra", {{"..", 0, archive::EntryType::file, "dotdot"},
                         {"a/b", 0, archive::EntryType::file, "slash"},
                         {"a\\b", 0, archive::EntryType::file, "backslash"},
                         {"a_b", 0, archive::EntryType::file, "under"},
#if defined(_WIN32)
                         {"CON", 0, archive::EntryType::file, "device"},
                         {"x:stream", 0, archive::EntryType::file, "ads"},
                         {"dot.", 0, archive::EntryType::file, "trailing"},
#endif
                         {"ok.txt", 0, archive::EntryType::file, "fine"}});
    stdfs::create_directories(t / "out");
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    o.continue_on_error = true;
    auto x = unpack(o);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_FALSE(x->ok());
    EXPECT_TRUE(contains(x->failures, "relative path component"));
    EXPECT_TRUE(contains(x->failures, "path separator"));
    EXPECT_EQ(get(t / "out/ok.txt"), "fine");
    EXPECT_EQ(get(t / "out/a_b"), "under");
    // Nothing was written outside the destination.
    EXPECT_FALSE(stdfs::exists(t.path() / "dotdot"));
    std::size_t n = 0;
    for (auto& e : stdfs::recursive_directory_iterator(t / "out"))
        n += e.is_regular_file();
#if defined(_WIN32)
    EXPECT_EQ(n, 2u);
#else
    // On POSIX, backslash is a valid ordinary filename character.
    EXPECT_EQ(get(t / "out/a\\b"), "backslash");
    EXPECT_EQ(n, 3u);
#endif

    // Mapping can itself create collisions ("a/b" maps to "a_b", colliding
    // with existing "a_b"); they are detected and resolved by collision policy.
    o.names = NamePolicy::map;
    o.destination = t / "mapped";
    x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(contains(x->failures, "collides"));
    o.collisions = CollisionPolicy::rename;
    o.destination = t / "mapped-renamed";
    x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(get(t / "mapped-renamed/__"), "dotdot");
    EXPECT_EQ(get(t / "mapped-renamed/a_b"), "slash");
    EXPECT_TRUE(contains(x->warnings, "renamed to"));
#if defined(_WIN32)
    EXPECT_EQ(get(t / "mapped-renamed/a_b (2)"), "backslash");
    EXPECT_EQ(get(t / "mapped-renamed/a_b (3)"), "under");
    EXPECT_EQ(get(t / "mapped-renamed/CON_"), "device");
    EXPECT_EQ(get(t / "mapped-renamed/x_stream"), "ads");
#else
    EXPECT_EQ(get(t / "mapped-renamed/a\\b"), "backslash");
    EXPECT_EQ(get(t / "mapped-renamed/a_b (2)"), "under");
#endif
}

// Every selected item gets one outcome - restored, restored
// with differences, skipped, failed, or not reached - with the messages
// about it; the JSON report counts them and lists the items.
TEST(Engine, EveryExtractedItemHasAnOutcome) {
    using archive::EntryType;
    TempDir t;
    craft(t / "x.pkra", {{"d", 0, EntryType::directory, ""},
                         {"kept.txt", 1, EntryType::file, "new"},
                         {"fresh.txt", 1, EntryType::file, "fresh"},
                         {"a/b", 1, EntryType::file, "mapped"},
                         {"dev", 1, EntryType::special, ""},
                         {"link", 1, EntryType::symlink, ""}});
    put(t / "out/d/kept.txt", "old");
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    o.existing = ExistingPolicy::skip;
    o.names = NamePolicy::map;
    auto x = unpack(o);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_TRUE(x->ok());
    using enum ItemOutcome;
    ASSERT_EQ(x->items.size(), 6u);
    const std::vector<ItemOutcome> want = {restored, skipped, restored, differs, skipped, skipped};
    for (std::size_t i = 0; i < want.size(); ++i) {
        EXPECT_EQ(x->items[i].entry, i);
        EXPECT_EQ(x->items[i].outcome, want[i]) << x->items[i].path;
    }
    EXPECT_EQ(x->items[3].path, "d/a/b");
    EXPECT_EQ(x->items[4].type, EntryType::special);
    EXPECT_EQ(x->count(restored), 2u);
    EXPECT_EQ(x->count(differs), 1u);
    EXPECT_EQ(x->count(skipped), 3u);
    EXPECT_EQ(x->count(failed), 0u);
    const auto notes = item_notes(*x);
    ASSERT_EQ(notes.size(), 6u);
    EXPECT_TRUE(notes[0].empty());
    ASSERT_EQ(notes[1].size(), 1u);
    EXPECT_NE(notes[1][0].find("already exists; skipped"), std::string::npos);
    ASSERT_EQ(notes[3].size(), 1u);
    EXPECT_NE(notes[3][0].find("renamed to 'a_b'"), std::string::npos);
    EXPECT_NE(notes[5][0].find("link policy: skip"), std::string::npos);
    EXPECT_EQ(get(t / "out/d/kept.txt"), "old");
    EXPECT_EQ(get(t / "out/d/a_b"), "mapped");

    auto j = nlohmann::json::parse(extract_report_json(*x, o.archive));
    EXPECT_EQ(j["outcomes"]["restored"], 2);
    EXPECT_EQ(j["outcomes"]["restored_with_differences"], 1);
    EXPECT_EQ(j["outcomes"]["skipped"], 3);
    EXPECT_EQ(j["outcomes"]["failed"], 0);
    EXPECT_EQ(j["outcomes"]["not_reached"], 0);
    EXPECT_FALSE(j["items_complete"].get<bool>());
    ASSERT_EQ(j["items"].size(), 4u); // the restored ones are counted, not listed
    EXPECT_EQ(j["items"][1]["path"], "d/a/b");
    EXPECT_EQ(j["items"][1]["outcome"], "restored_with_differences");
    EXPECT_EQ(j["items"][1]["notes"][0].get<std::string>().find("renamed to"), 0u);
    EXPECT_EQ(j["items"][2]["type"], "special");
    j = nlohmann::json::parse(extract_report_json(*x, o.archive, true));
    ASSERT_EQ(j["items"].size(), 6u);
    EXPECT_EQ(j["items"][0]["outcome"], "restored");

    // Stopping at the first failure leaves the rest not reached.
    o.existing = ExistingPolicy::fail;
    x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(x->stopped_early);
    const std::vector<ItemOutcome> stopped = {restored,    failed,      not_reached,
                                              not_reached, not_reached, not_reached};
    ASSERT_EQ(x->items.size(), 6u);
    for (std::size_t i = 0; i < stopped.size(); ++i)
        EXPECT_EQ(x->items[i].outcome, stopped[i]) << x->items[i].path;
    EXPECT_EQ(x->count(not_reached), 4u);

    // A selection reports only the selected entries (and their folders).
    o.existing = ExistingPolicy::overwrite;
    o.select = {"d/fresh.txt"};
    o.destination = t / "selected";
    x = unpack(o);
    ASSERT_TRUE(x);
    ASSERT_EQ(x->items.size(), 2u);
    EXPECT_EQ(x->items[0].path, "d");
    EXPECT_EQ(x->items[1].path, "d/fresh.txt");
    EXPECT_EQ(x->count(restored), 2u);
}

TEST(Engine, CaseCollisionsAreDetected) {
    TempDir t;
    craft(t / "x.pkra", {{"Name.txt", 0, archive::EntryType::file, "upper"},
                         {"name.txt", 0, archive::EntryType::file, "lower"},
                         {"exact", 0, archive::EntryType::file, "1"},
                         {"exact", 0, archive::EntryType::file, "2"}});
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    o.continue_on_error = true;
    auto x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(contains(x->failures, "collides"));
    o.collisions = CollisionPolicy::rename;
    o.destination = t / "renamed";
    x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(get(t / "renamed/exact (2)"), "2");
#if defined(_WIN32) || defined(__APPLE__)
    EXPECT_EQ(get(t / "renamed/name (2).txt"), "lower");
#endif
}

#if defined(_WIN32)
TEST(Engine, NeverWritesThroughAnExistingJunction) {
    TempDir t;
    put(t / "in/d/secret.txt", "payload");
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));
    // Destination already holds "in" as a junction pointing elsewhere.
    stdfs::create_directories(t / "elsewhere");
    stdfs::create_directories(t / "out");
    const std::wstring cmd = L"cmd /c mklink /J \"" + (t / "out/in").wstring() + L"\" \"" +
                             (t / "elsewhere").wstring() + L"\" >nul";
    ASSERT_EQ(_wsystem(cmd.c_str()), 0);
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    o.existing = ExistingPolicy::overwrite;
    o.continue_on_error = true;
    auto x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_FALSE(x->ok());
    EXPECT_TRUE(contains(x->failures, "refusing to write through"));
    EXPECT_TRUE(stdfs::is_empty(t / "elsewhere"));
}
#endif

TEST(Engine, MissingDecoderFailsBeforeAnythingIsWritten) {
    TempDir t;
    craft(t / "x.pkra", {{"f", 0, archive::EntryType::file, "content"}}, nullptr, method_id::bzip3_reserved);
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    auto x = unpack(o);
    ASSERT_FALSE(x);
    EXPECT_EQ(x.error().code, ErrorCode::unsupported);
    EXPECT_NE(x.error().message.find("bzip3"), std::string::npos);
    EXPECT_FALSE(stdfs::exists(t / "out"));
    Progress p;
    auto v = verify_archive(t / "x.pkra", {}, p);
    ASSERT_TRUE(v);
    EXPECT_FALSE(v->ok());
    EXPECT_EQ(v->missing_methods.size(), 1u);
}

TEST(Engine, DecodeMemoryLimitIsCheckedUpFront) {
    TempDir t;
    craft(t / "x.pkra", {{"f", 0, archive::EntryType::file, std::string(1u << 20, 'z')}}, &codecs::zstd());
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    o.limits.max_block_memory = 4096;
    auto x = unpack(o);
    ASSERT_FALSE(x);
    EXPECT_EQ(x.error().code, ErrorCode::limit_exceeded);
    EXPECT_FALSE(stdfs::exists(t / "out"));
}

TEST(Engine, CorruptPayloadIsReportedAndNoOutputRemains) {
    TempDir t;
    put(t / "in/data.bin", std::string(300000, 'q'));
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));
    {
        std::fstream f(t / "x.pkra", std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(64 + 48 + 10); // inside the first block's payload
        f.put('\x5a');
    }
    Progress p;
    auto v = verify_archive(t / "x.pkra", {}, p);
    ASSERT_TRUE(v);
    EXPECT_FALSE(v->ok());
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    auto x = unpack(o);
    ASSERT_TRUE(x);
    EXPECT_FALSE(x->ok());
    EXPECT_TRUE(x->digest_failure);
    EXPECT_FALSE(stdfs::exists(t / "out/in/data.bin"));
    for (auto& e : stdfs::recursive_directory_iterator(t / "out"))
        EXPECT_EQ(e.path().string().find(".packer-tmp"), std::string::npos) << "temporary file left behind";
}

#if defined(_WIN32)
TEST(Engine, LockedInputIsSkippedAndReportedOrAborts) {
    TempDir t;
    put(t / "in/ok.txt", "ok");
    put(t / "in/locked.txt", "locked");
    HANDLE h =
        CreateFileW((t / "in/locked.txt").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(h, INVALID_HANDLE_VALUE);
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "x.pkra";
    o.profile = profile();
    Progress p;
    auto c = create_archive(o, p);
    ASSERT_TRUE(c) << c.error().message;
    EXPECT_EQ(c->files, 1u);
    ASSERT_EQ(c->issues.size(), 1u);
    EXPECT_NE(c->issues[0].path.find("locked.txt"), std::string::npos);
    o.unreadable = UnreadablePolicy::abort;
    o.output = t / "y.pkra";
    auto a = create_archive(o, p);
    EXPECT_FALSE(a);
    EXPECT_FALSE(stdfs::exists(t / "y.pkra"));
    CloseHandle(h);
}
#endif

// The monitor's statistics agree with the job's report.
TEST(Engine, LiveStatisticsAgreeWithTheCreationReport) {
    TempDir t;
    std::mt19937 rng(7);
    std::string noise(300000, '\0');
    for (auto& c : noise)
        c = static_cast<char>(rng());
    put(t / "in/a.bin", noise);
    put(t / "in/copy/a.bin", noise); // stored once (whole-file deduplication)
    std::string text;
    for (int i = 0; i < 20000; ++i)
        text += "line " + std::to_string(i % 97) + " of a log\n";
    put(t / "in/log.txt", text);
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "x.pkra";
    o.profile = profile();
    o.profile.resources.max_temp_storage_mib = 512;
    Progress p;
    auto r = create_archive(o, p);
    ASSERT_TRUE(r) << r.error().message;
    const LiveStats st = p.stats();

    EXPECT_EQ(st.blocks_queued, r->blocks);
    EXPECT_EQ(st.blocks_done, r->blocks);
    EXPECT_GE(st.candidates, r->blocks);
    std::uint64_t counted = 0;
    for (const auto& [m, n] : st.methods) {
        counted += n;
        EXPECT_NE(std::find(r->methods.begin(), r->methods.end(), std::format("{} x{}", m, n)),
                  r->methods.end())
            << m;
    }
    EXPECT_EQ(counted, r->blocks);

    EXPECT_EQ(st.duplicate_streams, r->dedup.shared_streams);
    EXPECT_GE(st.duplicate_streams, 1u);
    EXPECT_EQ(st.duplicate_chunks, r->dedup.duplicate_chunks);
    EXPECT_EQ(st.duplicate_bytes, r->dedup.shared_stream_bytes + r->dedup.duplicate_chunk_bytes);
    EXPECT_GE(st.duplicate_bytes, noise.size());

    std::uint64_t in = 0, out = 0;
    for (const auto& [f, sv] : st.formats) {
        in += sv.in;
        out += sv.out;
    }
    // Format bytes are the bytes stored in blocks: the input without what
    // deduplication removed, plus stored dictionaries.
    EXPECT_EQ(in, r->input_bytes - st.duplicate_bytes + r->dictionaries.stored_bytes);
    EXPECT_GT(out, 0u);
    EXPECT_LT(out, r->archive_bytes); // block bytes, without headers and the index

    for (const char* stage : {"scan", "read, identify, and deduplicate", "optimize and encode",
                              "wait for encoders", "write blocks", "index and finish"})
        EXPECT_TRUE(st.stage_seconds.contains(stage)) << stage;
    EXPECT_EQ(st.stage_seconds.contains("verify"), r->post_write_verified);
    EXPECT_EQ(p.temp_limit, 512ull << 20);
    EXPECT_EQ(p.temp_bytes, 0u); // the temporary file became the archive

    // Extraction reports its own stages.
    ExtractOptions eo;
    eo.archive = t / "x.pkra";
    eo.destination = t / "out";
    Progress xp;
    auto x = extract_archive(eo, xp);
    ASSERT_TRUE(x && x->ok());
    const LiveStats xs = xp.stats();
    for (const char* stage : {"decode and check", "write files", "metadata"})
        EXPECT_TRUE(xs.stage_seconds.contains(stage)) << stage;
    EXPECT_EQ(xp.temp_bytes, 0u);
}

// Pause holds a job at a safe point (no file read or written meanwhile,
// time paused not counted); resume continues it; cancelling a paused job ends it.
TEST(Engine, PauseHoldsAJobAtASafePointUntilResumedOrCancelled) {
    TempDir t;
    put(t / "in/a.txt", std::string(200000, 'a'));
    put(t / "in/sub/b.txt", "beta");
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "x.pkra";
    o.profile = profile();
    std::atomic<std::int64_t> fake_ns{1'000'000'000LL};
    Progress p;
    p.clock = [&] { return std::chrono::steady_clock::time_point{std::chrono::nanoseconds(fake_ns.load())}; };
    p.request_pause(true); // asked for before the job starts
    Result<CreateReport> r = make_error(ErrorCode::internal, "not run");
    {
        std::jthread job([&] { r = create_archive(o, p); });
        ASSERT_TRUE(p.wait_paused());
        EXPECT_EQ(p.done_items, 0u);
        EXPECT_EQ(p.done_bytes, 0u);
        const double e1 = p.elapsed_seconds();
        // Advancing the injected clock by 5 s while paused must not advance elapsed_seconds().
        fake_ns.fetch_add(5'000'000'000LL);
        EXPECT_DOUBLE_EQ(p.elapsed_seconds(), e1);
        p.request_pause(false);
    }
    ASSERT_TRUE(r) << r.error().message;
    EXPECT_FALSE(p.paused());
    EXPECT_EQ(r->files, 2u);

    // Cancelled while paused: no archive.
    o.output = t / "y.pkra";
    p.request_pause(true);
    {
        std::stop_source src;
        std::jthread job([&] { r = create_archive(o, p, src.get_token()); });
        ASSERT_TRUE(p.wait_paused());
        src.request_stop();
    }
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().code, ErrorCode::cancelled);
    EXPECT_FALSE(stdfs::exists(t / "y.pkra"));

    // Extraction: nothing is written while paused.
    ExtractOptions eo;
    eo.archive = t / "x.pkra";
    eo.destination = t / "out";
    Progress xp;
    xp.request_pause(true);
    Result<ExtractReport> x = make_error(ErrorCode::internal, "not run");
    {
        std::jthread job([&] { x = extract_archive(eo, xp); });
        ASSERT_TRUE(xp.wait_paused());
        EXPECT_FALSE(stdfs::exists(t / "out/in"));
        xp.request_pause(false);
    }
    ASSERT_TRUE(x && x->ok());
    EXPECT_EQ(get(t / "out/in/a.txt"), std::string(200000, 'a'));

    // Verification pauses and resumes the same way.
    Progress vp;
    vp.request_pause(true);
    Result<VerifyReport> v = make_error(ErrorCode::internal, "not run");
    {
        std::jthread job([&] { v = verify_archive(t / "x.pkra", {}, vp); });
        ASSERT_TRUE(vp.wait_paused());
        EXPECT_EQ(vp.done_items, 0u);
        vp.request_pause(false);
    }
    ASSERT_TRUE(v && v->ok());
}

// An inner step (post-write verification) follows its job's pause control.
TEST(Engine, InnerProgressFollowsTheJobsPauseControl) {
    Progress job, inner;
    inner.pause_from = &job;
    job.request_pause(true);
    std::stop_source src;
    std::atomic<bool> returned{false};
    std::jthread t([&] {
        inner.pause_point(src.get_token());
        returned = true;
    });
    ASSERT_TRUE(job.wait_paused());
    EXPECT_FALSE(inner.paused());
    EXPECT_FALSE(returned);
    src.request_stop(); // cancelling ends the wait
    t.join();
    EXPECT_TRUE(returned);
    EXPECT_FALSE(job.paused());
    // Without a pause request the call returns at once.
    job.request_pause(false);
    inner.pause_point({});
}

// Per-entry streams, blocks, attributed archive bytes, shared
// content, content hash, and metadata.
TEST(Engine, ContentMapAttributesArchiveBytesAndFindsSharedContent) {
    TempDir t;
    std::string text;
    for (int i = 0; i < 5000; ++i)
        text += "line " + std::to_string(i) + " of a\n";
    std::mt19937 rng(3);
    std::string noise(70000, '\0');
    for (auto& c : noise)
        c = static_cast<char>(rng());
    put(t / "in/a.txt", text);
    put(t / "in/sub/copy.txt", text);
    put(t / "in/b.bin", noise);
    put(t / "in/empty.txt", "");
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));
    auto r = archive::ArchiveReader::open(t / "x.pkra");
    ASSERT_TRUE(r);
    const auto& x = r->index();
    const ContentMap map(x);
    auto find = [&](std::string_view path) {
        for (std::uint64_t i = 0; i < x.entries.size(); ++i)
            if (entry_display_path(x, i) == path)
                return i;
        ADD_FAILURE() << path;
        return std::uint64_t{0};
    };
    // Attribution covers every block's archive bytes.
    std::uint64_t stored = 0, attributed = map.unattributed();
    for (const auto& b : x.blocks)
        stored += b.stored_size;
    for (std::uint64_t i = 0; i < x.entries.size(); ++i)
        attributed += map.attributed(i);
    EXPECT_NEAR(static_cast<double>(attributed), static_cast<double>(stored),
                static_cast<double>(x.entries.size()));

    const auto a = map.details(find("in/a.txt"));
    EXPECT_EQ(a.type, archive::EntryType::file);
    EXPECT_EQ(a.size, text.size());
    EXPECT_EQ(a.digest, to_hex(Blake3::hash(as_bytes(text))));
    ASSERT_EQ(a.streams.size(), 1u);
    EXPECT_EQ(a.streams[0].method, "stored");
    ASSERT_FALSE(a.blocks.empty());
    EXPECT_FALSE(a.blocks[0].method.empty());
    EXPECT_EQ(a.same_content_count, 1u);
    ASSERT_EQ(a.same_content.size(), 1u);
    EXPECT_EQ(a.same_content[0], "in/sub/copy.txt");
    EXPECT_EQ(a.shared_refs, a.chunk_refs); // the copy reads every chunk too
    EXPECT_EQ(a.attributed, map.attributed(find("in/a.txt")));
    // The copy and the original share their block's bytes equally.
    EXPECT_NEAR(static_cast<double>(a.attributed),
                static_cast<double>(map.attributed(find("in/sub/copy.txt"))), 1.0);
    EXPECT_TRUE(std::any_of(a.metadata.begin(), a.metadata.end(),
                            [](const auto& m) { return m.first == "modified"; }));

    const auto b = map.details(find("in/b.bin"));
    EXPECT_EQ(b.shared_refs, 0u);
    EXPECT_EQ(b.same_content_count, 0u);
    EXPECT_GE(b.attributed, noise.size() / 2); // random bytes barely compress
    EXPECT_NE(map.codecs(find("in/b.bin")), "-");

    const auto e = map.details(find("in/empty.txt"));
    EXPECT_TRUE(e.blocks.empty());
    EXPECT_EQ(e.attributed, 0u);
    EXPECT_EQ(map.codecs(find("in/empty.txt")), "-");
    const auto d = map.details(find("in/sub"));
    EXPECT_EQ(d.type, archive::EntryType::directory);
    EXPECT_TRUE(d.digest.empty());

    // JSON and text forms carry the same facts.
    const std::string j = entry_details_to_json(a);
    EXPECT_NE(j.find("\"path\": \"in/a.txt\""), std::string::npos);
    EXPECT_NE(j.find("\"blake3\": \"" + a.digest + "\""), std::string::npos);
    EXPECT_NE(j.find(std::format("\"attributed_bytes\": {}", a.attributed)), std::string::npos);
    EXPECT_NE(entry_details_to_text(a).find("same content as 1 other entry"), std::string::npos);
}

// A structure check names the entries a damaged block holds.
TEST(Engine, StructureCheckNamesTheEntriesOfADamagedBlock) {
    TempDir t;
    std::string text;
    for (int i = 0; i < 5000; ++i)
        text += "line " + std::to_string(i) + "\n";
    std::mt19937 rng(5);
    std::string noise(70000, '\0');
    for (auto& c : noise)
        c = static_cast<char>(rng());
    put(t / "in/a.txt", text);
    put(t / "in/b.bin", noise); // another lane: a block of its own
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));
    std::uint64_t flip = 0, damaged = 0;
    std::string damaged_entry;
    {
        auto r = archive::ArchiveReader::open(t / "x.pkra");
        ASSERT_TRUE(r);
        const auto& x = r->index();
        ASSERT_GE(x.blocks.size(), 2u);
        // The last payload byte of the block that comes first in the file.
        std::vector<std::uint64_t> order(x.blocks.size());
        for (std::uint64_t i = 0; i < order.size(); ++i)
            order[i] = i;
        std::sort(order.begin(), order.end(),
                  [&](auto p, auto q) { return x.blocks[p].offset < x.blocks[q].offset; });
        damaged = order[0];
        flip = x.blocks[order[1]].offset - 1;
        const ContentMap map(x);
        const auto hit = map.affected_entries({damaged});
        ASSERT_EQ(hit.size(), 1u);
        damaged_entry = entry_display_path(x, hit[0]);
    }
    {
        std::fstream f(t / "x.pkra", std::ios::in | std::ios::out | std::ios::binary);
        f.seekg(static_cast<std::streamoff>(flip));
        const char c = static_cast<char>(f.get());
        f.seekp(static_cast<std::streamoff>(flip));
        f.put(static_cast<char>(c ^ 0x5a));
    }
    VerifyOptions vo;
    vo.structure_only = true;
    Progress p;
    auto v = verify_archive(t / "x.pkra", vo, p);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_FALSE(v->ok());
    EXPECT_EQ(v->affected_entries, 1u);
    ASSERT_EQ(v->problems.size(), 2u);
    EXPECT_EQ(v->problems[0].path, std::format("block {}", damaged));
    EXPECT_EQ(v->problems[1].path, damaged_entry);
    EXPECT_NE(v->problems[1].message.find(std::format("damaged block {}", damaged)), std::string::npos);
}

// A report can be shared without its file and folder names.
TEST(Report, NamesAreLeftOutConsistentlyAndMessagesLoseTheirPaths) {
    const std::string in = R"({
        "archive": "C:/Users/someone/a.pkra",
        "destination": "C:\\Users\\someone\\out",
        "files": 3, "seconds": 1.5,
        "issues": [{"path": "a", "message": "a: 'x/y.bin' differs; see /home/someone/z", "skipped": true}],
        "items": [{"path": "docs/plan.txt", "outcome": "failed",
                   "notes": ["cannot create C:\\Users\\someone\\out\\docs\\plan.txt.1f.packer-tmp: access denied",
                             "renamed to 'plan_b.txt'", "the archive's index lists docs/plan.txt"]},
                  {"path": "a", "outcome": "restored"}]})";
    auto out = report_without_names(in);
    ASSERT_TRUE(out) << out.error().message;
    for (const char* leak : {"someone", "plan", "y.bin", "a.pkra", "\"a\""})
        EXPECT_EQ(out->find(leak), std::string::npos) << leak;
    const auto j = nlohmann::json::parse(*out);
    EXPECT_EQ(j["archive"], "<name 1>");
    EXPECT_EQ(j["destination"], "<name 2>");
    EXPECT_EQ(j["issues"][0]["path"], "<name 3>");
    EXPECT_EQ(j["items"][1]["path"], "<name 3>"); // the same name, the same placeholder
    EXPECT_EQ(j["items"][0]["path"], "<name 4>");
    EXPECT_EQ(j["issues"][0]["message"], "<name 3>: '<name>' differs; see <path>");
    EXPECT_EQ(j["items"][0]["notes"][0], "cannot create <name 2>\\<name 4>.1f.packer-tmp: access denied");
    EXPECT_EQ(j["items"][0]["notes"][1], "renamed to '<name>'");
    EXPECT_EQ(j["items"][0]["notes"][2], "the archive's index lists <name 4>");
    EXPECT_EQ(j["files"], 3);
    EXPECT_EQ(j["seconds"], 1.5);
    EXPECT_EQ(j["items"][0]["outcome"], "failed");
    EXPECT_FALSE(report_without_names("not json"));
}

TEST(Report, RealCreationAndExtractionReportsKeepNoNames) {
    TempDir t;
    put(t / "secret-folder/private-notes.txt", "content");
    put(t / "secret-folder/sub/diary.bin", std::string(1000, 'd'));
    CreateOptions co;
    co.inputs = {t / "secret-folder"};
    co.output = t / "hidden-archive.pkra";
    co.profile = profile();
    Progress p;
    auto c = create_archive(co, p);
    ASSERT_TRUE(c) << c.error().message;
    ExtractOptions o;
    o.archive = co.output;
    o.destination = t / "restored-here";
    auto x = unpack(o);
    ASSERT_TRUE(x) << x.error().message;
    for (const std::string& report :
         {create_report_json(*c, "Balanced"), extract_report_json(*x, o.archive, true)}) {
        auto out = report_without_names(report);
        ASSERT_TRUE(out);
        for (const std::string& leak :
             {std::string("secret-folder"), std::string("private-notes"), std::string("diary"),
              std::string("hidden-archive"), std::string("restored-here"), t.path().filename().string()})
            EXPECT_EQ(out->find(leak), std::string::npos) << leak << " in " << *out;
        EXPECT_NO_THROW({
            const auto parsed = nlohmann::json::parse(*out);
            EXPECT_TRUE(parsed.is_object());
        });
    }
}

TEST(Engine, CancellationLeavesNoArchive) {
    TempDir t;
    put(t / "in/a.txt", std::string(1u << 20, 'a'));
    CreateOptions o;
    o.inputs = {t / "in"};
    o.output = t / "x.pkra";
    o.profile = profile();
    std::stop_source src;
    src.request_stop();
    Progress p;
    auto c = create_archive(o, p, src.get_token());
    ASSERT_FALSE(c);
    EXPECT_EQ(c.error().code, ErrorCode::cancelled);
    EXPECT_FALSE(stdfs::exists(t / "x.pkra"));
}

class ScopedAfterChunkReadHook {
public:
    explicit ScopedAfterChunkReadHook(engine::testing::AfterChunkReadHook h) {
        engine::testing::set_after_chunk_read_hook(std::move(h));
    }
    ~ScopedAfterChunkReadHook() { engine::testing::set_after_chunk_read_hook({}); }
    ScopedAfterChunkReadHook(const ScopedAfterChunkReadHook&) = delete;
    ScopedAfterChunkReadHook& operator=(const ScopedAfterChunkReadHook&) = delete;
};

void run_changing_file_scenario(std::uint64_t delay_us, std::optional<bool> expect_reported) {
    TempDir t;
    put(t / "in/stable.txt", "stable");
    std::string start(8u << 20, '\0');
    std::mt19937 g(3);
    for (auto& ch : start)
        ch = static_cast<char>(g() | 1); // non-zero, so growth is seen
    put(t / "in/growing.bin", start);
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable write_cv;
    bool done = false;
    bool writer_exited = false;
    std::atomic<std::uint32_t> writes{0};
    std::latch started(1);
    std::thread writer([&] {
        std::ofstream f(t / "in/growing.bin", std::ios::binary | std::ios::app);
        std::uint32_t n = 0;
        started.count_down();
        for (;;) {
            if (!f)
                break;
            {
                std::lock_guard lock(mu);
                if (done)
                    break;
            }
            const char b = static_cast<char>(++n % 255 + 1);
            f.write(&b, 1);
            f.flush();
            {
                std::lock_guard lock(mu);
                writes.fetch_add(1, std::memory_order_release);
            }
            write_cv.notify_all();
            if (delay_us == 0) {
                std::this_thread::yield();
            } else {
                std::unique_lock lock(mu);
                if (cv.wait_for(lock, std::chrono::microseconds(delay_us), [&] { return done; }))
                    break;
            }
        }
        {
            std::lock_guard lock(mu);
            writer_exited = true;
        }
        write_cv.notify_all();
    });
    started.wait();
    // Synchronize one writer flush per chunk-0 read when expecting the `reported`
    // outcome so OS-scheduler / sanitizer preemption cannot starve the writer across
    // read_stream_into()'s 3 attempts. Production code and concurrency stay unchanged.
    std::optional<ScopedAfterChunkReadHook> hook_guard;
    if (expect_reported && *expect_reported) {
        hook_guard.emplace([&](const stdfs::path& p, std::uint64_t off, std::size_t, int) {
            if (p.filename() == "growing.bin" && off == 0) {
                std::unique_lock lock(mu);
                const std::uint32_t before_w = writes.load(std::memory_order_acquire);
                write_cv.wait_for(lock, std::chrono::seconds(10), [&] {
                    return done || writer_exited || writes.load(std::memory_order_acquire) > before_w;
                });
            }
        });
    }
    auto c = make({t / "in"}, t / "x.pkra");
    hook_guard.reset();
    {
        std::lock_guard lock(mu);
        done = true;
    }
    cv.notify_all();
    writer.join();
    ASSERT_TRUE(c) << c.error().message;
    const bool reported = std::ranges::any_of(c->issues, [](const ItemIssue& i) {
        return i.path.find("growing.bin") != std::string::npos && i.skipped;
    });
    ::testing::Test::RecordProperty("outcome", reported ? "reported" : "archived");
    ::testing::Test::RecordProperty("delay_us", std::to_string(delay_us));
    ::testing::Test::RecordProperty("writes", std::to_string(writes.load(std::memory_order_relaxed)));
    if (expect_reported) {
        EXPECT_EQ(reported, *expect_reported) << "delay_us=" << delay_us;
    }
    EXPECT_EQ(c->files, reported ? 1u : 2u);
    Progress p;
    auto v = verify_archive(t / "x.pkra", {}, p);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->ok());
    ExtractOptions o;
    o.archive = t / "x.pkra";
    o.destination = t / "out";
    auto x = unpack(o);
    ASSERT_TRUE(x) << x.error().message;
    EXPECT_TRUE(x->ok());
    EXPECT_EQ(get(t / "out/in/stable.txt"), "stable");
    if (reported) {
        EXPECT_FALSE(stdfs::exists(t / "out/in/growing.bin"));
    } else {
        const std::string got = get(t / "out/in/growing.bin");
        const std::string now = get(t / "in/growing.bin");
        ASSERT_GE(got.size(), start.size());
        ::testing::Test::RecordProperty("grew_bytes", std::to_string(got.size() - start.size()));
        EXPECT_EQ(got, now.substr(0, got.size()));
    }
}

// Concurrent filesystem mutation: a file that changes while it
// is read is read again; one that keeps changing is reported and left out.
// Whatever is archived is a state the file really had: it only grows here,
// so the restored content is a prefix of what it became. Other files are
// archived either way. Standing CI runs both this tight-loop writer (which
// hits the `reported` outcome) and AFileThatChangesSlowlyIsArchivedConsistently
// (which hits the `archived` outcome) on every push.
TEST(Engine, AFileThatKeepsChangingIsReportedOrArchivedConsistently) {
    static constexpr std::array<std::uint64_t, 10> kDelayScheduleUs = {0,     500,   1000,  2000,   5000,
                                                                       10000, 20000, 50000, 100000, 200000};
    static std::atomic<std::size_t> call_index{0};
    std::string env_val;
#if defined(_WIN32)
    char* raw_env = nullptr;
    std::size_t env_len = 0;
    if (_dupenv_s(&raw_env, &env_len, "PACKER_TEST_CHANGING_WRITER_DELAY_US") == 0 && raw_env != nullptr) {
        env_val.assign(raw_env);
        std::free(raw_env);
    }
#else
    if (const char* raw_env = std::getenv("PACKER_TEST_CHANGING_WRITER_DELAY_US"); raw_env != nullptr)
        env_val.assign(raw_env);
#endif
    const bool has_env = !env_val.empty();
    const std::uint64_t delay_us =
        has_env
            ? std::stoull(env_val)
            : kDelayScheduleUs[call_index.fetch_add(1, std::memory_order_relaxed) % kDelayScheduleUs.size()];
    run_changing_file_scenario(delay_us,
                               (!has_env && delay_us == 0) ? std::optional<bool>(true) : std::nullopt);
}

TEST(Engine, AFileThatChangesSlowlyIsArchivedConsistently) {
    // 30 s spacing between writes ensures the archived outcome is taken even under
    // slow debug/sanitizer builds, while cv.wait_for wakes immediately once done.
    run_changing_file_scenario(30000000, false);
}

// Deterministic regression guard for PR #6's create.cpp mid-read check order:
// mutating a multi-chunk file strictly between read_at() and stamp_unchanged()
// must not leak or buffer attempt 0's stale 4 MiB chunk into the archive.
TEST(Engine, MidReadFileChangeDoesNotBufferStaleChunk) {
    TempDir t;
    constexpr std::string_view kStale = "PACKER_STALE_ATTEMPT_SENTINEL_1234";
    constexpr std::string_view kFinal = "PACKER_FINAL_CLEAN_SENTINEL_567890";
    // Larger than read_stream_into()'s 4 MiB buffer so off + got < before.size.
    std::string data((4u << 20) + (64u << 10), '\0');
    std::mt19937 g(42);
    for (auto& ch : data)
        ch = static_cast<char>(g());
    std::memcpy(data.data(), kStale.data(), kStale.size());
    const stdfs::path src = t / "in/changing.bin";
    put(src, data);

    int hook_calls = 0;
    {
        ScopedAfterChunkReadHook guard(
            [&](const stdfs::path& p, std::uint64_t off, std::size_t got, int attempt) {
                if (attempt == 0 && off == 0 && p.filename() == "changing.bin" && got > kFinal.size()) {
                    ++hook_calls;
                    std::fstream f(p, std::ios::binary | std::ios::in | std::ios::out);
                    ASSERT_TRUE(f.is_open());
                    f.seekp(0);
                    f.write(kFinal.data(), static_cast<std::streamsize>(kFinal.size()));
                    f.seekp(0, std::ios::end);
                    const char extra = 'Z';
                    f.write(&extra, 1);
                    f.flush();
                    ASSERT_TRUE(static_cast<bool>(f));
                }
            });
        CreateOptions co;
        co.inputs = {t / "in"};
        co.output = t / "x.pkra";
        co.profile = *config::find_builtin("Quick");
        co.profile.deduplication.enabled = false;
        co.deterministic = true;
        co.threads = 1;
        Progress pr;
        auto c = create_archive(co, pr);
        ASSERT_TRUE(c) << c.error().message;
        EXPECT_EQ(c->files, 1u);
    }
    ASSERT_EQ(hook_calls, 1);

    // Reference archive built cleanly from the exact post-mutation file.
    CreateOptions ref_o;
    ref_o.inputs = {t / "in"};
    ref_o.output = t / "ref.pkra";
    ref_o.profile = *config::find_builtin("Quick");
    ref_o.profile.deduplication.enabled = false;
    ref_o.deterministic = true;
    ref_o.threads = 1;
    Progress ref_pr;
    auto ref_c = create_archive(ref_o, ref_pr);
    ASSERT_TRUE(ref_c) << ref_c.error().message;

    const std::string arc = get(t / "x.pkra");
    const std::string ref_arc = get(t / "ref.pkra");
    EXPECT_NE(arc.find(kFinal), std::string::npos);
    EXPECT_EQ(arc.find(kStale), std::string::npos) << "stale chunk bytes leaked into archive";
    EXPECT_EQ(arc.size(), ref_arc.size()) << "archive size inflated by buffered stale chunk";
}

// Deterministic regression guard for PR #6's extract.cpp pre-commit check:
// requesting cancellation after BLAKE3 digest verification must discard the
// temporary file and never expose the final file on disk.
TEST(Engine, StopRequestedAfterDigestDiscardsTempAndDoesNotCommit) {
    TempDir t;
    put(t / "in/payload.bin", "deterministic pre-commit cancellation payload");
    ASSERT_TRUE(make({t / "in"}, t / "x.pkra"));

    struct HookGuard {
        explicit HookGuard(engine::testing::BeforeCommitHook h) {
            engine::testing::set_before_commit_hook(std::move(h));
        }
        ~HookGuard() { engine::testing::set_before_commit_hook({}); }
    };
    std::stop_source stop_src;
    int hook_calls = 0;
    {
        HookGuard guard([&](const stdfs::path& dest, const std::stop_token&) {
            if (dest.filename() == "payload.bin") {
                ++hook_calls;
                stop_src.request_stop();
            }
        });
        ExtractOptions eo;
        eo.archive = t / "x.pkra";
        eo.destination = t / "out";
        eo.threads = 1;
        Progress pr;
        auto x = extract_archive(eo, pr, stop_src.get_token());
        ASSERT_FALSE(x);
        EXPECT_EQ(x.error().code, ErrorCode::cancelled);
    }
    EXPECT_EQ(hook_calls, 1);
    EXPECT_FALSE(stdfs::exists(t / "out/in/payload.bin"));
    if (stdfs::exists(t / "out")) {
        for (const auto& entry : stdfs::recursive_directory_iterator(t / "out")) {
            EXPECT_FALSE(entry.is_regular_file()) << "unexpected leftover file: " << entry.path();
        }
    }
}

TEST(Engine, IncompressibleBlocksAreStoredRaw) {
    TempDir t;
    std::string rnd(1u << 20, '\0');
    std::mt19937 g(1);
    for (auto& ch : rnd)
        ch = static_cast<char>(g());
    put(t / "in/r.bin", rnd);
    auto c = make({t / "in"}, t / "x.pkra");
    ASSERT_TRUE(c);
    EXPECT_EQ(c->stored_blocks, c->blocks);
    EXPECT_LE(c->archive_bytes, rnd.size() + 4096);
}

// D-0046: extraction and verification decoding blocks ahead on worker
// threads restore and report exactly what the single-threaded path does,
// including when files are skipped (their blocks are passed over).
TEST(Engine, ParallelDecodingRestoresAndReportsLikeSequential) {
    TempDir dir;
    std::mt19937 g(46);
    std::vector<std::string> contents;
    for (int f = 0; f < 12; ++f) {
        std::string s;
        for (int i = 0; i < 300000; ++i)
            s += static_cast<char>('a' + (g() % 7 == 0 ? g() % 26 : i % 13));
        contents.push_back(s);
        put(dir / "in" / std::format("f{:02}.txt", f).c_str(), s);
    }
    CreateOptions co;
    co.inputs = {dir / "in"};
    co.output = dir / "a.pkra";
    co.profile = profile();
    co.profile.solid.block_mib = 1;
    co.deterministic = true;
    Progress cp;
    auto made = create_archive(co, cp);
    ASSERT_TRUE(made) << made.error().message;
    ASSERT_GE(made->blocks, 3u);

    auto run = [&](unsigned threads, const char* out, ExistingPolicy existing) {
        ExtractOptions o;
        o.archive = dir / "a.pkra";
        o.destination = dir / out;
        o.threads = threads;
        o.existing = existing;
        o.decode_ahead_bytes = 1 << 20; // a few blocks ahead at most
        return unpack(o);
    };
    auto same = [](const ExtractReport& a, const ExtractReport& b) {
        EXPECT_EQ(a.files, b.files);
        EXPECT_EQ(a.bytes_written, b.bytes_written);
        EXPECT_EQ(a.skipped, b.skipped);
        ASSERT_EQ(a.items.size(), b.items.size());
        for (std::size_t i = 0; i < a.items.size(); ++i)
            EXPECT_EQ(a.items[i].outcome, b.items[i].outcome) << i;
    };
    auto one = run(1, "one", ExistingPolicy::fail);
    auto four = run(4, "four", ExistingPolicy::fail);
    ASSERT_TRUE(one) << one.error().message;
    ASSERT_TRUE(four) << four.error().message;
    same(*one, *four);
    for (int f = 0; f < 12; ++f)
        EXPECT_EQ(get(dir / "four" / "in" / std::format("f{:02}.txt", f).c_str()), contents[f]) << f;

    for (const char* out : {"skip1", "skip4"})
        for (int f = 0; f < 12; f += 3)
            put(dir / out / "in" / std::format("f{:02}.txt", f).c_str(), "kept");
    auto skip1 = run(1, "skip1", ExistingPolicy::skip);
    auto skip4 = run(4, "skip4", ExistingPolicy::skip);
    ASSERT_TRUE(skip1) << skip1.error().message;
    ASSERT_TRUE(skip4) << skip4.error().message;
    same(*skip1, *skip4);
    EXPECT_EQ(skip4->skipped, 4u);
    for (int f = 0; f < 12; ++f)
        EXPECT_EQ(get(dir / "skip4" / "in" / std::format("f{:02}.txt", f).c_str()),
                  f % 3 ? contents[f] : "kept")
            << f;

    VerifyOptions vo;
    vo.threads = 4;
    vo.decode_ahead_bytes = 1 << 20;
    Progress vp;
    auto v = verify_archive(dir / "a.pkra", vo, vp);
    ASSERT_TRUE(v) << v.error().message;
    EXPECT_TRUE(v->ok());
    EXPECT_EQ(v->bytes_checked, 12u * 300000u);
}

// D-0084: extracting and verifying a multi-lane archive whose entries
// alternate between solid lanes decodes each block once even when the block
// cache holds only two blocks.
TEST(Engine, MultiLaneExtractionAndVerificationReadEachBlockOnce) {
    TempDir dir;
    std::vector<std::pair<std::string, std::string>> files;
    std::mt19937 g(90210);
    for (int i = 0; i < 16; ++i) {
        std::string txt;
        txt.reserve(350u << 10);
        while (txt.size() < (350u << 10))
            txt += std::format("row {} lane text value {}\n", i, g() % 100000);
        std::string bin(350u << 10, '\0');
        for (char& c : bin)
            c = static_cast<char>(g() & 0xFF);
        const std::string sub = std::format("sub{:02}", i % 4);
        files.emplace_back(std::format("{}/item_{:02}_a.txt", sub, i), std::move(txt));
        files.emplace_back(std::format("{}/item_{:02}_b.bin", sub, i), std::move(bin));
    }
    for (const auto& [rel, data] : files)
        put(dir / "in" / rel.c_str(), data);

    CreateOptions co;
    co.inputs = {dir / "in"};
    co.output = dir / "lanes.pkra";
    co.profile = *config::find_builtin("Balanced");
    co.profile.solid.block_mib = 1;
    co.profile.deduplication.enabled = false;
    co.profile.dictionaries.enabled = false;
    co.deterministic = true;
    co.profile.verification.post_write_archive_verification = false;
    Progress cp;
    auto cr = create_archive(co, cp);
    ASSERT_TRUE(cr) << cr.error().message;
    ASSERT_GE(cr->blocks, 8u);

    ExtractOptions eo;
    eo.archive = co.output;
    eo.destination = dir / "out";
    eo.threads = 4;
    eo.limits.block_cache_bytes = 2u << 20; // holds at most two 1 MiB blocks
    auto xr = unpack(eo);
    ASSERT_TRUE(xr) << xr.error().message;
    EXPECT_TRUE(xr->ok());
    EXPECT_EQ(xr->files, files.size());
    EXPECT_EQ(xr->blocks_decoded, cr->blocks);
    for (const auto& [rel, data] : files)
        EXPECT_EQ(get(dir / "out/in" / rel.c_str()), data) << rel;

    VerifyOptions vo;
    vo.threads = 4;
    vo.limits.block_cache_bytes = 2u << 20;
    Progress vp;
    auto vr = verify_archive(co.output, vo, vp);
    ASSERT_TRUE(vr) << vr.error().message;
    EXPECT_TRUE(vr->ok());
    EXPECT_EQ(vr->blocks_decoded, cr->blocks);
}

TEST(Engine, DeterministicArchiveBytesRepeatIdenticallyAcrossManyRuns) {
    TempDir dir;
    std::string body;
    for (int i = 0; i < 400; ++i)
        body += std::format("deterministic line {:04} payload {}\n", i, (i * 37) % 997);
    put(dir / "in/a.txt", body);
    put(dir / "in/b.txt", body);
    put(dir / "in/c.bin", std::string(16384, '\x5A'));

    const auto base_time = stdfs::last_write_time(dir / "in/a.txt");
    static constexpr unsigned kThreadCounts[] = {1u, 2u, 8u};
    std::string ref;
    for (int run = 0; run < 60; ++run) {
        // Touch mtimes to distinct values on every run; --deterministic must
        // produce byte-identical archives regardless of mtime or thread count (D-0088).
        stdfs::last_write_time(dir / "in/a.txt", base_time + std::chrono::seconds((run + 1) * 37));
        stdfs::last_write_time(dir / "in/b.txt", base_time - std::chrono::hours(run + 1));
        stdfs::last_write_time(dir / "in/c.bin", base_time + std::chrono::minutes(run * 13 + 5));

        CreateOptions co;
        co.inputs = {dir / "in"};
        co.output = dir / "det.pkra";
        co.profile = *config::find_builtin("Balanced");
        co.profile.verification.post_write_archive_verification = false;
        co.overwrite = true;
        co.deterministic = true;
        co.threads = kThreadCounts[run % std::size(kThreadCounts)];
        Progress cp;
        auto cr = create_archive(co, cp);
        ASSERT_TRUE(cr) << "run " << run << ": " << cr.error().message;
        const std::string bytes = get(co.output);
        if (run == 0) {
            ref = bytes;
            ASSERT_FALSE(ref.empty());
            auto reader = archive::ArchiveReader::open(co.output);
            ASSERT_TRUE(reader) << reader.error().message;
            for (const auto& entry : reader->index().entries) {
                EXPECT_FALSE(entry.meta.mtime_ns.has_value());
                EXPECT_FALSE(entry.meta.btime_ns.has_value());
                EXPECT_FALSE(entry.meta.atime_ns.has_value());
            }
        } else {
            ASSERT_EQ(bytes, ref) << "archive bytes differed on deterministic run " << run
                                  << " (threads=" << co.threads << ")";
        }
    }
    ExtractOptions eo;
    eo.archive = dir / "det.pkra";
    eo.destination = dir / "out";
    auto xr = unpack(eo);
    ASSERT_TRUE(xr) << xr.error().message;
    EXPECT_TRUE(xr->ok());
    EXPECT_EQ(get(dir / "out/in/a.txt"), body);
    EXPECT_EQ(get(dir / "out/in/b.txt"), body);
    EXPECT_EQ(get(dir / "out/in/c.bin"), std::string(16384, '\x5A'));
}

TEST(Engine, SolidHardlinkAliasReplacedBetweenScanAndIngestIsNotSilentlyLinked) {
    TempDir t;
    std::string payload;
    for (int i = 0; i < 2048; ++i)
        payload += std::format("hardlink-body-line-{:04}-0123456789abcdef\n", i);
    const stdfs::path in = t / "in";
    put(in / "a.txt", payload);
    stdfs::create_hard_link(in / "a.txt", in / "b.txt");

    // 1. Unmodified hardlink under solid Balanced succeeds with 1 file and 1 hardlink.
    {
        CreateOptions co;
        co.inputs = {in};
        co.output = t / "clean.pkra";
        co.profile = *config::find_builtin("Balanced");
        co.profile.solid.enabled = true;
        co.deterministic = true;
        co.threads = 1;
        Progress pr;
        auto cr = create_archive(co, pr);
        ASSERT_TRUE(cr) << cr.error().message;
        EXPECT_EQ(cr->files, 1u);
        EXPECT_EQ(cr->hardlinks, 1u);
        EXPECT_TRUE(cr->issues.empty());
        ExtractOptions eo;
        eo.archive = co.output;
        eo.destination = t / "out_clean";
        auto xr = unpack(eo);
        ASSERT_TRUE(xr && xr->ok());
        EXPECT_EQ(get(t / "out_clean/in/a.txt"), payload);
        EXPECT_EQ(get(t / "out_clean/in/b.txt"), payload);
    }

    auto run_replaced = [&](UnreadablePolicy policy, const stdfs::path& out_archive,
                            std::string& replaced_name) {
        bool hook_fired = false;
        ScopedAfterChunkReadHook guard(
            [&](const stdfs::path& p, std::uint64_t off, std::size_t /*got*/, int attempt) {
                if (!hook_fired && attempt == 0 && off == 0 &&
                    (p.filename() == "a.txt" || p.filename() == "b.txt")) {
                    hook_fired = true;
                    replaced_name = (p.filename() == "a.txt") ? "b.txt" : "a.txt";
                    const stdfs::path victim = in / replaced_name;
                    std::error_code ec;
                    stdfs::remove(victim, ec);
                    ASSERT_FALSE(ec) << ec.message();
                    put(victim, "replaced-content");
                }
            });
        CreateOptions co;
        co.inputs = {in};
        co.output = out_archive;
        co.profile = *config::find_builtin("Balanced");
        co.profile.solid.enabled = true;
        co.deterministic = true;
        co.threads = 1;
        co.unreadable = policy;
        Progress pr;
        auto res = create_archive(co, pr);
        EXPECT_TRUE(hook_fired);
        return res;
    };

    // 2. Abort policy reports changed_during_read and leaves no archive.
    {
        std::string replaced_name;
        auto cr = run_replaced(UnreadablePolicy::abort, t / "abort.pkra", replaced_name);
        ASSERT_FALSE(cr);
        EXPECT_EQ(cr.error().code, ErrorCode::changed_during_read) << cr.error().message;
        EXPECT_FALSE(stdfs::exists(t / "abort.pkra"));
    }

    // 3. Skip policy restores hardlink fixture, drops replaced alias with warning, keeps canonical file.
    {
        std::error_code ec;
        stdfs::remove(in / "a.txt", ec);
        stdfs::remove(in / "b.txt", ec);
        put(in / "a.txt", payload);
        stdfs::create_hard_link(in / "a.txt", in / "b.txt");
        std::string replaced_name;
        auto cr = run_replaced(UnreadablePolicy::skip, t / "skip.pkra", replaced_name);
        ASSERT_TRUE(cr) << cr.error().message;
        EXPECT_EQ(cr->files, 1u);
        EXPECT_EQ(cr->hardlinks, 0u);
        ASSERT_EQ(cr->issues.size(), 1u);
        EXPECT_NE(cr->issues[0].path.find(replaced_name), std::string::npos);
        const std::string kept_name = (replaced_name == "a.txt") ? "b.txt" : "a.txt";
        ExtractOptions eo;
        eo.archive = t / "skip.pkra";
        eo.destination = t / "out_skip";
        auto xr = unpack(eo);
        ASSERT_TRUE(xr && xr->ok());
        EXPECT_EQ(get(t / "out_skip/in" / kept_name.c_str()), payload);
        EXPECT_FALSE(stdfs::exists(t / "out_skip/in" / replaced_name.c_str()));
    }
}

#if defined(_WIN32)
TEST(Engine, UnreadableDirectoryAltStreamPreservesDirectoryAndDescendants) {
    struct HandleGuard {
        HANDLE h = INVALID_HANDLE_VALUE;
        ~HandleGuard() {
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
        }
    };
    TempDir t;
    const stdfs::path sub = t / "in/sub";
    stdfs::create_directories(sub);
    put(sub / "child.txt", "preserved-child-payload");

    const std::wstring ads_path = fs::to_native_long_path(sub) + L":lockednote";
    {
        HandleGuard hw;
        hw.h = CreateFileW(ads_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
        if (hw.h == INVALID_HANDLE_VALUE)
            GTEST_SKIP() << "filesystem does not support directory alternate data streams";
        const std::string ads_body = "directory-ads-payload";
        DWORD written = 0;
        ASSERT_TRUE(WriteFile(hw.h, ads_body.data(), static_cast<DWORD>(ads_body.size()), &written, nullptr));
        ASSERT_EQ(written, ads_body.size());
    }

    HandleGuard lock;
    lock.h = CreateFileW(ads_path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
    ASSERT_NE(lock.h, INVALID_HANDLE_VALUE);

    CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "skip.pkra";
    co.profile = *config::find_builtin("Balanced");
    co.profile.solid.enabled = true;
    co.scan.capture_alt_streams = true;
    co.unreadable = UnreadablePolicy::skip;
    co.threads = 1;
    Progress pr;
    auto cr = create_archive(co, pr);
    ASSERT_TRUE(cr) << cr.error().message;
    EXPECT_GE(cr->directories, 2u);
    EXPECT_EQ(cr->files, 1u);
    ASSERT_EQ(cr->issues.size(), 1u);
    EXPECT_NE(cr->issues[0].message.find("lockednote"), std::string::npos);

    ExtractOptions eo;
    eo.archive = co.output;
    eo.destination = t / "out";
    auto xr = unpack(eo);
    ASSERT_TRUE(xr && xr->ok());
    EXPECT_EQ(get(t / "out/in/sub/child.txt"), "preserved-child-payload");

    co.unreadable = UnreadablePolicy::abort;
    co.output = t / "abort.pkra";
    auto ca = create_archive(co, pr);
    EXPECT_FALSE(ca);
    EXPECT_FALSE(stdfs::exists(t / "abort.pkra"));
}
#endif
