// Names and patterns that choose entries of an archive, and the shares of its bytes that `list` shows.
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "engine/content_map.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/selection.hpp"
#include "engine/verify.hpp"
#include "filesystem/scan.hpp"
#include "test_support.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace packer;
using namespace packer::engine;
using packer::testsupport::TempDir;
namespace stdfs = std::filesystem;

namespace {

// An index of the files and folders with these paths; the folders come before what is in them.
archive::Index tree(const std::vector<std::string>& paths) {
    archive::Index x;
    std::map<std::string, std::uint64_t> folders;
    const auto add = [&](const std::string& path, archive::EntryType type) {
        const auto slash = path.rfind('/');
        archive::Entry e;
        e.type = type;
        e.name = path.substr(slash == std::string::npos ? 0 : slash + 1);
        e.parent = slash == std::string::npos ? 0 : folders.at(path.substr(0, slash));
        x.entries.push_back(std::move(e));
        return x.entries.size();
    };
    for (const auto& path : paths) {
        for (std::size_t at = path.find('/'); at != std::string::npos; at = path.find('/', at + 1))
            if (const std::string folder = path.substr(0, at); !folders.contains(folder))
                folders[folder] = add(folder, archive::EntryType::directory);
        if (!path.ends_with('/'))
            add(path, archive::EntryType::file);
    }
    return x;
}

using Paths = std::set<std::string>;

Paths chosen(const archive::Index& x, const Selection& s) {
    const auto r = choose_entries(x, s);
    EXPECT_TRUE(r) << r.error().message;
    Paths out;
    for (std::size_t i = 0; r && i < r->size(); ++i)
        if ((*r)[i])
            out.insert(entry_display_path(x, i));
    return out;
}

} // namespace

TEST(Selection, NamesPatternsAndFolders) {
    const auto x = tree({"readme.txt", "docs/guide.txt", "docs/old/notes.TXT", "docs/old/plan.md",
                         "src/docs/inner.c", "src/test/a.c", "src/lib/test/deep/b.c", "caf\xc3\xa9.txt"});
    const auto pick = [&](std::vector<std::string> names) {
        return chosen(x, {std::move(names), {}, false});
    };
    // Names: exact, from the top, with everything below.
    EXPECT_EQ(pick({"docs/old"}), (Paths{"docs/old", "docs/old/notes.TXT", "docs/old/plan.md"}));
    EXPECT_EQ(pick({"docs/guide.txt", "readme.txt"}), (Paths{"docs/guide.txt", "readme.txt"}));
    EXPECT_EQ(pick({"docs\\guide.txt"}), (Paths{"docs/guide.txt"}));
    EXPECT_EQ(choose_entries(x, {{"guide.txt"}, {}, false}).error().code, ErrorCode::not_found);
    EXPECT_EQ(choose_entries(x, {{"README.txt"}, {}, false}).error().code, ErrorCode::not_found);
    // Without a slash: the name, in any folder, whatever the case.
    EXPECT_EQ(pick({"*.txt"}),
              (Paths{"readme.txt", "docs/guide.txt", "docs/old/notes.TXT", "caf\xc3\xa9.txt"}));
    EXPECT_EQ(pick({"?lan.md"}), (Paths{"docs/old/plan.md"}));
    EXPECT_EQ(pick({"caf?.txt"}), (Paths{"caf\xc3\xa9.txt"})) << "one character, two bytes";
    // A folder that a pattern means comes with what is in it.
    EXPECT_EQ(pick({"ol?"}), pick({"docs/old"}));
    // With a slash: the path from the top.
    EXPECT_EQ(pick({"docs/*.txt"}), (Paths{"docs/guide.txt"}));
    EXPECT_EQ(pick({"docs/**"}),
              (Paths{"docs/guide.txt", "docs/old", "docs/old/notes.TXT", "docs/old/plan.md"}));
    EXPECT_EQ(pick({"docs/**/*.txt"}), (Paths{"docs/guide.txt", "docs/old/notes.TXT"}));
    EXPECT_EQ(pick({"**/test/*.c"}), (Paths{"src/test/a.c"}));
    EXPECT_EQ(pick({"**/test/**/*.c"}), (Paths{"src/test/a.c", "src/lib/test/deep/b.c"}));
    EXPECT_EQ(pick({"**/docs"}), (Paths{"docs", "docs/guide.txt", "docs/old", "docs/old/notes.TXT",
                                        "docs/old/plan.md", "src/docs", "src/docs/inner.c"}));
    EXPECT_EQ(pick({"*/docs"}), (Paths{"src/docs", "src/docs/inner.c"}));
    EXPECT_EQ(pick({"/*.txt"}), (Paths{"readme.txt", "caf\xc3\xa9.txt"}));
    EXPECT_EQ(pick({"*"}).size(), x.entries.size());
    EXPECT_EQ(pick({"/"}).size(), x.entries.size());
    // Every name and pattern has to mean something.
    const auto missing = choose_entries(x, {{"*.txt", "*.pdf"}, {}, false});
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, ErrorCode::not_found);
    EXPECT_NE(missing.error().message.find("'*.pdf'"), std::string::npos) << missing.error().message;
}

