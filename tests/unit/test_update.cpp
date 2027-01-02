// Incremental archive updates (`packer update`): block copying, --check-content,
// move detection, --keep-deleted, untouched roots, unreadable files, >25% dead
// block re-encoding, >50% fresh rebuild, encryption re-sealing, recovery record
// inheritance/override, damaged/deterministic refusal, and 10 randomized update
// chains verifying exact extraction.
#include "archive/codec.hpp"
#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "archive/pipeline.hpp"
#include "archive/reader.hpp"
#include "archive/recovery.hpp"
#include "archive/writer.hpp"
#include "cli/cli.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "core/unicode.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/repair.hpp"
#include "engine/report_json.hpp"
#include "engine/update.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "registry/method_ids.hpp"
#include "registry/registry.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace packer;
using namespace packer::engine;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

Bytes read_bytes(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    const std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return {s.begin(), s.end()};
}

void write_bytes(const stdfs::path& p, const Bytes& b) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

void write_text(const stdfs::path& p, std::string_view text) {
    stdfs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

Bytes random_bytes(std::size_t n, std::mt19937& g) {
    Bytes b(n);
    for (auto& c : b)
        c = static_cast<std::uint8_t>(g());
    return b;
}

Bytes compressible_bytes(std::size_t n, std::mt19937& g) {
    Bytes b;
    b.reserve(n);
    const std::string base = "record key=value alpha beta gamma delta ";
    std::size_t row = 0;
    while (b.size() < n) {
        const std::string line = base + std::to_string(row++) + " " + std::to_string(g() % 97) + "\n";
        const std::size_t take = std::min(line.size(), n - b.size());
        b.insert(b.end(), line.begin(), line.begin() + static_cast<std::ptrdiff_t>(take));
    }
    return b;
}

struct ScopedFaultHook {
    explicit ScopedFaultHook(fs::testing::FaultHook h) { fs::testing::set_fault_hook(std::move(h)); }
    ~ScopedFaultHook() { fs::testing::set_fault_hook({}); }
    ScopedFaultHook(const ScopedFaultHook&) = delete;
    ScopedFaultHook& operator=(const ScopedFaultHook&) = delete;
};

struct SnapshotEntry {
    bool is_dir = false;
    std::uint64_t size = 0;
    Digest256 digest{};
    std::optional<std::int64_t> mtime_ns;
    std::map<std::string, Digest256> alt_streams;
#if defined(_WIN32)
    std::uint32_t attrs = 0;
#else
    std::uint32_t mode = 0;
#endif
};

std::map<std::string, SnapshotEntry> snapshot_tree(const stdfs::path& root) {
    std::map<std::string, SnapshotEntry> out;
    fs::ScanOptions so;
    so.capture_security = false;
    so.capture_ownership = false;
    so.capture_xattrs = false;
    const auto sc = fs::scan(std::array{root}, so);
    EXPECT_TRUE(sc) << (sc ? "" : sc.error().message);
    if (!sc)
        return out;
    std::vector<std::string> paths(sc->entries.size());
    for (std::size_t i = 0; i < sc->entries.size(); ++i) {
        const auto& se = sc->entries[i];
        paths[i] = se.entry.parent ? paths[static_cast<std::size_t>(se.entry.parent - 1)] + "/" +
                                         unicode::to_display_utf8(se.entry.name)
                                   : unicode::to_display_utf8(se.entry.name);
        SnapshotEntry snap;
        snap.is_dir = se.entry.type == archive::EntryType::directory;
        snap.size = se.entry.size;
        snap.mtime_ns = se.entry.meta.mtime_ns;
#if defined(_WIN32)
        constexpr std::uint32_t kMask = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                                        FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_DIRECTORY;
        snap.attrs = se.entry.meta.win_attributes.value_or(0) & kMask;
#else
        snap.mode = se.entry.meta.posix_mode.value_or(0) & 0777u;
#endif
        if (!snap.is_dir) {
            const Bytes raw = read_bytes(se.source);
            snap.digest = Blake3::hash(raw);
        }
#if defined(_WIN32)
        for (const auto& a : se.alt_streams) {
            const stdfs::path ap = se.source.native() + L":" + unicode::wtf8_to_wide(a.name);
            snap.alt_streams[a.name] = Blake3::hash(read_bytes(ap));
        }
#endif
        out[paths[i]] = std::move(snap);
    }
    return out;
}

void expect_trees_equal(const stdfs::path& expected_root, const stdfs::path& extracted_parent,
                        const std::string& root_name, bool check_attrs = true) {
    const auto a = snapshot_tree(expected_root);
    const auto b = snapshot_tree(extracted_parent / root_name);
    ASSERT_EQ(a.size(), b.size());
    for (const auto& [path, x] : a) {
        const auto it = b.find(path);
        ASSERT_NE(it, b.end()) << "missing extracted item: " << path;
        const auto& y = it->second;
        EXPECT_EQ(x.is_dir, y.is_dir) << path;
        if (!x.is_dir) {
            EXPECT_EQ(x.size, y.size) << path;
            EXPECT_EQ(x.digest, y.digest) << path;
        }
        EXPECT_EQ(x.mtime_ns, y.mtime_ns) << path;
        EXPECT_EQ(x.alt_streams, y.alt_streams) << path;
        if (check_attrs && !x.is_dir) {
#if defined(_WIN32)
            EXPECT_EQ(x.attrs, y.attrs) << path;
#else
            EXPECT_EQ(x.mode, y.mode) << path;
#endif
        }
    }
}

void verify_and_extract_matches(const stdfs::path& archive_path, const stdfs::path& src_root,
                                const stdfs::path& out_dir, std::string_view password = {},
                                bool check_attrs = true) {
    std::error_code ec;
    stdfs::remove_all(out_dir, ec);
    VerifyOptions vo;
    vo.threads = 2;
    if (!password.empty())
        vo.password = [password] { return archive::SecretBytes::copy(password); };
    Progress vp;
    const auto vr = verify_archive(archive_path, vo, vp);
    ASSERT_TRUE(vr) << vr.error().message;
    ASSERT_TRUE(vr->ok());
    ASSERT_TRUE(vr->recovery_warning.empty()) << vr->recovery_warning;

    ExtractOptions eo;
    eo.archive = archive_path;
    eo.destination = out_dir;
    eo.existing = ExistingPolicy::overwrite;
    eo.links = LinkPolicy::restore;
    eo.threads = 2;
    eo.password = vo.password;
    Progress ep;
    const auto er = extract_archive(eo, ep);
    ASSERT_TRUE(er) << er.error().message;
    ASSERT_TRUE(er->ok());
    expect_trees_equal(src_root, out_dir, src_root.filename().string(), check_attrs);
}

Result<CreateReport> make_initial_archive(const stdfs::path& archive_path, std::vector<stdfs::path> inputs,
                                          const config::Profile& profile, std::string_view password = {},
                                          unsigned recovery_pct = 0, bool deterministic = false) {
    CreateOptions co;
    co.inputs = std::move(inputs);
    co.output = archive_path;
    co.profile = profile;
    co.overwrite = true;
    co.deterministic = deterministic;
    co.threads = 2;
    co.recovery_percent = recovery_pct;
    if (!password.empty())
        co.encryption = archive::EncryptOptions{password, 1, 8192};
    Progress pr;
    return create_archive(co, pr);
}

Result<CreateReport> make_initial_archive(const stdfs::path& archive_path, std::vector<stdfs::path> inputs,
                                          std::string_view profile_name = "Quick",
                                          std::string_view password = {}, unsigned recovery_pct = 0,
                                          bool deterministic = false) {
    return make_initial_archive(archive_path, std::move(inputs), *config::find_builtin(profile_name),
                                password, recovery_pct, deterministic);
}

} // namespace

TEST(Update, UnchangedFilesCopyBlocksWithoutReencodingAndGetNewUuid) {
    TempDir t("update-unchanged");
    const stdfs::path src = t / "folder";
    std::mt19937 g(101);
    write_bytes(src / "a.txt", compressible_bytes(64'000, g));
    write_bytes(src / "sub" / "b.bin", random_bytes(32'000, g));

    const stdfs::path arc = t / "backup.pkra";
    const auto cr = make_initial_archive(arc, {src});
    ASSERT_TRUE(cr) << cr.error().message;

    std::array<std::uint8_t, 16> old_uuid{};
    std::uint64_t old_blocks = 0;
    {
        const auto rd = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(rd);
        old_uuid = rd->header().uuid;
        old_blocks = rd->index().blocks.size();
    }

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Balanced");
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_TRUE(ur->written);
    EXPECT_TRUE(ur->post_write_verified);
    EXPECT_EQ(ur->added, 0u);
    EXPECT_EQ(ur->changed, 0u);
    EXPECT_EQ(ur->moved, 0u);
    EXPECT_EQ(ur->deleted, 0u);
    EXPECT_EQ(ur->unchanged, 2u);
    EXPECT_EQ(ur->blocks_copied, old_blocks);
    EXPECT_EQ(ur->blocks_encoded, 0u);

    const auto rd2 = archive::ArchiveReader::open(arc);
    ASSERT_TRUE(rd2);
    EXPECT_NE(rd2->header().uuid, old_uuid);
    verify_and_extract_matches(arc, src, t / "out");
}

TEST(Update, CheckContentDetectsModifiedFileWithSameSizeAndTimestamp) {
    TempDir t("update-check-content");
    const stdfs::path src = t / "folder";
    const stdfs::path fpath = src / "same_time.txt";
    write_text(fpath, "AAAAAAAAAA0123456789");
    const auto orig_time = stdfs::last_write_time(fpath);

    const stdfs::path arc = t / "backup.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}));

    // Rewrite same length, restore identical mtime.
    write_text(fpath, "BBBBBBBBBB9876543210");
    stdfs::last_write_time(fpath, orig_time);

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    Progress pr;
    const auto ur_fast = update_archive(uo, pr);
    ASSERT_TRUE(ur_fast) << ur_fast.error().message;
    EXPECT_EQ(ur_fast->unchanged, 1u);
    EXPECT_EQ(ur_fast->changed, 0u);

    uo.check_content = true;
    const auto ur_hash = update_archive(uo, pr);
    ASSERT_TRUE(ur_hash) << ur_hash.error().message;
    EXPECT_EQ(ur_hash->unchanged, 0u);
    EXPECT_EQ(ur_hash->changed, 1u);
    verify_and_extract_matches(arc, src, t / "out");
}

TEST(Update, MovedFilesReuseOldBlocksAndShowInDryRun) {
    TempDir t("update-moved");
    const stdfs::path src = t / "folder";
    std::mt19937 g(202);
    write_bytes(src / "stay.bin", random_bytes(40'000, g));
    write_bytes(src / "old_name.bin", random_bytes(50'000, g));

    const stdfs::path arc = t / "backup.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}));

    stdfs::create_directories(src / "moved_dir");
    stdfs::rename(src / "old_name.bin", src / "moved_dir" / "new_name.bin");

    const Bytes before_bytes = read_bytes(arc);
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.dry_run = true;
    uo.threads = 2;
    Progress pr;
    const auto dry = update_archive(uo, pr);
    ASSERT_TRUE(dry) << dry.error().message;
    EXPECT_TRUE(dry->dry_run);
    EXPECT_FALSE(dry->written);
    EXPECT_EQ(dry->moved, 1u);
    EXPECT_EQ(dry->added, 0u);
    EXPECT_EQ(dry->deleted, 0u);
    EXPECT_EQ(dry->unchanged, 1u);
    EXPECT_EQ(read_bytes(arc), before_bytes);

    uo.dry_run = false;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_EQ(ur->moved, 1u);
    EXPECT_EQ(ur->added, 0u);
    EXPECT_EQ(ur->deleted, 0u);
    EXPECT_EQ(ur->blocks_encoded, 0u);
    EXPECT_GE(ur->blocks_copied, 1u);
    verify_and_extract_matches(arc, src, t / "out");
}

TEST(Update, KeepDeletedPreservesGoneFilesAndReplacesTypeCollisions) {
    TempDir t("update-keep-deleted");
    const stdfs::path src = t / "folder";
    write_text(src / "keep_me.txt", "staying on disk");
    write_text(src / "gone.txt", "deleted from disk");
    write_text(src / "becomes_dir", "used to be a file");

    const stdfs::path arc = t / "backup.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}));

    stdfs::remove(src / "gone.txt");
    stdfs::remove(src / "becomes_dir");
    stdfs::create_directories(src / "becomes_dir");
    write_text(src / "becomes_dir" / "child.txt", "new child in dir");

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.keep_deleted = true;
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_EQ(ur->kept_deleted, 1u);
    EXPECT_EQ(ur->added, 1u);
    EXPECT_EQ(ur->deleted, 1u); // becomes_dir file replaced by folder
    EXPECT_FALSE(ur->notes.empty());

    // Extract and verify gone.txt is still present and becomes_dir is now a directory.
    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    Progress ep;
    const auto er = extract_archive(eo, ep);
    ASSERT_TRUE(er) << er.error().message;
    EXPECT_TRUE(stdfs::is_regular_file(t / "out" / "folder" / "gone.txt"));
    EXPECT_TRUE(stdfs::is_directory(t / "out" / "folder" / "becomes_dir"));
    EXPECT_TRUE(stdfs::is_regular_file(t / "out" / "folder" / "becomes_dir" / "child.txt"));
}

TEST(Update, UntouchedTopLevelFoldersStayIntact) {
    TempDir t("update-untouched");
    const stdfs::path a = t / "dirA";
    const stdfs::path b = t / "dirB";
    write_text(a / "one.txt", "first version");
    write_text(b / "two.txt", "untouched folder content");

    const stdfs::path arc = t / "backup.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {a, b}));

    write_text(a / "one.txt", "second version of one.txt with extra bytes");
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {a};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    ASSERT_EQ(ur->untouched_roots.size(), 1u);
    EXPECT_EQ(ur->untouched_roots[0], "dirB");
    EXPECT_EQ(ur->untouched_files, 1u);
    EXPECT_EQ(ur->changed, 1u);

    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    Progress ep;
    ASSERT_TRUE(extract_archive(eo, ep));
    expect_trees_equal(a, t / "out", "dirA");
    expect_trees_equal(b, t / "out", "dirB");
}

TEST(Update, UnreadableFileKeepsOldVersionWithWarningOrAborts) {
    TempDir t("update-unreadable");
    const stdfs::path src = t / "folder";
    const stdfs::path locked = src / "secret.txt";
    write_text(locked, "original secret content");
    write_text(src / "other.txt", "other content");

    const stdfs::path arc = t / "backup.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}));

    // Modify size so update must try reading `locked`.
    write_text(locked, "modified secret content that will fail to open");

    const auto denied_code = [] {
#if defined(_WIN32)
        return static_cast<int>(ERROR_ACCESS_DENIED);
#else
        return EACCES;
#endif
    }();
    {
        const ScopedFaultHook hook(
            [&](fs::testing::IoOp op, const stdfs::path& p, std::uint64_t, std::size_t) {
                if (op == fs::testing::IoOp::open && p.filename() == "secret.txt")
                    return denied_code;
                return 0;
            });
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        uo.threads = 2;
        Progress pr;
        const auto ur = update_archive(uo, pr);
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_FALSE(ur->issues.empty());

        // Abort policy must refuse without modifying the archive.
        const Bytes before = read_bytes(arc);
        uo.unreadable = UnreadablePolicy::abort;
        const auto aborted = update_archive(uo, pr);
        ASSERT_FALSE(aborted);
        EXPECT_EQ(read_bytes(arc), before);
    }

    // Verify extracted secret.txt kept its ORIGINAL content.
    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    Progress ep;
    ASSERT_TRUE(extract_archive(eo, ep));
    const Bytes got = read_bytes(t / "out" / "folder" / "secret.txt");
    EXPECT_EQ(std::string(got.begin(), got.end()), "original secret content");
}

namespace {

// Updates `arc` from `src` while every item called `name` refuses to be opened or listed, from the open
// number `first` on.
Result<UpdateReport> update_while_denied(const stdfs::path& arc, const stdfs::path& src,
                                         std::string_view name, bool dry_run = false,
                                         UnreadablePolicy unreadable = UnreadablePolicy::skip,
                                         int first = 1) {
    int opened = 0;
    const ScopedFaultHook hook([&](fs::testing::IoOp op, const stdfs::path& p, std::uint64_t, std::size_t) {
        const bool denied =
            p.filename() == stdfs::path(name) &&
            (op == fs::testing::IoOp::list || (op == fs::testing::IoOp::open && ++opened >= first));
#if defined(_WIN32)
        return denied ? static_cast<int>(ERROR_ACCESS_DENIED) : 0;
#else
        return denied ? EACCES : 0;
#endif
    });
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    uo.dry_run = dry_run;
    uo.unreadable = unreadable;
    Progress pr;
    return update_archive(uo, pr);
}

// The archived files below the folder `root`, by their path in it.
std::map<std::string, std::string> archived_texts(const stdfs::path& arc, const stdfs::path& root,
                                                  const stdfs::path& out) {
    stdfs::remove_all(out);
    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = out;
    Progress ep;
    const auto x = extract_archive(eo, ep);
    EXPECT_TRUE(x) << (x ? "" : x.error().message);
    std::map<std::string, std::string> texts;
    const stdfs::path top = out / root.filename();
    for (const auto& e : stdfs::recursive_directory_iterator(top)) {
        if (!e.is_regular_file())
            continue;
        const Bytes b = read_bytes(e.path());
        texts[e.path().lexically_relative(top).generic_string()] = std::string(b.begin(), b.end());
    }
    return texts;
}

bool any_issue_names(const UpdateReport& r, std::string_view text) {
    return std::ranges::any_of(r.issues, [&](const auto& i) { return i.message.contains(text); });
}

} // namespace

TEST(Update, RenamedFileThatCannotBeReadKeepsItsOldEntry) {
    using Texts = std::map<std::string, std::string>;
    struct Case {
        const char* what;
        std::function<void(const stdfs::path&)> rename;
        const char* denied;
        const char* kept;
        Texts during; // archived while it cannot be read
        Texts after;  // and once it can
    };
    const std::string text = "the only copy of this text";
    const std::array cases{
        Case{"to a new name", [](const stdfs::path& s) { stdfs::rename(s / "a" / "old.txt", s / "new.txt"); },
             "new.txt", "folder/a/old.txt", Texts{{"a/old.txt", text}, {"other.txt", "other"}},
             Texts{{"new.txt", text}, {"other.txt", "other"}}},
        Case{"over an existing name",
             [](const stdfs::path& s) { stdfs::rename(s / "a" / "old.txt", s / "other.txt"); }, "other.txt",
             "folder/a/old.txt", Texts{{"a/old.txt", text}, {"other.txt", "other"}},
             Texts{{"other.txt", text}}},
        Case{"with its folder, which cannot be listed",
             [](const stdfs::path& s) { stdfs::rename(s / "a", s / "b"); }, "b", "folder/a/old.txt",
             Texts{{"a/old.txt", text}, {"other.txt", "other"}},
             Texts{{"b/old.txt", text}, {"other.txt", "other"}}},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.what);
        TempDir t("update-renamed-unreadable");
        const stdfs::path src = t / "folder";
        const stdfs::path arc = t / "backup.pkra";
        write_text(src / "a" / "old.txt", text);
        write_text(src / "other.txt", "other");
        ASSERT_TRUE(make_initial_archive(arc, {src}));
        const Bytes before = read_bytes(arc);
        c.rename(src);

        const auto dry = update_while_denied(arc, src, c.denied, true);
        ASSERT_TRUE(dry) << dry.error().message;
        EXPECT_EQ(dry->kept_deleted, 1u);
        EXPECT_EQ(dry->deleted, 0u);
        EXPECT_TRUE(any_issue_names(*dry, c.kept));
        EXPECT_FALSE(update_while_denied(arc, src, c.denied, true, UnreadablePolicy::abort));
        EXPECT_FALSE(update_while_denied(arc, src, c.denied, false, UnreadablePolicy::abort));
        EXPECT_EQ(read_bytes(arc), before);

        const auto ur = update_while_denied(arc, src, c.denied);
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_EQ(ur->kept_deleted, 1u);
        EXPECT_EQ(ur->deleted, 0u);
        EXPECT_TRUE(any_issue_names(*ur, c.kept));
        EXPECT_EQ(archived_texts(arc, src, t / "out"), c.during);

        const auto again = update_while_denied(arc, src, "nothing");
        ASSERT_TRUE(again) << again.error().message;
        EXPECT_TRUE(again->issues.empty());
        EXPECT_EQ(archived_texts(arc, src, t / "out"), c.after);
    }
}

TEST(Update, OnlyWhatNoOtherFileClaimsIsKeptForAnUnreadableFile) {
    TempDir t("update-unreadable-claims");
    const stdfs::path src = t / "folder";
    const stdfs::path arc = t / "backup.pkra";
    write_text(src / "one.txt", "text number 1");
    write_text(src / "two.txt", "text number 2");
    write_text(src / "three.txt", "a longer text number 3");
    ASSERT_TRUE(make_initial_archive(arc, {src}));

    // "moved-1.txt" comes first in the folder and cannot be read; "moved-2.txt" then claims "two.txt".
    stdfs::rename(src / "one.txt", src / "moved-1.txt");
    stdfs::rename(src / "two.txt", src / "moved-2.txt");
    stdfs::remove(src / "three.txt");
    const auto ur = update_while_denied(arc, src, "moved-1.txt");
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_EQ(ur->moved, 1u);
    EXPECT_EQ(ur->deleted, 1u);
    EXPECT_EQ(ur->kept_deleted, 1u);
    EXPECT_EQ(
        archived_texts(arc, src, t / "out"),
        (std::map<std::string, std::string>{{"moved-2.txt", "text number 2"}, {"one.txt", "text number 1"}}));
}

TEST(Update, RefusesWhenTheOldPlaceOfAnUnreadableFileIsTaken) {
    for (const bool parent_taken : {false, true}) {
        SCOPED_TRACE(parent_taken);
        TempDir t("update-unreadable-taken");
        const stdfs::path src = t / "folder";
        const stdfs::path arc = t / "backup.pkra";
        write_text(src / "a" / "old.txt", "the only copy of this text");
        ASSERT_TRUE(make_initial_archive(arc, {src}));
        const Bytes before = read_bytes(arc);
        stdfs::rename(src / "a" / "old.txt", src / "new.txt");
        if (parent_taken) {
            stdfs::remove(src / "a");
            write_text(src / "a", "a file now");
        } else {
            stdfs::create_directory(src / "a" / "old.txt");
        }
        const auto refused = update_while_denied(arc, src, "new.txt");
        ASSERT_FALSE(refused);
        EXPECT_TRUE(refused.error().message.contains("folder/a/old.txt")) << refused.error().message;
        EXPECT_EQ(read_bytes(arc), before);
        const auto ur = update_while_denied(arc, src, "nothing");
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_EQ(archived_texts(arc, src, t / "out").at("new.txt"), "the only copy of this text");
    }
}

TEST(Update, RefusesWhenAFileCannotBeReadAnyMoreAfterPlanning) {
    TempDir t("update-unreadable-later");
    const stdfs::path src = t / "folder";
    const stdfs::path arc = t / "backup.pkra";
    write_text(src / "gone.txt", "text number 1");
    write_text(src / "stays.txt", "stays");
    ASSERT_TRUE(make_initial_archive(arc, {src}));
    const Bytes before = read_bytes(arc);
    stdfs::remove(src / "gone.txt");
    write_text(src / "new.txt", "text number 2"); // of the same size, so it is read while planning
    const auto refused = update_while_denied(arc, src, "new.txt", false, UnreadablePolicy::skip, 2);
    ASSERT_FALSE(refused);
    EXPECT_TRUE(refused.error().message.contains("folder/gone.txt")) << refused.error().message;
    EXPECT_EQ(read_bytes(arc), before);
    const auto ur = update_while_denied(arc, src, "nothing");
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_EQ(archived_texts(arc, src, t / "out"),
              (std::map<std::string, std::string>{{"new.txt", "text number 2"}, {"stays.txt", "stays"}}));
}

TEST(Update, UnlistableFolderThatWasEmptyDoesNotKeepDeletedFiles) {
    TempDir t("update-unlistable-empty");
    const stdfs::path src = t / "folder";
    const stdfs::path arc = t / "backup.pkra";
    write_text(src / "gone.txt", "deleted on purpose");
    write_text(src / "stays.txt", "stays");
    stdfs::create_directory(src / "System Volume Information");
    ASSERT_TRUE(make_initial_archive(arc, {src}));
    stdfs::remove(src / "gone.txt");
    const auto ur = update_while_denied(arc, src, "System Volume Information");
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_EQ(ur->deleted, 1u);
    EXPECT_EQ(ur->kept_deleted, 0u);
    EXPECT_FALSE(ur->issues.empty());
}

TEST(Update, RefusesMissingEmptyDeterministicAndDamagedArchives) {
    TempDir t("update-refuse");
    const stdfs::path src = t / "folder";
    std::mt19937 g(303);
    write_bytes(src / "data.bin", random_bytes(40'000, g));

    // Deterministic archive must be refused with "create" named.
    const stdfs::path det_arc = t / "det.pkra";
    ASSERT_TRUE(make_initial_archive(det_arc, {src}, "Quick", {}, 0, true));
    {
        UpdateOptions uo;
        uo.archive = det_arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        Progress pr;
        const auto r = update_archive(uo, pr);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::invalid_argument);
        EXPECT_NE(r.error().message.find("create"), std::string::npos) << r.error().message;
    }

    // Non-deterministic archive with a recovery record for damage tests.
    const stdfs::path arc = t / "normal.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick", {}, 5, false));
    const Bytes intact = read_bytes(arc);

    // Missing input folder refused.
    {
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {t / "does_not_exist"};
        uo.profile = *config::find_builtin("Quick");
        Progress pr;
        const auto r = update_archive(uo, pr);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::not_found);
        EXPECT_EQ(read_bytes(arc), intact);
    }

    // Empty input folder refused when archive is not empty.
    {
        const stdfs::path empty_dir = t / "folder_empty";
        stdfs::create_directories(empty_dir);
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {empty_dir};
        uo.profile = *config::find_builtin("Quick");
        Progress pr;
        const auto r = update_archive(uo, pr);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::invalid_argument);
        EXPECT_EQ(read_bytes(arc), intact);
    }

    // Damaged block payload refused (both normal and --dry-run), naming "repair".
    {
        Bytes bad = intact;
        const auto rd = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(rd && !rd->index().blocks.empty());
        const auto off = static_cast<std::size_t>(rd->index().blocks[0].offset + archive::kBlockHeaderSize);
        bad[off] ^= 0xFF;
        write_bytes(arc, bad);

        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        Progress pr;
        const auto r = update_archive(uo, pr);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::corrupt);
        EXPECT_NE(r.error().message.find("repair"), std::string::npos) << r.error().message;
        EXPECT_EQ(read_bytes(arc), bad);

        uo.dry_run = true;
        const auto r_dry = update_archive(uo, pr);
        ASSERT_FALSE(r_dry);
        EXPECT_NE(r_dry.error().message.find("repair"), std::string::npos) << r_dry.error().message;
    }

    // Damaged recovery record also refused naming "repair".
    {
        Bytes bad = intact;
        bad[bad.size() - archive::kTrailerSize - 100] ^= 0x5A;
        write_bytes(arc, bad);
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        Progress pr;
        const auto r = update_archive(uo, pr);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().code, ErrorCode::corrupt);
        EXPECT_NE(r.error().message.find("repair"), std::string::npos) << r.error().message;
    }
}

namespace {
// Build a deterministic multi-block archive where each block holds `files_per_block`
// files of `file_bytes` each (with real disk metadata so unmodified files match).
Status make_multiblock_archive(const stdfs::path& arc, const stdfs::path& src, int num_blocks,
                               int files_per_block, std::size_t file_bytes, std::mt19937& g) {
    const auto* zstd = Registry::instance().block_method(method_id::zstd);
    if (!zstd)
        return make_error(ErrorCode::internal, "zstd missing");
    const auto zstd_params = default_params(zstd->info());
    const archive::StageSpec spec{zstd, zstd_params};

    std::vector<std::vector<std::pair<std::string, Bytes>>> blocks_data(static_cast<std::size_t>(num_blocks));
    for (int b = 0; b < num_blocks; ++b) {
        for (int f = 0; f < files_per_block; ++f) {
            const std::string name = "b" + std::to_string(b) + "_f" + std::to_string(f) + ".txt";
            Bytes data = compressible_bytes(file_bytes, g);
            write_bytes(src / name, data);
            blocks_data[static_cast<std::size_t>(b)].emplace_back(name, std::move(data));
        }
    }

    const auto scan = fs::scan(std::array<stdfs::path, 1>{src}, {});
    if (!scan)
        return std::unexpected(scan.error());
    std::map<std::string, archive::Metadata> metas;
    for (const auto& se : scan->entries)
        metas[se.entry.name] = se.entry.meta;

    archive::WriterOptions wo;
    wo.overwrite = true;
    auto wr = archive::ArchiveWriter::create(arc, wo);
    if (!wr)
        return std::unexpected(wr.error());

    auto& idx = wr->index();
    archive::Entry e_dir;
    e_dir.type = archive::EntryType::directory;
    e_dir.name = src.filename().string();
    e_dir.meta = metas[e_dir.name];
    idx.entries.push_back(std::move(e_dir));

    for (int b = 0; b < num_blocks; ++b) {
        Bytes raw;
        raw.reserve(static_cast<std::size_t>(files_per_block) * file_bytes);
        for (const auto& [name, data] : blocks_data[static_cast<std::size_t>(b)])
            raw.insert(raw.end(), data.begin(), data.end());
        const auto enc = archive::encode_block(raw, std::span(&spec, 1), BlockContext{});
        if (!enc)
            return std::unexpected(enc.error());
        const auto bid = wr->add_block(*enc);
        if (!bid)
            return std::unexpected(bid.error());
        std::uint64_t off = 0;
        for (const auto& [name, data] : blocks_data[static_cast<std::size_t>(b)]) {
            const Digest256 dig = Blake3::hash(data);
            const std::uint64_t cid = idx.chunks.size();
            idx.chunks.push_back({*bid, off, data.size(), dig});
            off += data.size();
            const std::uint64_t sid = idx.streams.size();
            archive::StreamDesc sd;
            sd.size = data.size();
            sd.chunks = {{cid, 1}};
            idx.streams.push_back(std::move(sd));
            archive::Entry e;
            e.type = archive::EntryType::file;
            e.parent = 1;
            e.name = name;
            e.size = data.size();
            e.stream = sid;
            e.digest = dig;
            e.meta = metas[name];
            idx.entries.push_back(std::move(e));
        }
    }
    const auto fin = wr->finish();
    if (!fin)
        return std::unexpected(fin.error());
    return {};
}
} // namespace

TEST(Update, QuarterDeadBlockIsReencodedAndHalfBytesTriggersFreshRebuild) {
    TempDir t("update-thresholds");
    const stdfs::path src = t / "folder";
    std::mt19937 g(404);
    // 10 blocks x (4 files x 10 KiB = 40 KiB/block) = 400 KiB total.
    const stdfs::path arc = t / "backup.pkra";
    const auto mk = make_multiblock_archive(arc, src, 10, 4, 10'000, g);
    ASSERT_TRUE(mk) << mk.error().message;

    // Delete 1 of 4 files in block 0 -> 25% dead in block 0 (<= 25%) and 2.5% whole archive (<= 3%)
    // -> all 10 blocks kept without re-encoding!
    stdfs::remove(src / "b0_f0.txt");
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.profile.solid.enabled = false; // isolate per-block 25% and fresh-rebuild thresholds
    uo.threads = 2;
    Progress pr;
    const auto r1 = update_archive(uo, pr);
    ASSERT_TRUE(r1) << r1.error().message;
    EXPECT_EQ(r1->blocks_copied, 10u);
    EXPECT_EQ(r1->blocks_encoded, 0u);
    EXPECT_FALSE(r1->rebuilt_fresh);
    verify_and_extract_matches(arc, src, t / "out1");

    // Delete 2nd of 4 files in block 0 -> 50% dead in block 0 (> 25%) -> only block 0 dropped!
    stdfs::remove(src / "b0_f1.txt");
    const auto r2 = update_archive(uo, pr);
    ASSERT_TRUE(r2) << r2.error().message;
    EXPECT_EQ(r2->blocks_copied, 9u);
    EXPECT_GE(r2->blocks_encoded, 1u);
    EXPECT_FALSE(r2->rebuilt_fresh);
    verify_and_extract_matches(arc, src, t / "out2");

    // Add a 500 KiB file (> 50% of total content) -> fresh rebuild!
    write_bytes(src / "big.txt", compressible_bytes(500'000, g));
    const auto r3 = update_archive(uo, pr);
    ASSERT_TRUE(r3) << r3.error().message;
    EXPECT_TRUE(r3->rebuilt_fresh);
    EXPECT_EQ(r3->blocks_copied, 0u);
    verify_and_extract_matches(arc, src, t / "out3");
}

TEST(Update, WholeArchiveThreePercentDeadLimitReencodesDeadestBlocks) {
    TempDir t("update-whole-dead-limit");
    const stdfs::path src = t / "folder";
    std::mt19937 g(405);
    // 10 blocks x (10 files x 4 KiB = 40 KiB/block) = 400 KiB total.
    const stdfs::path arc = t / "whole_dead.pkra";
    const auto mk = make_multiblock_archive(arc, src, 10, 10, 4'000, g);
    ASSERT_TRUE(mk) << mk.error().message;

    // Delete 2 files (20% <= 25%) from block 0, 2 files (20% <= 25%) from block 1, and
    // 1 file (10% <= 25%) from block 2. Every block stays <= 25% dead, but whole-archive
    // dead is 20 KiB / 400 KiB = 5.0% > 3%. The two deadest blocks (0 and 1) must be
    // re-encoded, bringing remaining kept dead bytes to 4 KiB / 320 KiB = 1.25% <= 3%.
    stdfs::remove(src / "b0_f0.txt");
    stdfs::remove(src / "b0_f1.txt");
    stdfs::remove(src / "b1_f0.txt");
    stdfs::remove(src / "b1_f1.txt");
    stdfs::remove(src / "b2_f0.txt");

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.profile.solid.enabled = false; // isolate 3% whole-archive dead limit from small-block joining
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_FALSE(ur->rebuilt_fresh);
    EXPECT_EQ(ur->blocks_copied, 8u);
    EXPECT_GE(ur->blocks_encoded, 1u);
    EXPECT_LE(ur->dead_bytes_kept * 100u, ur->raw_bytes_kept * 3u);
    verify_and_extract_matches(arc, src, t / "out");
}

TEST(Update, ABlockThatIsPackedAnewKeepsItsMethod) {
    TempDir t("update-method");
    const stdfs::path src = t / "folder";
    std::mt19937 g(407);
    for (int i = 0; i < 40; ++i)
        write_bytes(src / ("part_" + std::to_string(i) + ".txt"), compressible_bytes(60'000, g));
    const stdfs::path arc = t / "method.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Balanced"));
    std::vector<archive::Stage> before;
    {
        const auto rd = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(rd);
        ASSERT_EQ(rd->index().blocks.size(), 1u);
        before = rd->index().blocks[0].stages;
    }
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Balanced");
    uo.threads = 2;
    Progress pr;
    const auto by_the_old_method = [](const UpdateReport& r) {
        return std::any_of(r.decisions.begin(), r.decisions.end(), [](const BlockDecision& d) {
            return d.reason.find("the method of the old block") != std::string::npos;
        });
    };

    // 12 of 40 files change: the block is packed anew, but most of its content is old.
    for (int i = 0; i < 12; ++i)
        write_bytes(src / ("part_" + std::to_string(3 * i) + ".txt"), compressible_bytes(61'000, g));
    const auto some = update_archive(uo, pr);
    ASSERT_TRUE(some) << some.error().message;
    EXPECT_EQ(some->blocks_copied, 0u);
    EXPECT_EQ(some->changed, 12u);
    EXPECT_FALSE(some->rebuilt_fresh);
    EXPECT_EQ(some->dead_bytes_kept, 0u);
    EXPECT_TRUE(by_the_old_method(*some));
    verify_and_extract_matches(arc, src, t / "out1");

    // Every file changes, so only the last version of each names the old block.
    for (int i = 0; i < 40; ++i)
        write_bytes(src / ("part_" + std::to_string(i) + ".txt"), compressible_bytes(62'000, g));
    const auto all = update_archive(uo, pr);
    ASSERT_TRUE(all) << all.error().message;
    EXPECT_EQ(all->blocks_copied, 0u);
    EXPECT_TRUE(by_the_old_method(*all));
    verify_and_extract_matches(arc, src, t / "out2");
    const auto rd = archive::ArchiveReader::open(arc);
    ASSERT_TRUE(rd);
    ASSERT_EQ(rd->index().blocks.size(), 1u);
    EXPECT_EQ(rd->index().blocks[0].stages.back().method, before.back().method);
}

TEST(Update, SmallBlocksFromEarlierUpdatesAreJoined) {
    TempDir t("update-join-small");
    const stdfs::path src = t / "folder";
    std::mt19937 g(406);
    // Main solid text block (~1.6 MiB raw) across 8 compressible files, plus one small
    // unrelated-lane binary block (~60 KiB) that text-only updates must leave untouched.
    for (int i = 0; i < 8; ++i)
        write_bytes(src / ("base_" + std::to_string(i) + ".txt"), compressible_bytes(200'000, g));
    Bytes bin_data(60'000, std::uint8_t{0});
    for (std::size_t i = 0; i < bin_data.size(); i += 8)
        bin_data[i] = static_cast<std::uint8_t>(i & 0xFFu);
    write_bytes(src / "table.bin", bin_data);

    const stdfs::path arc = t / "join.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));
    std::size_t initial_blocks = 0;
    {
        const auto rd = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(rd);
        initial_blocks = rd->index().blocks.size();
    }

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    Progress pr;

    std::uint64_t joined_total = 0;
    std::uint64_t final_blocks = 0;
    for (int step = 0; step < 6; ++step) {
        write_bytes(src / ("add_" + std::to_string(step) + ".txt"), compressible_bytes(35'000, g));
        const auto ur = update_archive(uo, pr);
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_FALSE(ur->rebuilt_fresh);
        EXPECT_GE(ur->blocks_copied, initial_blocks); // main text + untouched binary blocks stay copied
        EXPECT_LE(ur->dead_bytes_kept * 100u, ur->raw_bytes_kept * 3u);
        if (step == 0) {
            EXPECT_EQ(ur->blocks_joined, 0u); // unrelated small binary block not touched
        } else {
            EXPECT_GE(ur->blocks_joined, 1u);
        }
        joined_total += ur->blocks_joined;
        final_blocks = ur->blocks;
    }
    EXPECT_GE(joined_total, 5u);
    // Instead of accumulating initial_blocks + 6 blocks, earlier small text blocks stay consolidated.
    EXPECT_LE(final_blocks, initial_blocks + 1u);
    verify_and_extract_matches(arc, src, t / "out");
}

TEST(Update, EncryptedArchiveResealsWithFreshKeySaltAndPreservedKdfCost) {
    TempDir t("update-encrypted");
    const stdfs::path src = t / "folder";
    write_text(src / "a.txt", "encrypted file one");
    write_text(src / "b.txt", "encrypted file two");

    const stdfs::path arc = t / "enc.pkra";
    CreateOptions co;
    co.inputs = {src};
    co.output = arc;
    co.profile = *config::find_builtin("Quick");
    co.overwrite = true;
    co.encryption = archive::EncryptOptions{"correct-horse", 2, 16384};
    co.threads = 2;
    Progress pr;
    ASSERT_TRUE(create_archive(co, pr));

    std::array<std::uint8_t, 16> old_uuid{};
    std::array<std::uint8_t, 16> old_salt{};
    {
        const auto rd =
            archive::ArchiveReader::open(arc, {}, [] { return archive::SecretBytes::copy("correct-horse"); });
        ASSERT_TRUE(rd && rd->encrypted() && rd->encryption_record().has_value());
        old_uuid = rd->header().uuid;
        old_salt = rd->encryption_record()->salt;
        EXPECT_EQ(rd->encryption_record()->opslimit, 2u);
        EXPECT_EQ(rd->encryption_record()->memlimit, 16384u);
    }

    write_text(src / "c.txt", "newly added encrypted file");

    // Wrong password fails without modifying the archive.
    {
        const Bytes before = read_bytes(arc);
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        uo.password = [] { return archive::SecretBytes::copy("wrong-password"); };
        const auto bad = update_archive(uo, pr);
        ASSERT_FALSE(bad);
        EXPECT_EQ(bad.error().code, ErrorCode::authentication_failed);
        EXPECT_EQ(read_bytes(arc), before);
    }

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.password = [] { return archive::SecretBytes::copy("correct-horse"); };
    uo.threads = 2;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_GT(ur->encryption_overhead_bytes, 0u);
    EXPECT_GE(ur->blocks_copied, 1u);

    {
        const auto rd =
            archive::ArchiveReader::open(arc, {}, [] { return archive::SecretBytes::copy("correct-horse"); });
        ASSERT_TRUE(rd && rd->encrypted() && rd->encryption_record().has_value());
        EXPECT_NE(rd->header().uuid, old_uuid);
        EXPECT_NE(rd->encryption_record()->salt, old_salt);
        EXPECT_EQ(rd->encryption_record()->opslimit, 2u);
        EXPECT_EQ(rd->encryption_record()->memlimit, 16384u);
    }
    verify_and_extract_matches(arc, src, t / "out", "correct-horse");
}

TEST(Update, RecoveryRecordIsInheritedAndCanBeOverridden) {
    TempDir t("update-recovery");
    const stdfs::path src = t / "folder";
    std::mt19937 g(505);
    write_bytes(src / "noise.bin", random_bytes(450'000, g));

    const stdfs::path arc = t / "rec.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick", {}, 5));

    write_bytes(src / "extra.bin", random_bytes(10'000, g));
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    Progress pr;
    const auto ur1 = update_archive(uo, pr);
    ASSERT_TRUE(ur1) << ur1.error().message;
    EXPECT_EQ(ur1->recovery_percent, 5u);
    EXPECT_GT(ur1->recovery_bytes, 0u);
    verify_and_extract_matches(arc, src, t / "out1");

    // Override to 0 removes the recovery record and writes format 1.1.
    uo.recovery_percent = 0;
    const auto ur2 = update_archive(uo, pr);
    ASSERT_TRUE(ur2) << ur2.error().message;
    EXPECT_EQ(ur2->recovery_percent, 0u);
    EXPECT_EQ(ur2->recovery_bytes, 0u);
    {
        const auto rd = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(rd);
        EXPECT_EQ(rd->header().format_minor, 1u);
    }
    verify_and_extract_matches(arc, src, t / "out2");

    // Override to 10 adds a 10% record back.
    uo.recovery_percent = 10;
    const auto ur3 = update_archive(uo, pr);
    ASSERT_TRUE(ur3) << ur3.error().message;
    EXPECT_EQ(ur3->recovery_percent, 10u);
    EXPECT_GT(ur3->recovery_bytes, 0u);
    verify_and_extract_matches(arc, src, t / "out3");
}

TEST(Update, MetadataPermissionsAndAlternateStreamsAreUpdated) {
    TempDir t("update-meta");
    const stdfs::path src = t / "folder";
    const stdfs::path f = src / "doc.txt";
    write_text(f, "stable content for metadata test");
#if defined(_WIN32)
    write_text(f.native() + L":note", "ads version 1");
#else
    ::chmod(f.c_str(), 0644);
#endif

    const stdfs::path arc = t / "meta.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

#if defined(_WIN32)
    SetFileAttributesW(fs::to_native_long_path(f).c_str(), FILE_ATTRIBUTE_HIDDEN);
    write_text(f.native() + L":note", "ads version 2 longer");
#else
    ::chmod(f.c_str(), 0755);
#endif

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    verify_and_extract_matches(arc, src, t / "out", {}, true);
}

TEST(Update, JsonReportAndNoNamesRedactionWork) {
    TempDir t("update-json");
    const stdfs::path src = t / "secret_folder";
    write_text(src / "private_file.txt", "hello");
    const stdfs::path arc = t / "secret.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));
    write_text(src / "new_secret.txt", "world");

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    const std::string jtxt = update_report_json(*ur);
    const auto j = nlohmann::json::parse(jtxt);
    EXPECT_EQ(j["added"], 1);
    EXPECT_EQ(j["unchanged"], 1);
    EXPECT_EQ(j["profile"], "Quick");

    const auto redacted = report_without_names(jtxt);
    ASSERT_TRUE(redacted) << redacted.error().message;
    EXPECT_EQ(redacted->find("secret_folder"), std::string::npos);
    EXPECT_EQ(redacted->find("new_secret.txt"), std::string::npos);
}

namespace {

/// Ten updates of a folder with random changes; every state is extracted and compared. With `many_blocks` the
/// folder has 40 larger files and one or two changes per update, so that updates keep blocks; else they are
/// mostly made anew. Returns how many of the updates copied a block.
unsigned run_random_chains(const TempDir& t, bool many_blocks) {
    unsigned keeping = 0;
    const std::size_t scale = many_blocks ? 12 : 1;
    for (std::uint32_t chain = 0; chain < 10; ++chain) {
        const std::uint32_t seed = 20260600u + chain;
        SCOPED_TRACE("chain=" + std::to_string(chain) + " seed=" + std::to_string(seed));
        std::mt19937 g(seed);
        const stdfs::path src = t / std::string_view("chain_" + std::to_string(chain));
        const stdfs::path arc = t / std::string_view("chain_" + std::to_string(chain) + ".pkra");
        stdfs::create_directories(src);

        std::vector<std::string> live_files;
        int next_id = 0;
        auto make_file = [&](const std::string& rel) {
            const std::size_t sz = scale * (500 + (g() % 4000));
            write_bytes(src / rel, (g() % 2 == 0) ? compressible_bytes(sz, g) : random_bytes(sz, g));
#if defined(_WIN32)
            if (g() % 4 == 0)
                write_text((src / rel).native() + L":tag", "tag-" + std::to_string(g() % 1000));
#else
            ::chmod((src / rel).c_str(), (g() % 3 == 0) ? 0755 : 0644);
#endif
            live_files.push_back(rel);
        };
        for (int i = 0; i < (many_blocks ? 40 : 12); ++i)
            make_file("init_" + std::to_string(next_id++) + ".dat");

        const bool encrypted = (chain == 6 || chain == 7);
        const bool with_recovery = (chain == 8 || chain == 9);
        const std::string pw = encrypted ? "chain-pw-" + std::to_string(chain) : "";
        config::Profile profile = *config::find_builtin("Quick");
        if (many_blocks && chain % 2 == 0)
            profile.solid.block_mib = 1;
        else if (many_blocks)
            profile.solid.enabled = false;
        const auto created = make_initial_archive(arc, {src}, profile, pw, with_recovery ? 5u : 0u);
        EXPECT_TRUE(created) << created.error().message;
        if (!created)
            return keeping;

        for (int step = 0; step < 10; ++step) {
            SCOPED_TRACE("step=" + std::to_string(step));
            for (int op = 0; op < (many_blocks ? 1 + static_cast<int>(chain / 2 % 2) : 10); ++op) {
                const auto kind = static_cast<unsigned>(g() % 5);
                if (kind == 0 || live_files.size() <= 3) {
                    // Add a new file (possibly inside a nested subdir).
                    const std::string dir = (g() % 2 == 0) ? "d" + std::to_string(g() % 4) + "/" : "";
                    const std::string rel = dir + "f" + std::to_string(next_id++) + ".dat";
                    if (!stdfs::exists(src / rel)) {
                        // Ensure parent isn't a regular file.
                        if (!dir.empty() && stdfs::is_regular_file(src / dir.substr(0, dir.size() - 1)))
                            continue;
                        make_file(rel);
                    }
                } else if (kind == 1) {
                    // Modify an existing file.
                    const std::size_t idx = g() % live_files.size();
                    const stdfs::path p = src / live_files[idx];
                    if (stdfs::is_regular_file(p)) {
                        const std::size_t sz = scale * (400 + (g() % 5000));
                        write_bytes(p, (g() % 2 == 0) ? compressible_bytes(sz, g) : random_bytes(sz, g));
                    }
                } else if (kind == 2) {
                    // Move an existing file.
                    const std::size_t idx = g() % live_files.size();
                    const stdfs::path from = src / live_files[idx];
                    const std::string to_rel = "mv_" + std::to_string(next_id++) + ".dat";
                    if (stdfs::is_regular_file(from) && !stdfs::exists(src / to_rel)) {
                        stdfs::rename(from, src / to_rel);
                        live_files[idx] = to_rel;
                    }
                } else if (kind == 3 && live_files.size() > 3) {
                    // Delete an existing file.
                    const std::size_t idx = g() % live_files.size();
                    std::error_code ec;
                    stdfs::remove(src / live_files[idx], ec);
                    live_files.erase(live_files.begin() + static_cast<std::ptrdiff_t>(idx));
                } else if (kind == 4 && live_files.size() > 3) {
                    // Replace a file with a directory containing a file.
                    const std::size_t idx = g() % live_files.size();
                    const std::string rel = live_files[idx];
                    if (stdfs::is_regular_file(src / rel)) {
                        stdfs::remove(src / rel);
                        stdfs::create_directories(src / rel);
                        live_files.erase(live_files.begin() + static_cast<std::ptrdiff_t>(idx));
                        make_file(rel + "/inside_" + std::to_string(next_id++) + ".dat");
                    }
                }
            }
            UpdateOptions uo;
            uo.archive = arc;
            uo.inputs = {src};
            uo.profile = profile;
            uo.check_content = (step % 3 == 0);
            uo.threads = 2;
            if (encrypted)
                uo.password = [&pw] { return archive::SecretBytes::copy(pw); };
            Progress pr;
            const auto ur = update_archive(uo, pr);
            EXPECT_TRUE(ur) << ur.error().message;
            if (!ur)
                return keeping;
            EXPECT_TRUE(ur->post_write_verified);
            keeping += ur->blocks_copied > 0;
            if (with_recovery) {
                EXPECT_GT(ur->recovery_bytes, 0u);
            }
            verify_and_extract_matches(arc, src, t / "extract_check", pw, true);
        }
    }
    return keeping;
}

} // namespace

TEST(Update, TenRandomizedUpdateChainsExtractExactly) {
    TempDir t("update-chains");
    run_random_chains(t, false);
}

TEST(Update, TenChainsThatKeepBlocksExtractExactly) {
    TempDir t("update-chains-many-blocks");
    EXPECT_GE(run_random_chains(t, true), 70u) << "of 100 updates copied a block";
}

TEST(Update, BlockDependenciesArePreservedAndPropagateWhenDropped) {
    TempDir t("update-deps");
    const stdfs::path src = t / "folder";
    std::mt19937 g(606);
    const Bytes junk_bytes = compressible_bytes(80'000, g);
    const Bytes base_bytes = compressible_bytes(20'000, g);
    const Bytes child_bytes = compressible_bytes(30'000, g);
    write_bytes(src / "junk.txt", junk_bytes);
    write_bytes(src / "base.txt", base_bytes);
    write_bytes(src / "child.txt", child_bytes);

    // Scan source so timestamps/metadata in the hand-built archive match disk exactly.
    fs::ScanOptions so;
    so.capture_security = false;
    so.capture_ownership = false;
    so.capture_xattrs = false;
    const auto scanned = fs::scan(std::array{src}, so);
    ASSERT_TRUE(scanned) << scanned.error().message;
    std::map<std::string, archive::Metadata> metas;
    for (const auto& se : scanned->entries)
        metas[unicode::to_display_utf8(se.entry.name)] = se.entry.meta;

    const auto* zstd = Registry::instance().block_method(method_id::zstd);
    ASSERT_NE(zstd, nullptr);
    const auto zstd_params = default_params(zstd->info());

    // Build a 2-block archive:
    //   block 0: [junk.txt (80 KiB) | base.txt (20 KiB)]
    //   block 1: [child.txt (30 KiB)], zstd-encoded with dependency on base.txt's stream (stream 1).
    const stdfs::path arc = t / "deps.pkra";
    {
        archive::WriterOptions wo;
        wo.overwrite = true;
        auto wr = archive::ArchiveWriter::create(arc, wo);
        ASSERT_TRUE(wr) << wr.error().message;

        Bytes raw0 = junk_bytes;
        raw0.insert(raw0.end(), base_bytes.begin(), base_bytes.end());
        const archive::StageSpec spec{zstd, zstd_params};
        const auto enc0 = archive::encode_block(raw0, std::span(&spec, 1), BlockContext{});
        ASSERT_TRUE(enc0) << enc0.error().message;
        const auto b0 = wr->add_block(*enc0);
        ASSERT_TRUE(b0);

        BlockContext dep_ctx;
        const std::array<ByteSpan, 1> dep_spans{ByteSpan(base_bytes)};
        dep_ctx.dependencies = dep_spans;
        const auto enc1 = archive::encode_block(child_bytes, std::span(&spec, 1), dep_ctx);
        ASSERT_TRUE(enc1) << enc1.error().message;
        const auto b1 = wr->add_block(*enc1, {1u});
        ASSERT_TRUE(b1);

        auto& idx = wr->index();
        idx.chunks.push_back({*b0, 0, junk_bytes.size(), Blake3::hash(junk_bytes)});
        idx.chunks.push_back({*b0, junk_bytes.size(), base_bytes.size(), Blake3::hash(base_bytes)});
        idx.chunks.push_back({*b1, 0, child_bytes.size(), Blake3::hash(child_bytes)});

        archive::StreamDesc s_junk;
        s_junk.size = junk_bytes.size();
        s_junk.chunks = {{0, 1}};
        archive::StreamDesc s_base;
        s_base.size = base_bytes.size();
        s_base.chunks = {{1, 1}};
        archive::StreamDesc s_child;
        s_child.size = child_bytes.size();
        s_child.chunks = {{2, 1}};
        idx.streams = {s_junk, s_base, s_child};

        archive::Entry e_dir;
        e_dir.type = archive::EntryType::directory;
        e_dir.name = "folder";
        e_dir.meta = metas["folder"];
        archive::Entry e_junk;
        e_junk.type = archive::EntryType::file;
        e_junk.parent = 1;
        e_junk.name = "junk.txt";
        e_junk.size = junk_bytes.size();
        e_junk.stream = 0;
        e_junk.digest = Blake3::hash(junk_bytes);
        e_junk.meta = metas["junk.txt"];
        archive::Entry e_base;
        e_base.type = archive::EntryType::file;
        e_base.parent = 1;
        e_base.name = "base.txt";
        e_base.size = base_bytes.size();
        e_base.stream = 1;
        e_base.digest = Blake3::hash(base_bytes);
        e_base.meta = metas["base.txt"];
        archive::Entry e_child;
        e_child.type = archive::EntryType::file;
        e_child.parent = 1;
        e_child.name = "child.txt";
        e_child.size = child_bytes.size();
        e_child.stream = 2;
        e_child.digest = Blake3::hash(child_bytes);
        e_child.meta = metas["child.txt"];
        idx.entries = {e_dir, e_junk, e_base, e_child};

        ASSERT_TRUE(wr->finish());
    }

    // Step 1: Add a small new file; both block 0 and dependent block 1 must be copied with dependency
    // preserved.
    write_text(src / "added.txt", "small extra file");
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    Progress pr;
    const auto r1 = update_archive(uo, pr);
    ASSERT_TRUE(r1) << r1.error().message;
    EXPECT_EQ(r1->blocks_copied, 2u);
    EXPECT_GE(r1->blocks_encoded, 1u);
    {
        const auto rd = archive::ArchiveReader::open(arc);
        ASSERT_TRUE(rd && rd->index().blocks.size() >= 2);
        EXPECT_EQ(rd->index().blocks[1].dependencies.size(), 1u);
    }
    verify_and_extract_matches(arc, src, t / "out1");

    // Step 2: Delete base.txt (20% of block 0), keeping junk.txt and child.txt.
    // Block 1 still depends on base.txt's stream (20 KiB), so block 0 stays 0% dead and both copy!
    stdfs::remove(src / "base.txt");
    const auto r2 = update_archive(uo, pr);
    ASSERT_TRUE(r2) << r2.error().message;
    EXPECT_GE(r2->blocks_copied, 2u);
    verify_and_extract_matches(arc, src, t / "out2");

    // Step 3: Delete junk.txt (80% of block 0 > 25% dead even with base.txt's dependency).
    // Block 0 must drop -> forward-propagating drop to block 1 -> child.txt re-encoded cleanly!
    stdfs::remove(src / "junk.txt");
    const auto r3 = update_archive(uo, pr);
    ASSERT_TRUE(r3) << r3.error().message;
    verify_and_extract_matches(arc, src, t / "out3");
}

TEST(Update, MovedFileFallbackPreservesDestinationName) {
    TempDir t("update-move-fallback");
    const stdfs::path src = t / "folder";
    std::mt19937 g(707);
    const Bytes moved_bytes = compressible_bytes(10'000, g);
    write_bytes(src / "a.txt", moved_bytes);
    write_bytes(src / "junk.txt", compressible_bytes(50'000, g));

    const stdfs::path arc = t / "move_fb.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

    // Rename a.txt -> b.txt and delete junk.txt (>25% dead -> block drops -> b.txt must be encoded).
    stdfs::rename(src / "a.txt", src / "b.txt");
    stdfs::remove(src / "junk.txt");

    const auto denied_code = [] {
#if defined(_WIN32)
        return static_cast<int>(ERROR_ACCESS_DENIED);
#else
        return EACCES;
#endif
    }();
    int open_count = 0;
    {
        // Let move-detection hash b.txt on the first open, then deny the second open during encoding.
        const ScopedFaultHook hook(
            [&](fs::testing::IoOp op, const stdfs::path& p, std::uint64_t, std::size_t) {
                if (op == fs::testing::IoOp::open && p.filename() == "b.txt") {
                    if (++open_count >= 2)
                        return denied_code;
                }
                return 0;
            });
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        uo.threads = 2;
        Progress pr;
        const auto ur = update_archive(uo, pr);
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_EQ(ur->moved, 1u);
        EXPECT_FALSE(ur->issues.empty());
    }
    EXPECT_GE(open_count, 2);

    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    Progress ep;
    ASSERT_TRUE(extract_archive(eo, ep));
    EXPECT_FALSE(stdfs::exists(t / "out" / "folder" / "a.txt"));
    ASSERT_TRUE(stdfs::is_regular_file(t / "out" / "folder" / "b.txt"));
    EXPECT_EQ(read_bytes(t / "out" / "folder" / "b.txt"), moved_bytes);
}

#if defined(_WIN32)
TEST(Update, UnreadableAlternateStreamRetainsArchivedVersion) {
    TempDir t("update-ads-fallback");
    const stdfs::path src = t / "folder";
    const stdfs::path f = src / "doc.txt";
    write_text(f, "stable main file content");
    write_text(f.native() + L":keep", "original ads content v1");

    const stdfs::path arc = t / "ads_fb.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

    // Modify ADS size so update attempts to re-encode :keep from disk, then fail opening :keep.
    write_text(f.native() + L":keep", "modified ads content v2 longer");
    {
        const ScopedFaultHook hook(
            [&](fs::testing::IoOp op, const stdfs::path& p, std::uint64_t, std::size_t) {
                if (op == fs::testing::IoOp::open && p.native().ends_with(L":keep"))
                    return static_cast<int>(ERROR_ACCESS_DENIED);
                return 0;
            });
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        uo.threads = 2;
        Progress pr;
        const auto ur = update_archive(uo, pr);
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_FALSE(ur->issues.empty());
    }

    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    Progress ep;
    ASSERT_TRUE(extract_archive(eo, ep));
    const Bytes got_ads = read_bytes((t / "out" / "folder" / "doc.txt").native() + L":keep");
    EXPECT_EQ(std::string(got_ads.begin(), got_ads.end()), "original ads content v1");
}

TEST(Update, UnreadableDirectoryAlternateStreamRetainsArchivedVersion) {
    TempDir t("update-dir-ads-fallback");
    const stdfs::path src = t / "folder";
    const stdfs::path sub = src / "sub";
    write_text(sub / "a.txt", "file inside subdir");
    write_text(sub.native() + L":dnote", "original dir ads v1");

    const stdfs::path arc = t / "dir_ads_fb.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

    // Modify directory ADS so update must re-read :dnote from disk, then fail opening :dnote.
    write_text(sub.native() + L":dnote", "modified dir ads v2 longer");
    {
        const ScopedFaultHook hook(
            [&](fs::testing::IoOp op, const stdfs::path& p, std::uint64_t, std::size_t) {
                if (op == fs::testing::IoOp::open && p.native().ends_with(L":dnote"))
                    return static_cast<int>(ERROR_ACCESS_DENIED);
                return 0;
            });
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        uo.threads = 2;
        Progress pr;
        const auto ur = update_archive(uo, pr);
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_FALSE(ur->issues.empty());
    }

    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    Progress ep;
    ASSERT_TRUE(extract_archive(eo, ep));
    const Bytes got_ads = read_bytes((t / "out" / "folder" / "sub").native() + L":dnote");
    EXPECT_EQ(std::string(got_ads.begin(), got_ads.end()), "original dir ads v1");
}

TEST(Update, AdsEnumerationFailurePreservesArchivedStreams) {
    struct ScopedAltFault {
        explicit ScopedAltFault(fs::testing::AltStreamFaultHook h) {
            fs::testing::set_alt_streams_fault_hook(std::move(h));
        }
        ~ScopedAltFault() { fs::testing::set_alt_streams_fault_hook({}); }
    };

    TempDir t("update-ads-enum-fail");
    const stdfs::path src = t / "folder";
    const stdfs::path f = src / "doc.txt";
    const stdfs::path sub = src / "sub";
    write_text(f, "main file v1");
    write_text(f.native() + L":keep", "archived file ads v1");
    write_text(sub / "child.txt", "child content");
    write_text(sub.native() + L":dkeep", "archived dir ads v1");

    const stdfs::path arc = t / "ads_enum.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

    // Modify main file content so doc.txt takes the changed/re-encode path while ADS listing fails
    // on both doc.txt (file) and sub (directory).
    write_text(f, "main file v2 modified content");
    {
        const ScopedAltFault hook([&](const stdfs::path& p) {
            if (p.filename() == L"doc.txt" || p.filename() == L"sub")
                return static_cast<int>(ERROR_ACCESS_DENIED);
            return 0;
        });
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        uo.threads = 2;
        Progress pr;
        const auto ur = update_archive(uo, pr);
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_FALSE(ur->issues.empty());
    }

    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    Progress ep;
    ASSERT_TRUE(extract_archive(eo, ep));
    const Bytes got_main = read_bytes(t / "out" / "folder" / "doc.txt");
    EXPECT_EQ(std::string(got_main.begin(), got_main.end()), "main file v2 modified content");
    const Bytes got_file_ads = read_bytes((t / "out" / "folder" / "doc.txt").native() + L":keep");
    EXPECT_EQ(std::string(got_file_ads.begin(), got_file_ads.end()), "archived file ads v1");
    const Bytes got_dir_ads = read_bytes((t / "out" / "folder" / "sub").native() + L":dkeep");
    EXPECT_EQ(std::string(got_dir_ads.begin(), got_dir_ads.end()), "archived dir ads v1");
}
#else
TEST(Update, FileLevelScanErrorPreservesArchivedEntry) {
    if (::geteuid() == 0) {
        GTEST_SKIP() << "root bypasses directory search permission restrictions";
    }
    TempDir t("update-file-scan-err");
    const stdfs::path src = t / "folder";
    const stdfs::path sub = src / "sub";
    write_text(sub / "inside.txt", "must not be deleted on lstat error");
    write_text(src / "top.txt", "top level file");

    const stdfs::path arc = t / "scan_err.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

    // Read-only without execute (0444): opendir/readdir succeeds on sub, but lstat(sub/inside.txt) fails!
    ASSERT_EQ(::chmod(sub.c_str(), 0444), 0);
    struct RestoreMode {
        stdfs::path p;
        ~RestoreMode() { (void)::chmod(p.c_str(), 0755); }
    } restore{sub};

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_EQ(ur->deleted, 0u);
    EXPECT_FALSE(ur->issues.empty());

    ASSERT_EQ(::chmod(sub.c_str(), 0755), 0);
    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    eo.metadata.attributes = false; // sub was scanned as 0444; keep extracted dir traversable
    Progress ep;
    ASSERT_TRUE(extract_archive(eo, ep));
    ASSERT_TRUE(stdfs::is_regular_file(t / "out" / "folder" / "sub" / "inside.txt"));
    const Bytes got = read_bytes(t / "out" / "folder" / "sub" / "inside.txt");
    EXPECT_EQ(std::string(got.begin(), got.end()), "must not be deleted on lstat error");
}
#endif

TEST(Update, UnreadableHardlinkPreservesArchivedEntry) {
    TempDir t("update-hardlink-fallback");
    const stdfs::path src = t / "folder";
    const stdfs::path h1 = src / "h1.txt";
    const stdfs::path h2 = src / "h2.txt";
    write_text(h1, "shared hardlinked file bytes");
    const auto hl_st = fs::create_hard_link(h2, h1);
    ASSERT_TRUE(hl_st) << hl_st.error().message;

    const stdfs::path arc = t / "hl_fb.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

    const auto denied_code = [] {
#if defined(_WIN32)
        return static_cast<int>(ERROR_ACCESS_DENIED);
#else
        return EACCES;
#endif
    }();
    {
        const ScopedFaultHook hook(
            [&](fs::testing::IoOp op, const stdfs::path& p, std::uint64_t, std::size_t) {
                if (op == fs::testing::IoOp::open && p.filename() == "h2.txt")
                    return denied_code;
                return 0;
            });
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.profile = *config::find_builtin("Quick");
        uo.threads = 2;
        Progress pr;
        const auto ur = update_archive(uo, pr);
        ASSERT_TRUE(ur) << ur.error().message;
        EXPECT_FALSE(ur->issues.empty());
    }

    ExtractOptions eo;
    eo.archive = arc;
    eo.destination = t / "out";
    eo.existing = ExistingPolicy::overwrite;
    eo.links = LinkPolicy::restore;
    Progress ep;
    ASSERT_TRUE(extract_archive(eo, ep));
    ASSERT_TRUE(stdfs::is_regular_file(t / "out" / "folder" / "h1.txt"));
    ASSERT_TRUE(stdfs::is_regular_file(t / "out" / "folder" / "h2.txt"));
    const Bytes b1 = read_bytes(t / "out" / "folder" / "h1.txt");
    const Bytes b2 = read_bytes(t / "out" / "folder" / "h2.txt");
    EXPECT_EQ(std::string(b1.begin(), b1.end()), "shared hardlinked file bytes");
    EXPECT_EQ(std::string(b2.begin(), b2.end()), "shared hardlinked file bytes");
}

TEST(Update, HardlinkChangesAppearInReportAndDryRun) {
    TempDir t("update-hardlink-report");
    const stdfs::path src = t / "folder";
    const stdfs::path a = src / "a.txt";
    write_text(a, "shared hardlinked bytes");
    const stdfs::path arc = t / "hl_report.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

    // Add a new hardlink z.txt pointing to existing unchanged a.txt.
    const stdfs::path z = src / "z.txt";
    const auto hl_st = fs::create_hard_link(z, a);
    ASSERT_TRUE(hl_st) << hl_st.error().message;

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    uo.dry_run = true;
    Progress pr;
    const auto dr = update_archive(uo, pr);
    ASSERT_TRUE(dr) << dr.error().message;
    EXPECT_EQ(dr->unchanged, 1u);
    EXPECT_EQ(dr->added, 1u);
    ASSERT_EQ(dr->changes.size(), 1u);
    EXPECT_EQ(dr->changes[0].action, UpdateAction::added);
    EXPECT_EQ(dr->changes[0].path, "folder/z.txt");

    uo.dry_run = false;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_EQ(ur->unchanged, 1u);
    EXPECT_EQ(ur->added, 1u);
    EXPECT_EQ(ur->hardlinks, 1u);
    ASSERT_EQ(ur->changes.size(), 1u);
    EXPECT_EQ(ur->changes[0].action, UpdateAction::added);
    EXPECT_EQ(ur->changes[0].path, "folder/z.txt");

    // A subsequent no-op dry-run counts both a.txt and z.txt as unchanged.
    uo.dry_run = true;
    const auto dr2 = update_archive(uo, pr);
    ASSERT_TRUE(dr2) << dr2.error().message;
    EXPECT_EQ(dr2->unchanged, 2u);
    EXPECT_EQ(dr2->added, 0u);
    EXPECT_TRUE(dr2->changes.empty());

    verify_and_extract_matches(arc, src, t / "out");
}

TEST(Update, PostWriteVerificationHonorsConfiguredReaderLimits) {
    TempDir t("update-verify-limits");
    const stdfs::path src = t / "folder";
    write_text(src / "tiny.txt", "tiny");
    const stdfs::path arc = t / "limits.pkra";
    ASSERT_TRUE(make_initial_archive(arc, {src}, "Quick"));

    // Add a 2 MiB file whose block decode memory exceeds a tight 64 KiB reader limit;
    // opening the tiny old archive succeeds, so post-write verification must reject it using o.limits.
    std::mt19937 g(808);
    write_bytes(src / "big.bin", random_bytes(2u << 20, g));
    const Bytes before = read_bytes(arc);

    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.threads = 2;
    uo.limits.max_block_memory = 64u << 10;
    Progress pr;
    const auto ur_mem = update_archive(uo, pr);
    ASSERT_FALSE(ur_mem);
    EXPECT_EQ(ur_mem.error().code, ErrorCode::verification_failed);
    EXPECT_EQ(read_bytes(arc), before);

    // Also verify chunk-reference limit rejects opening the written archive (1 ref in old, 2 in new).
    uo.limits = {};
    uo.limits.max_chunk_references = 1;
    const auto ur_ref = update_archive(uo, pr);
    ASSERT_FALSE(ur_ref);
    EXPECT_EQ(ur_ref.error().code, ErrorCode::limit_exceeded);
    EXPECT_EQ(read_bytes(arc), before);

    // With default limits, the exact same update succeeds.
    uo.limits = {};
    const auto ur_ok = update_archive(uo, pr);
    ASSERT_TRUE(ur_ok) << ur_ok.error().message;
}

TEST(Update, SmallTailBlockSharedWithLargeStreamIsPinned) {
    TempDir t("update-pin-tail");
    const stdfs::path src = t / "folder";
    std::mt19937 g(909);
    const std::size_t head_len = 1u << 20;
    const std::size_t tail_len = 16u << 10;
    const Bytes big_head = compressible_bytes(head_len, g);
    const Bytes big_tail = compressible_bytes(tail_len, g);
    Bytes big_bytes = big_head;
    big_bytes.insert(big_bytes.end(), big_tail.begin(), big_tail.end());
    const Bytes small1_bytes = compressible_bytes(4u << 10, g);
    write_bytes(src / "big.txt", big_bytes);
    write_bytes(src / "small1.txt", small1_bytes);

    fs::ScanOptions so;
    so.capture_security = false;
    so.capture_ownership = false;
    so.capture_xattrs = false;
    const auto scanned = fs::scan(std::array{src}, so);
    ASSERT_TRUE(scanned) << scanned.error().message;
    std::map<std::string, archive::Metadata> metas;
    for (const auto& se : scanned->entries)
        metas[unicode::to_display_utf8(se.entry.name)] = se.entry.meta;

    const auto* zstd = Registry::instance().block_method(method_id::zstd);
    ASSERT_NE(zstd, nullptr);
    const auto zstd_params = default_params(zstd->info());
    const archive::StageSpec spec{zstd, zstd_params};

    // Build a 2-block archive where big.txt spans full block 0 (1 MiB) plus a 16 KiB tail in
    // block 1 shared with small1.txt (4 KiB), making block 1 smaller than small_limit (128 KiB).
    const stdfs::path arc = t / "tail.pkra";
    {
        archive::WriterOptions wo;
        wo.overwrite = true;
        auto wr = archive::ArchiveWriter::create(arc, wo);
        ASSERT_TRUE(wr) << wr.error().message;

        const auto enc0 = archive::encode_block(big_head, std::span(&spec, 1), BlockContext{});
        ASSERT_TRUE(enc0) << enc0.error().message;
        const auto b0 = wr->add_block(*enc0);
        ASSERT_TRUE(b0);

        Bytes raw1 = big_tail;
        raw1.insert(raw1.end(), small1_bytes.begin(), small1_bytes.end());
        const auto enc1 = archive::encode_block(raw1, std::span(&spec, 1), BlockContext{});
        ASSERT_TRUE(enc1) << enc1.error().message;
        const auto b1 = wr->add_block(*enc1);
        ASSERT_TRUE(b1);

        auto& idx = wr->index();
        idx.chunks.push_back({*b0, 0, big_head.size(), Blake3::hash(big_head)});
        idx.chunks.push_back({*b1, 0, big_tail.size(), Blake3::hash(big_tail)});
        idx.chunks.push_back({*b1, big_tail.size(), small1_bytes.size(), Blake3::hash(small1_bytes)});

        archive::StreamDesc s_big;
        s_big.size = big_bytes.size();
        s_big.chunks = {{0, 2}};
        archive::StreamDesc s_small1;
        s_small1.size = small1_bytes.size();
        s_small1.chunks = {{2, 1}};
        idx.streams = {s_big, s_small1};

        archive::Entry e_dir;
        e_dir.type = archive::EntryType::directory;
        e_dir.name = "folder";
        e_dir.meta = metas["folder"];
        archive::Entry e_big;
        e_big.type = archive::EntryType::file;
        e_big.parent = 1;
        e_big.name = "big.txt";
        e_big.size = big_bytes.size();
        e_big.stream = 0;
        e_big.digest = Blake3::hash(big_bytes);
        e_big.meta = metas["big.txt"];
        archive::Entry e_small1;
        e_small1.type = archive::EntryType::file;
        e_small1.parent = 1;
        e_small1.name = "small1.txt";
        e_small1.size = small1_bytes.size();
        e_small1.stream = 1;
        e_small1.digest = Blake3::hash(small1_bytes);
        e_small1.meta = metas["small1.txt"];
        idx.entries = {e_dir, e_big, e_small1};
        ASSERT_TRUE(wr->finish());
    }

    // Adding a tiny file in the same text lane must NOT join block 1 and cascade into re-encoding big.txt.
    write_bytes(src / "small2.txt", compressible_bytes(4u << 10, g));
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {src};
    uo.profile = *config::find_builtin("Quick");
    uo.profile.solid.enabled = true;
    uo.profile.solid.block_mib = 1;
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_FALSE(ur->rebuilt_fresh);
    EXPECT_EQ(ur->blocks_copied, 2u);
    EXPECT_EQ(ur->blocks_joined, 0u);
    EXPECT_EQ(ur->blocks_encoded, 1u);
    verify_and_extract_matches(arc, src, t / "out");
}

TEST(Update, MaterializedArchivedHardlinkPreservesTargetAltStreams) {
    TempDir t("update-hardlink-ads-materialize");
    const stdfs::path root_a = t / "rootA";
    const Bytes file_bytes{'p', 'a', 'y', 'l', 'o', 'a', 'd', '!'};
    const Bytes ads_bytes{'a', 'd', 's', '-', 'd', 'a', 't', 'a'};
    write_bytes(root_a / "orig.txt", file_bytes);

    fs::ScanOptions so;
    so.capture_security = false;
    so.capture_ownership = false;
    so.capture_xattrs = false;
    const auto scanned = fs::scan(std::array{root_a}, so);
    ASSERT_TRUE(scanned) << scanned.error().message;
    std::map<std::string, archive::Metadata> metas;
    for (const auto& se : scanned->entries)
        metas[unicode::to_display_utf8(se.entry.name)] = se.entry.meta;

    const auto* zstd = Registry::instance().block_method(method_id::zstd);
    ASSERT_NE(zstd, nullptr);
    const archive::StageSpec spec{zstd, default_params(zstd->info())};

    // Build an archive with:
    //   0: rootA (dir)
    //   1: rootA/orig.txt (file, has alt stream "note")
    //   2: rootA/kept_link.txt (hardlink -> 1, empty alt_streams as create writes)
    //   3: rootB (dir, untouched during update of rootA)
    //   4: rootB/untouched_link.txt (hardlink -> 1, empty alt_streams)
    const stdfs::path arc = t / "hl_ads.pkra";
    {
        archive::WriterOptions wo;
        wo.overwrite = true;
        auto wr = archive::ArchiveWriter::create(arc, wo);
        ASSERT_TRUE(wr) << wr.error().message;

        Bytes raw = file_bytes;
        raw.insert(raw.end(), ads_bytes.begin(), ads_bytes.end());
        const auto enc = archive::encode_block(raw, std::span(&spec, 1), BlockContext{});
        ASSERT_TRUE(enc) << enc.error().message;
        const auto b0 = wr->add_block(*enc);
        ASSERT_TRUE(b0);

        auto& idx = wr->index();
        idx.chunks.push_back({*b0, 0, file_bytes.size(), Blake3::hash(file_bytes)});
        idx.chunks.push_back({*b0, file_bytes.size(), ads_bytes.size(), Blake3::hash(ads_bytes)});

        archive::StreamDesc s_file;
        s_file.size = file_bytes.size();
        s_file.chunks = {{0, 1}};
        archive::StreamDesc s_ads;
        s_ads.size = ads_bytes.size();
        s_ads.chunks = {{1, 1}};
        idx.streams = {s_file, s_ads};

        archive::Entry e_root_a;
        e_root_a.type = archive::EntryType::directory;
        e_root_a.name = "rootA";
        e_root_a.meta = metas["rootA"];

        archive::Entry e_orig;
        e_orig.type = archive::EntryType::file;
        e_orig.parent = 1;
        e_orig.name = "orig.txt";
        e_orig.size = file_bytes.size();
        e_orig.stream = 0;
        e_orig.digest = Blake3::hash(file_bytes);
        e_orig.meta = metas["orig.txt"];
        e_orig.meta.alt_streams.push_back({"note", ads_bytes.size(), 1u, Blake3::hash(ads_bytes)});

        archive::Entry e_kept_link;
        e_kept_link.type = archive::EntryType::hardlink;
        e_kept_link.parent = 1;
        e_kept_link.name = "kept_link.txt";
        e_kept_link.hardlink_target = 1;

        archive::Entry e_root_b;
        e_root_b.type = archive::EntryType::directory;
        e_root_b.name = "rootB";
        e_root_b.meta = metas["rootA"];

        archive::Entry e_untouched_link;
        e_untouched_link.type = archive::EntryType::hardlink;
        e_untouched_link.parent = 4;
        e_untouched_link.name = "untouched_link.txt";
        e_untouched_link.hardlink_target = 1;

        idx.entries = {e_root_a, e_orig, e_kept_link, e_root_b, e_untouched_link};
        ASSERT_TRUE(wr->finish());
    }

    // Modify rootA/orig.txt (so its old entry is no longer unchanged) and keep rootA/kept_link.txt deleted
    // with --keep-deleted while leaving rootB untouched. Both hardlinks must materialize as files with
    // the original target's "note" alternate stream intact.
    write_text(root_a / "orig.txt", "modified orig content");
    UpdateOptions uo;
    uo.archive = arc;
    uo.inputs = {root_a};
    uo.profile = *config::find_builtin("Quick");
    uo.keep_deleted = true;
    uo.threads = 2;
    Progress pr;
    const auto ur = update_archive(uo, pr);
    ASSERT_TRUE(ur) << ur.error().message;
    EXPECT_TRUE(ur->post_write_verified);

    const auto rd = archive::ArchiveReader::open(arc);
    ASSERT_TRUE(rd) << rd.error().message;
    bool saw_untouched = false;
    bool saw_kept = false;
    const Digest256 want_ads = Blake3::hash(ads_bytes);
    for (const auto& e : rd->index().entries) {
        if (e.name == "untouched_link.txt" || e.name == "kept_link.txt") {
            EXPECT_EQ(e.type, archive::EntryType::file) << e.name;
            EXPECT_EQ(e.digest, Blake3::hash(file_bytes)) << e.name;
            ASSERT_EQ(e.meta.alt_streams.size(), 1u) << e.name;
            EXPECT_EQ(e.meta.alt_streams[0].name, "note");
            EXPECT_EQ(e.meta.alt_streams[0].size, ads_bytes.size());
            EXPECT_EQ(e.meta.alt_streams[0].digest, want_ads);
            if (e.name == "untouched_link.txt")
                saw_untouched = true;
            else
                saw_kept = true;
        }
    }
    EXPECT_TRUE(saw_untouched);
    EXPECT_TRUE(saw_kept);
}

TEST(Update, OnlyTheNameOfABuiltinProfileCountsInTheWriterText) {
    EXPECT_EQ(profile_in_writer(writer_text("Maximum")), "Maximum");
    EXPECT_EQ(profile_in_writer(writer_text("Archive Preservation")), "Archive Preservation");
    EXPECT_EQ(profile_in_writer(writer_text("")), "");
    EXPECT_EQ(profile_in_writer("Packer 0.6.0"), "");
    EXPECT_EQ(profile_in_writer("Another program; profile Quick"), "Quick");
    for (const char* text : {"", "; profile ", "Packer; profile maximum", "Packer; profile Maximum ",
                             "Packer; profile Maximum; more", "Packer; profile ../Maximum", "Maximum"})
        EXPECT_EQ(profile_in_writer(text), "") << text;
}

TEST(Update, TheArchivesProfileIsUsedAndKept) {
    for (const std::string_view password : {std::string_view{}, std::string_view{"pw"}}) {
        TempDir t("update-profile");
        const stdfs::path src = t / "folder";
        std::mt19937 g(909);
        write_bytes(src / "a.txt", compressible_bytes(64'000, g));
        write_bytes(src / "b.txt", compressible_bytes(64'000, g));
        const stdfs::path arc = t / "backup.pkra";
        ASSERT_TRUE(make_initial_archive(arc, {src}, "Maximum", password));
        const auto written = [&] {
            const auto rd =
                archive::ArchiveReader::open(arc, {}, [&] { return archive::SecretBytes::copy(password); });
            return rd ? rd->index().writer : rd.error().message;
        };
        EXPECT_EQ(written(), writer_text("Maximum"));

        std::vector<std::string> asked;
        UpdateOptions uo;
        uo.archive = arc;
        uo.inputs = {src};
        uo.threads = 2;
        uo.password = [&] { return archive::SecretBytes::copy(password); };
        uo.archive_profile = [&](const std::string& name) -> Result<config::Profile> {
            asked.push_back(name);
            return *config::find_builtin(name);
        };
        Progress pr;
        write_bytes(src / "c.txt", compressible_bytes(30'000, g));
        const auto kept = update_archive(uo, pr);
        ASSERT_TRUE(kept) << kept.error().message;
        EXPECT_EQ(kept->profile, "Maximum");
        EXPECT_TRUE(kept->profile_from_archive);
        EXPECT_EQ(written(), writer_text("Maximum"));

        // One update with changed settings, and the archive has no profile any more; the next one says so.
        uo.archive_profile = [&](const std::string& name) -> Result<config::Profile> {
            asked.push_back(name);
            config::Profile p = *config::find_builtin(name);
            p.solid.block_mib = 1;
            return p;
        };
        write_bytes(src / "d.txt", compressible_bytes(30'000, g));
        const auto changed = update_archive(uo, pr);
        ASSERT_TRUE(changed) << changed.error().message;
        EXPECT_TRUE(changed->profile_from_archive);
        EXPECT_EQ(written(), writer_text(""));

        uo.archive_profile = [&](const std::string& name) -> Result<config::Profile> {
            asked.push_back(name);
            return *config::find_builtin(name);
        };
        write_bytes(src / "e.txt", compressible_bytes(30'000, g));
        const auto none = update_archive(uo, pr);
        ASSERT_TRUE(none) << none.error().message;
        EXPECT_EQ(none->profile, "Balanced");
        EXPECT_FALSE(none->profile_from_archive);
        EXPECT_TRUE(std::any_of(none->notes.begin(), none->notes.end(),
                                [](const auto& n) { return n.contains("names no built-in profile"); }));
        EXPECT_EQ(written(), writer_text(""));
        EXPECT_EQ(asked, (std::vector<std::string>{"Maximum", "Maximum", "Balanced"}));

        // A profile that the caller chooses is remembered.
        uo.archive_profile = {};
        uo.profile = *config::find_builtin("Quick");
        write_bytes(src / "f.txt", compressible_bytes(30'000, g));
        const auto chosen = update_archive(uo, pr);
        ASSERT_TRUE(chosen) << chosen.error().message;
        EXPECT_EQ(chosen->profile, "Quick");
        EXPECT_EQ(written(), writer_text("Quick"));
        verify_and_extract_matches(arc, src, t / "out", password);
    }
}

TEST(Update, TheProfileOptionOverridesTheArchivesProfile) {
    TempDir t("update-profile-option");
    const stdfs::path src = t / "folder";
    std::mt19937 g(910);
    write_bytes(src / "a.txt", compressible_bytes(64'000, g));
    const stdfs::path arc = t / "backup.pkra";
    const auto run = [&](const std::string& command, const std::vector<std::string>& options,
                         int expected = cli::exit_success) {
        std::vector<std::string> args{"packer",    command, arc.string(),   src.string(),        "--quiet",
                                      "--threads", "2",     "--config-dir", (t / "cfg").string()};
        args.insert(args.end(), options.begin(), options.end());
        EXPECT_EQ(cli::run(args), expected) << command;
        const auto rd = archive::ArchiveReader::open(arc);
        return rd ? profile_in_writer(rd->index().writer) : rd.error().message;
    };
    EXPECT_EQ(run("create", {"--profile", "Fast Extraction"}), "Fast Extraction");
    write_bytes(src / "b.txt", compressible_bytes(30'000, g));
    EXPECT_EQ(run("update", {}), "Fast Extraction");
    // This limit fits the 4 MiB blocks of Fast Extraction, and not the larger ones of Balanced and Maximum.
    write_bytes(src / "limit.txt", compressible_bytes(30'000, g));
    EXPECT_EQ(run("update", {"--dry-run", "--set", "resources.max_decode_memory_mib=16"}), "Fast Extraction");
    write_bytes(src / "c.txt", compressible_bytes(30'000, g));
    EXPECT_EQ(run("update", {"--profile", "Maximum"}), "Maximum");
    EXPECT_EQ(run("update", {"--set", "resources.max_decode_memory_mib=16"}, cli::exit_usage), "Maximum");
    write_bytes(src / "d.txt", compressible_bytes(30'000, g));
    EXPECT_EQ(run("update", {}), "Maximum");
}