TEST(Selection, ExcludedNamesAreAppliedLast) {
    const auto x = tree({"a.txt", "build/a.txt", "lib/build/b.txt", "lib/c.txt", "lib/c.o"});
    EXPECT_EQ(chosen(x, {{}, {"build"}, false}), (Paths{"a.txt", "lib", "lib/c.txt", "lib/c.o"}));
    EXPECT_EQ(chosen(x, {{"*.txt"}, {"/build", "C.*"}, false}), (Paths{"a.txt", "lib/build/b.txt"}));
    EXPECT_EQ(chosen(x, {{"lib"}, {"lib/build/**"}, false}),
              (Paths{"lib", "lib/build", "lib/c.txt", "lib/c.o"}));
    EXPECT_EQ(chosen(x, {{}, {"*"}, false}), Paths{});
    EXPECT_EQ(chosen(x, {{}, {"no such name"}, false}).size(), x.entries.size());
}

TEST(Selection, LiteralNamesHoldNoPatterns) {
    const auto x = tree({"a*c", "abc", "what?/x", "whats/x"});
    EXPECT_EQ(chosen(x, {{"a*c"}, {}, false}), (Paths{"a*c", "abc"}));
    EXPECT_EQ(chosen(x, {{"a*c"}, {}, true}), (Paths{"a*c"}));
    EXPECT_EQ(chosen(x, {{"what?"}, {}, true}), (Paths{"what?", "what?/x"}));
    EXPECT_EQ(chosen(x, {{"a*c", "abc"}, {"a?c"}, true}), Paths{})
        << "what is left out is a pattern all the same";
    EXPECT_FALSE(choose_entries(x, {{"*"}, {}, true}));
}

TEST(Selection, GlobsReadAStarInANameAsAnyOtherCharacter) {
    EXPECT_TRUE(fs::glob_match("a*c", "a*xc"));
    EXPECT_TRUE(fs::glob_match("*b", "*ab"));
    EXPECT_FALSE(fs::glob_match("a?c", "a\xc3\xa9\xc3\xa9"
                                       "c"));
}

TEST(Selection, ExtractionTakesPatterns) {
    TempDir t("selection-extract");
    const auto put = [](const stdfs::path& p, std::string_view text) {
        stdfs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    };
    const Paths all{"in/a.txt",     "in/b.bin",           "in/docs/c.txt",
                    "in/docs/d.md", "in/docs/more/e.txt", "in/empty/f.md"};
    for (const auto& p : all)
        put(t / stdfs::path(p), "content of " + p);
    CreateOptions co;
    co.inputs = {t / "in"};
    co.output = t / "x.pkra";
    co.profile = *config::find_builtin("Balanced");
    Progress pr;
    ASSERT_TRUE(create_archive(co, pr));

    const auto extracted = [&](std::vector<std::string> select, std::vector<std::string> exclude) {
        const stdfs::path to = t / "out";
        stdfs::remove_all(to);
        ExtractOptions o;
        o.archive = t / "x.pkra";
        o.destination = to;
        o.select = std::move(select);
        o.exclude = std::move(exclude);
        const auto r = extract_archive(o, pr);
        EXPECT_TRUE(r) << r.error().message;
        Paths out;
        for (const auto& e : stdfs::recursive_directory_iterator(to))
            if (e.is_regular_file()) {
                const auto rel = stdfs::relative(e.path(), to).generic_string();
                std::ifstream f(e.path(), std::ios::binary);
                EXPECT_EQ(std::string((std::istreambuf_iterator<char>(f)), {}), "content of " + rel);
                out.insert(rel);
            }
        return out;
    };
    EXPECT_EQ(extracted({"*.txt"}, {}), (Paths{"in/a.txt", "in/docs/c.txt", "in/docs/more/e.txt"}));
    EXPECT_FALSE(stdfs::exists(t / "out/in/empty")) << "a folder without a chosen file";
    EXPECT_EQ(extracted({"in/docs/**"}, {"more"}), (Paths{"in/docs/c.txt", "in/docs/d.md"}));
    EXPECT_EQ(extracted({}, {"*.txt", "*.md"}), (Paths{"in/b.bin"}));
    EXPECT_EQ(extracted({}, {}), all);

    // What `list` shows for each file adds up to the bytes of the blocks.
    const auto reader = archive::ArchiveReader::open(t / "x.pkra");
    ASSERT_TRUE(reader) << reader.error().message;
    const ContentMap map(reader->index());
    std::uint64_t shares = map.unattributed(), blocks = 0;
    for (std::uint64_t i = 0; i < reader->index().entries.size(); ++i)
        shares += map.attributed(i);
    for (const auto& b : reader->index().blocks)
        blocks += b.stored_size;
    EXPECT_EQ(shares, blocks);
    EXPECT_EQ(map.unattributed(), 0u);
}
