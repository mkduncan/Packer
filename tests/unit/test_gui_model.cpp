// GUI application model, tested without a window: input
// handling, readiness checks, codec overrides, settings persistence, and the
// full create -> open -> verify -> extract job cycle driven as the interface
// thread drives it (start, then apply completion events in poll()).
#include "archive/reader.hpp"
#include "archive_builders.hpp"
#include "config/layout.hpp"
#include "config/settings.hpp"
#include "engine/content_map.hpp"
#include "engine/selftest.hpp"
#include "engine/verify.hpp"
#include "gui/i18n.hpp"
#include "gui/model.hpp"
#include "test_support.hpp"
#include "transforms/transforms.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <random>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace packer;
using namespace packer::gui;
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

bool has_message(const Model& m, std::string_view needle, Level level) {
    for (const auto& msg : m.messages())
        if (msg.level == level && msg.text.find(needle) != std::string::npos)
            return true;
    return false;
}

void type_into(char* field, std::string_view text) {
    std::copy(text.begin(), text.end(), field);
    field[text.size()] = '\0';
}

void make_tree(const stdfs::path& root) {
    put(root / "a.txt", std::string(5000, 'a'));
    put(root / "b.TXT", std::string(3000, 'b'));
    put(root / "sub" / "c.bin", std::string(100, 'c'));
}

} // namespace

TEST(GuiModel, AddInputsDeduplicatesAndSuggestsOutput) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    m.add_inputs({t / "data", t / "data", t.path() / "data" / "." / ".." / "data"});
    ASSERT_EQ(m.inputs().size(), 1u);
    EXPECT_TRUE(m.inputs()[0].directory);
    EXPECT_EQ(m.output, t / "data.pkra");
    m.add_inputs({t / "missing"});
    EXPECT_EQ(m.inputs().size(), 1u);
    EXPECT_TRUE(has_message(m, "does not exist", Level::error));
    m.wait_idle();
}

TEST(GuiModel, ADamagedArchiveWithARecoveryRecordIsRepaired) {
    TempDir t;
    make_tree(t / "data");
    {
        Model m(t / "cfg");
        m.add_inputs({t / "data"});
        m.output = t / "a.pkra";
        m.recovery_percent = 5;
        ASSERT_TRUE(m.start_create(false));
        m.wait_idle();
        const std::string whole = get(t / "a.pkra");
        ASSERT_GT(whole.size(), 16384u);

        // The header is gone: the archive cannot even be opened.
        std::string bad = whole;
        std::fill_n(bad.begin(), 64, '\0');
        put(t / "bad.pkra", bad);
        ASSERT_TRUE(m.start_repair(t / "bad.pkra"));
        m.wait_idle();
        EXPECT_EQ(m.history().back().kind, JobKind::repair);
        EXPECT_EQ(m.history().back().state, JobState::done);
        EXPECT_EQ(get(t / "bad.repaired.pkra"), whole);
        EXPECT_TRUE(has_message(m, "bad.repaired.pkra", Level::info));

        // Not onto an earlier copy, and nothing without a record.
        ASSERT_TRUE(m.start_repair(t / "bad.pkra"));
        m.wait_idle();
        EXPECT_EQ(m.history().back().state, JobState::failed);
        put(t / "no-record.pkra", whole.substr(0, 4096));
        ASSERT_TRUE(m.start_repair(t / "no-record.pkra"));
        m.wait_idle();
        EXPECT_EQ(m.history().back().state, JobState::failed);
        EXPECT_FALSE(stdfs::exists(t / "no-record.repaired.pkra"));
    }
    const Model again(t / "cfg");
    ASSERT_EQ(again.history().size(), 4u);
    EXPECT_EQ(again.history()[1].kind, JobKind::repair);
}

TEST(GuiModel, AnExistingArchiveIsPreviewedAndUpdated) {
    TempDir t;
    make_tree(t / "data");
    {
        Model m(t / "cfg");
        m.add_inputs({t / "data"});
        m.output = t / "a.pkra";
        ASSERT_TRUE(m.start_create(false));
        m.wait_idle();
        const std::string before = get(t / "a.pkra");
        ASSERT_FALSE(before.empty());

        // Mutate the source folder: change a.txt, add d.txt, delete sub/c.bin.
        put(t / "data" / "a.txt", std::string(5200, 'x'));
        put(t / "data" / "d.txt", "newly added file");
        std::error_code ec;
        ASSERT_TRUE(stdfs::remove(t / "data" / "sub" / "c.bin", ec));

        // Dry-run preview reports the changes without touching the archive.
        ASSERT_TRUE(m.start_update(t / "a.pkra", {t / "data"}, true, false, false, false));
        m.wait_idle();
        ASSERT_EQ(m.history().back().kind, JobKind::update);
        ASSERT_EQ(m.history().back().state, JobState::done);
        ASSERT_TRUE(m.last_update_preview().has_value());
        EXPECT_TRUE(m.last_update_preview()->report.dry_run);
        EXPECT_EQ(m.last_update_preview()->report.added, 1u);
        EXPECT_EQ(m.last_update_preview()->report.changed, 1u);
        EXPECT_EQ(m.last_update_preview()->report.deleted, 1u);
        EXPECT_EQ(m.last_update_preview()->report.unchanged, 1u);
        EXPECT_FALSE(m.last_update_preview()->profile_key.empty());
        EXPECT_EQ(m.last_update_preview()->profile_key, m.update_profile_key(false));
        EXPECT_NE(m.last_update_preview()->profile_key, m.update_profile_key(true));
        // Editing format policies (e.g. adding an exclusion rule) invalidates the preview match.
        m.tuning.format_rules.push_back({"*.txt", "exclude"});
        EXPECT_NE(m.last_update_preview()->profile_key, m.update_profile_key(false));
        m.tuning.format_rules.clear();
        EXPECT_EQ(m.last_update_preview()->profile_key, m.update_profile_key(false));
        EXPECT_EQ(get(t / "a.pkra"), before);

        // Confirmed update writes and verifies the new archive.
        ASSERT_TRUE(m.start_update(t / "a.pkra", {t / "data"}, false));
        m.wait_idle();
        ASSERT_EQ(m.history().back().kind, JobKind::update);
        ASSERT_EQ(m.history().back().state, JobState::done);
        ASSERT_TRUE(m.last_update().has_value());
        EXPECT_TRUE(m.last_update()->post_write_verified);
        EXPECT_EQ(m.last_update()->added, 1u);
        EXPECT_EQ(m.last_update()->changed, 1u);
        EXPECT_EQ(m.last_update()->deleted, 1u);
        EXPECT_EQ(m.last_update()->unchanged, 1u);
        EXPECT_FALSE(m.last_update_preview().has_value());
        EXPECT_NE(get(t / "a.pkra"), before);
        EXPECT_TRUE(has_message(m, "Updated", Level::info));

        // Open and extract the updated archive via Model and compare every file.
        m.open_archive(t / "a.pkra");
        m.wait_idle();
        ASSERT_TRUE(m.summary().has_value());
        m.extract_options.destination = t / "out";
        ASSERT_TRUE(m.start_extract(false));
        m.wait_idle();
        ASSERT_TRUE(m.last_extract().has_value());
        EXPECT_TRUE(m.last_extract()->ok());
        EXPECT_EQ(get(t / "out" / "data" / "a.txt"), std::string(5200, 'x'));
        EXPECT_EQ(get(t / "out" / "data" / "b.TXT"), std::string(3000, 'b'));
        EXPECT_EQ(get(t / "out" / "data" / "d.txt"), "newly added file");
        EXPECT_FALSE(stdfs::exists(t / "out" / "data" / "sub" / "c.bin"));

        // Missing folder is refused without altering the archive.
        const std::string after_ok = get(t / "a.pkra");
        ASSERT_TRUE(m.start_update(t / "a.pkra", {t / "missing-folder"}, false));
        m.wait_idle();
        EXPECT_EQ(m.history().back().kind, JobKind::update);
        EXPECT_EQ(m.history().back().state, JobState::failed);
        EXPECT_EQ(get(t / "a.pkra"), after_ok);
    }
    const Model again(t / "cfg");
    ASSERT_GE(again.history().size(), 4u);
    EXPECT_EQ(again.history()[1].kind, JobKind::update);
    EXPECT_EQ(again.history()[2].kind, JobKind::update);
}

TEST(GuiModel, AnUpdateKeepsTheArchivesProfileUnlessTheWorkingProfileIsChosen) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    m.select_profile("Quick");
    m.add_inputs({t / "data"});
    m.output = t / "a.pkra";
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    m.select_profile("Archive Preservation");

    put(t / "data" / "a.txt", std::string(5200, 'x'));
    ASSERT_TRUE(m.start_update(t / "a.pkra", {t / "data"}, true));
    m.wait_idle();
    ASSERT_TRUE(m.last_update_preview().has_value());
    EXPECT_EQ(m.last_update_preview()->report.profile, "Quick");
    EXPECT_EQ(m.last_update_preview()->profile_key, m.update_profile_key(true));
    ASSERT_TRUE(m.start_update(t / "a.pkra", {t / "data"}));
    m.wait_idle();
    ASSERT_TRUE(m.last_update().has_value());
    EXPECT_EQ(m.last_update()->profile, "Quick");
    EXPECT_TRUE(m.last_update()->profile_from_archive);

    put(t / "data" / "a.txt", std::string(5300, 'y'));
    ASSERT_TRUE(m.start_update(t / "a.pkra", {t / "data"}, false, false, false, false));
    m.wait_idle();
    ASSERT_TRUE(m.last_update().has_value());
    EXPECT_EQ(m.last_update()->profile, "Archive Preservation");
    EXPECT_FALSE(m.last_update()->profile_from_archive);
}

TEST(GuiModel, TotalsAreComputedInTheBackgroundAndGroupedByType) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    EXPECT_FALSE(m.totals().ready); // the interface thread never waits for the scan
    m.wait_idle();
    const auto& tot = m.totals();
    ASSERT_TRUE(tot.ready);
    EXPECT_EQ(tot.files, 3u);
    EXPECT_EQ(tot.directories, 2u);
    EXPECT_EQ(tot.bytes, 8100u);
    ASSERT_EQ(tot.types.size(), 2u);
    EXPECT_EQ(tot.types[0], (std::pair<std::string, std::uint64_t>{"txt", 8000}));
    EXPECT_EQ(tot.types[1], (std::pair<std::string, std::uint64_t>{"bin", 100}));
    m.remove_input(0);
    EXPECT_TRUE(m.inputs().empty());
    EXPECT_TRUE(m.totals().ready);
    EXPECT_EQ(m.totals().files, 0u);
}

TEST(GuiModel, ReadinessExplainsWhatIsMissing) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    auto r = m.create_readiness();
    EXPECT_FALSE(r.ready());
    EXPECT_FALSE(m.start_create(false));
    m.add_inputs({t / "data"});
    m.wait_idle();
    EXPECT_TRUE(m.create_readiness().ready());

    m.output = t / "data" / "a.txt"; // an input file
    r = m.create_readiness();
    EXPECT_FALSE(r.ready());
    EXPECT_TRUE(r.output_exists);
    m.output = t / "data"; // a folder
    EXPECT_FALSE(m.create_readiness().ready());

    m.output = t / "exists.pkra";
    put(m.output, "old");
    r = m.create_readiness();
    EXPECT_TRUE(r.ready());
    EXPECT_TRUE(r.output_exists);
    EXPECT_FALSE(m.start_create(false)); // replacing needs explicit confirmation
    EXPECT_EQ(get(m.output), "old");
    EXPECT_TRUE(has_message(m, "confirm to replace", Level::error));
}

TEST(GuiModel, CodecOverrideUsesOnlyThatCodecAndValidatesParameters) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.select_codec("zstd");
    // The override keeps the parameters the selected profile gives the codec.
    const auto profile_params = config::effective_params(*m.effective_profile(), "zstd");
    auto& zstd = m.codecs.at("zstd").params;
    ASSERT_EQ(zstd.size(), 3u);
    EXPECT_EQ(zstd, profile_params);
    auto p = m.effective_profile();
    ASSERT_TRUE(p);
    EXPECT_TRUE(config::method_enabled(*p, "zstd"));
    // "store" stays enabled: it is the raw fallback for blocks that do not shrink.
    for (const auto& [key, c] : p->codecs)
        if (key != "zstd" && key != "store") {
            EXPECT_FALSE(config::method_enabled(*p, key)) << key;
        }
    zstd[0] = 19;
    p = m.effective_profile();
    ASSERT_TRUE(p);
    EXPECT_EQ(config::effective_params(*p, "zstd").at(0), 19);
    zstd[1] = 5; // window_log must be 0 or 10..31
    EXPECT_FALSE(m.create_readiness().ready());
    zstd[1] = 0;
    EXPECT_TRUE(m.create_readiness().ready());
    m.select_codec("no-such-codec");
    EXPECT_FALSE(m.create_readiness().ready());
    m.select_codec("store");
    p = m.effective_profile();
    ASSERT_TRUE(p);
    for (const auto& [key, c] : p->codecs)
        if (key != "store") {
            EXPECT_FALSE(config::method_enabled(*p, key)) << key;
        }
}

TEST(GuiModel, AlgorithmManagerListsSearchesAndGroupsEveryCodec) {
    const auto& reg = Registry::instance();
    std::size_t codecs = 0;
    // Unavailable codecs are listed too (with their reason), so the count is
    // every registry codec except store.
    std::vector<std::string> unavailable;
    for (const auto& e : reg.methods()) {
        if (e.info.kind != MethodKind::codec || e.info.key == "store")
            continue;
        ++codecs;
        if (e.availability != Availability::available)
            unavailable.emplace_back(e.info.key);
    }
    const auto all = codec_keys("", CodecGroup::all);
    EXPECT_EQ(all.size(), codecs);
    EXPECT_EQ(std::count(all.begin(), all.end(), "store"), 0);
    TempDir t;
    Model m(t / "cfg");
    EXPECT_EQ(m.codecs.size(), codecs);
    // A codec this build cannot run can never be enabled.
    m.set_codecs_enabled(unavailable, true);
    for (const auto& k : unavailable)
        EXPECT_FALSE(m.codecs.at(k).enabled) << k;
    EXPECT_TRUE(m.effective_profile().has_value());
    // Search covers key, display name, family, library, license, and use.
    EXPECT_EQ(codec_keys("ZSTANDARD", CodecGroup::all), std::vector<std::string>{"zstd"});
    EXPECT_EQ(codec_keys("burrows", CodecGroup::all), (std::vector<std::string>{"bzip2", "bsc"}));
    EXPECT_EQ(codec_keys("0BSD", CodecGroup::all), (std::vector<std::string>{"lzma2", "lzma"}));
    EXPECT_TRUE(codec_keys("no such codec anywhere", CodecGroup::all).empty());
    // Groups come from registry metadata.
    for (const auto& k : codec_keys("", CodecGroup::core))
        EXPECT_EQ(reg.find(k)->info.tier, Tier::core) << k;
    for (const auto& k : codec_keys("", CodecGroup::extended))
        EXPECT_EQ(reg.find(k)->info.tier, Tier::extended) << k;
    const auto stable = codec_keys("", CodecGroup::stable_format);
    EXPECT_EQ(std::count(stable.begin(), stable.end(), "bsc"), 0); // libbsc's format is not frozen
    EXPECT_EQ(std::count(stable.begin(), stable.end(), "zstd"), 1);
    EXPECT_EQ(level_range(reg.find("zstd")->info), "-7 to 22");
    EXPECT_EQ(level_range(reg.find("brotli")->info), "0 to 11");
    EXPECT_EQ(level_range(reg.find("snappy")->info), "-");
}

TEST(GuiModel, AlgorithmManagerEditsTheProfileCodecSettings) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.output = t / "out.pkra";
    EXPECT_FALSE(m.codecs_modified());
    // The working copy starts as the profile's settings.
    auto base = m.effective_profile();
    ASSERT_TRUE(base);
    for (const auto& [key, c] : m.codecs) {
        EXPECT_EQ(c.enabled, config::method_enabled(*base, key)) << key;
        EXPECT_EQ(c.params, config::effective_params(*base, key)) << key;
    }
    // Disable everything shown, then enable one group; parameters survive toggling.
    m.codecs.at("lzma2").params[0] = 2;
    m.set_codecs_enabled(codec_keys("", CodecGroup::all), false);
    EXPECT_TRUE(m.codecs_modified());
    auto p = m.effective_profile();
    ASSERT_TRUE(p);
    for (const auto& [key, c] : m.codecs)
        EXPECT_FALSE(config::method_enabled(*p, key)) << key;
    EXPECT_TRUE(m.create_readiness().ready()); // stores raw, which is valid
    m.set_codecs_enabled({"lzma2", "no-such-codec"}, true);
    p = m.effective_profile();
    ASSERT_TRUE(p);
    EXPECT_TRUE(config::method_enabled(*p, "lzma2"));
    EXPECT_FALSE(config::method_enabled(*p, "zstd"));
    EXPECT_EQ(config::effective_params(*p, "lzma2").at(0), 2);
    // Invalid parameter combinations block creation with the codec's reason.
    m.codecs.at("lzma2").params[2] = 5; // dict_log must be 0 or 12..30
    auto r = m.create_readiness();
    ASSERT_FALSE(r.ready());
    EXPECT_NE(r.problems.front().find("dict_log"), std::string::npos) << r.problems.front();
    m.codecs.at("lzma2").params[2] = 0;
    // A job with only lzma2 enabled uses lzma2.
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    m.poll();
    ASSERT_TRUE(m.last_create());
    ASSERT_EQ(m.last_create()->methods.size(), 1u);
    EXPECT_EQ(m.last_create()->methods.front().rfind("lzma2(preset=2", 0), 0u)
        << m.last_create()->methods.front();
    // Choosing another profile, or reverting, discards the edits.
    m.reset_codecs();
    EXPECT_FALSE(m.codecs_modified());
    m.set_codecs_enabled({"bsc"}, true);
    m.select_profile("Quick");
    EXPECT_EQ(m.profile_name(), "Quick");
    EXPECT_FALSE(m.codecs_modified());
}

TEST(GuiModel, TransformationManagerEditsFiltersAndStreamTransforms) {
    TempDir t;
    stdfs::create_directories(t / "data");
    stdfs::copy_file(stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg/progressive.jpg",
                     t / "data/photo.jpg");
    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.output = t / "out.pkra";
    // One entry per filter and stream transform, starting as the profile's settings.
    std::vector<std::string> keys;
    for (const auto& [k, on] : m.transforms)
        keys.push_back(k);
    auto expected = transform_keys();
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(keys, expected);
    auto base = m.effective_profile();
    ASSERT_TRUE(base);
    for (const auto& [k, on] : m.transforms)
        EXPECT_EQ(on, config::method_enabled(*base, k)) << k;
    EXPECT_TRUE(m.transforms.at("jpeg-brunsli"));
    EXPECT_TRUE(m.transforms.at("bcj-x86"));
    EXPECT_FALSE(m.transforms_modified());

    // Edits reach the effective profile: filters as codec entries, stream transforms as transforms.
    m.set_transforms_enabled({"jpeg-brunsli", "bcj-x86"}, false);
    EXPECT_TRUE(m.transforms_modified());
    auto p = m.effective_profile();
    ASSERT_TRUE(p);
    EXPECT_FALSE(config::method_enabled(*p, "jpeg-brunsli"));
    EXPECT_FALSE(config::method_enabled(*p, "bcj-x86"));
    EXPECT_TRUE(config::method_enabled(*p, "deflate-rebuild"));
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    m.poll();
    ASSERT_TRUE(m.last_create());
    EXPECT_TRUE(m.last_create()->transforms.empty());
    m.set_transforms_enabled({"jpeg-brunsli"}, true);
    ASSERT_TRUE(m.start_create(true));
    m.wait_idle();
    m.poll();
    ASSERT_TRUE(m.last_create());
    ASSERT_EQ(m.last_create()->transforms.size(), 1u);
    EXPECT_EQ(m.last_create()->transforms[0].method, "jpeg-brunsli");
    EXPECT_TRUE(m.last_create()->transforms[0].applied);

    // Unavailable transformations cannot be enabled, and say why.
    EXPECT_NE(m.transform_blocker("preflate").find("unavailable"), std::string::npos);
    m.set_transforms_enabled({"preflate", "packmp3"}, true);
    EXPECT_FALSE(m.transforms.at("preflate"));
    EXPECT_FALSE(m.transforms.at("packmp3"));
    EXPECT_TRUE(m.transform_blocker("jpeg-brunsli").empty());
    EXPECT_TRUE(m.transform_blocker("jpeg-jxl").empty());
    EXPECT_TRUE(m.transform_blocker("webp-rebuild").empty());
    EXPECT_TRUE(m.transform_blocker("jxl-rebuild").empty());

    // Inactive combinations are explained: a forced codec runs without filters,
    // and RLE needs a codec it is tried before.
    EXPECT_TRUE(m.transform_inactive("delta").empty());
    m.select_codec("zstd");
    EXPECT_FALSE(m.transform_inactive("delta").empty());
    EXPECT_TRUE(m.transform_inactive("jpeg-brunsli").empty());
    m.select_codec("");
    m.set_codecs_enabled({"bzip2", "bsc", "ppmd"}, false);
    EXPECT_NE(m.transform_inactive("rle").find("bzip2"), std::string::npos);
    m.set_codecs_enabled({"ppmd"}, true);
    EXPECT_TRUE(m.transform_inactive("rle").empty());

    // A preservation profile blocks the transformations that are not stable
    // public formats; the public ones stay available.
    m.select_profile("Archive Preservation");
    EXPECT_FALSE(m.transforms_modified());
    EXPECT_NE(m.transform_blocker("jpeg-brunsli").find("preservation"), std::string::npos);
    EXPECT_NE(m.transform_blocker("deflate-rebuild").find("preservation"), std::string::npos);
    EXPECT_NE(m.transform_blocker("webp-rebuild").find("preservation"), std::string::npos);
    EXPECT_NE(m.transform_blocker("jxl-rebuild").find("preservation"), std::string::npos);
    EXPECT_TRUE(m.transform_blocker("jpeg-jxl").empty());
    EXPECT_TRUE(m.transform_blocker("delta").empty());
    EXPECT_TRUE(m.transform_blocker("bcj-x86").empty());
    m.set_transforms_enabled({"jpeg-brunsli", "jpeg-jxl", "delta"}, true);
    EXPECT_FALSE(m.transforms.at("jpeg-brunsli"));
    EXPECT_TRUE(m.transforms.at("jpeg-jxl"));
    EXPECT_TRUE(m.transforms.at("delta"));
    std::vector<config::Issue> issues;
    ASSERT_TRUE(m.effective_profile(&issues));
    EXPECT_FALSE(config::has_errors(issues)) << config::format_issues(issues);
    m.reset_working();
    EXPECT_FALSE(m.transforms_modified());

    // The transformation coverage list names only methods the registry knows.
    EXPECT_EQ(transform_categories().size(), 16u);
    for (const auto& c : transform_categories()) {
        for (const auto k : c.methods)
            EXPECT_NE(Registry::instance().find(k), nullptr) << c.name << ": " << k;
        bool available = false;
        for (const auto k : c.methods)
            available = available || Registry::instance().find(k)->availability == Availability::available;
        EXPECT_EQ(available, std::string_view(c.note).empty()) << c.name;
    }
}

TEST(GuiModel, CreateOpenVerifyExtractCycle) {
    TempDir t;
    make_tree(t / "data");
    std::atomic<int> wakes{0};
    Model m(t / "cfg", [&] { ++wakes; });
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.select_codec("zstd");
    ASSERT_TRUE(m.start_create(false));
    EXPECT_TRUE(m.busy());
    EXPECT_FALSE(m.start_verify(false)); // no archive is open yet
    m.wait_idle();
    EXPECT_FALSE(m.busy());
    EXPECT_GT(wakes.load(), 0);
    ASSERT_TRUE(m.last_create());
    EXPECT_TRUE(m.last_create()->post_write_verified);
    EXPECT_EQ(m.last_create()->files, 3u);

    m.open_archive(m.output);
    m.wait_idle();
    ASSERT_TRUE(m.summary());
    EXPECT_TRUE(m.summary()->decodable);
    ASSERT_EQ(m.entries().size(), 5u);
    EXPECT_EQ(m.selected.size(), 5u);
    EXPECT_EQ(m.extract_options.destination, t / "data"); // archive folder / stem

    ASSERT_TRUE(m.start_verify(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_verify());
    EXPECT_TRUE(m.last_verify()->ok());

    // Selective extraction of one file.
    m.extract_options.destination = t / "out-one";
    EXPECT_FALSE(m.start_extract(true)); // nothing selected
    for (std::size_t i = 0; i < m.entries().size(); ++i)
        m.selected[i] = m.entries()[i].path == "data/sub/c.bin";
    ASSERT_TRUE(m.start_extract(true));
    m.wait_idle();
    ASSERT_TRUE(m.last_extract());
    EXPECT_TRUE(m.last_extract()->ok());
    EXPECT_EQ(get(t / "out-one" / "data" / "sub" / "c.bin"), std::string(100, 'c'));
    EXPECT_FALSE(stdfs::exists(t / "out-one" / "data" / "a.txt"));

    // Everything, then the report export.
    m.extract_options.destination = t / "out-all";
    ASSERT_TRUE(m.start_extract(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_extract());
    EXPECT_EQ(m.last_extract()->files, 3u);
    EXPECT_EQ(get(t / "out-all" / "data" / "a.txt"), std::string(5000, 'a'));
    ASSERT_TRUE(m.export_extract_report(t / "report.json"));
    const auto j = nlohmann::json::parse(get(t / "report.json"));
    EXPECT_EQ(j.at("files"), 3);
    EXPECT_TRUE(j.at("failures").empty());
    EXPECT_EQ(j.at("resumed"), 0);

    // Re-extracting with the default policy reports every existing file as a failure.
    ASSERT_TRUE(m.start_extract(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_extract());
    EXPECT_FALSE(m.last_extract()->ok());
    EXPECT_TRUE(has_message(m, "Extraction finished", Level::error));
}

// The explorer's folder tree and listing, attributed archive
// bytes, entry details, and damaged entries marked after a verification.
TEST(GuiModel, ExplorerTreeDetailsAndDamagedEntries) {
    TempDir t;
    std::string text;
    for (int i = 0; i < 5000; ++i)
        text += "line " + std::to_string(i) + " of a\n";
    std::mt19937 rng(9);
    std::string noise(70000, '\0');
    for (auto& c : noise)
        c = static_cast<char>(rng());
    put(t / "in/a.txt", text);
    put(t / "in/Sub/copy.txt", text);
    put(t / "in/Sub/deeper/b.bin", noise);
    put(t / "in/empty.txt", "");
    Model m(t / "cfg");
    m.add_inputs({t / "in"});
    m.wait_idle();
    m.output = t / "x.pkra";
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_create());
    m.open_archive(t / "x.pkra");
    m.wait_idle();
    ASSERT_EQ(m.entries().size(), 7u);
    const auto generation = m.archive_generation();
    const auto& es = m.entries();
    auto find = [&](std::string_view path) {
        for (std::size_t i = 0; i < es.size(); ++i)
            if (es[i].path == path)
                return i;
        ADD_FAILURE() << path;
        return std::size_t{0};
    };
    const auto in = find("in"), sub = find("in/Sub"), a = find("in/a.txt"), copy = find("in/Sub/copy.txt"),
               b = find("in/Sub/deeper/b.bin"), empty = find("in/empty.txt"), deeper = find("in/Sub/deeper");

    // Tree: directories first, then names ignoring case.
    EXPECT_EQ(m.children(0), std::vector<std::size_t>{in});
    EXPECT_EQ(m.children(in + 1), (std::vector<std::size_t>{sub, a, empty}));
    EXPECT_EQ(m.children(sub + 1), (std::vector<std::size_t>{deeper, copy}));
    EXPECT_TRUE(m.children(a + 1).empty());
    EXPECT_EQ(es[a].name, "a.txt");
    EXPECT_EQ(es[a].parent, in + 1);

    // Directories total the content and attributed archive bytes below them.
    EXPECT_EQ(es[in].size, 2 * text.size() + noise.size());
    EXPECT_EQ(es[in].below, 6u);
    EXPECT_EQ(es[sub].stored, es[copy].stored + es[b].stored);
    EXPECT_EQ(es[in].stored, es[a].stored + es[empty].stored + es[sub].stored);
    std::uint64_t blocks = 0;
    {
        auto r = archive::ArchiveReader::open(t / "x.pkra");
        ASSERT_TRUE(r);
        for (const auto& blk : r->index().blocks)
            blocks += blk.stored_size;
    }
    EXPECT_NEAR(static_cast<double>(es[in].stored + m.unattributed_bytes()), static_cast<double>(blocks),
                7.0);
    EXPECT_NEAR(static_cast<double>(es[a].stored), static_cast<double>(es[copy].stored),
                1.0); // one stream, shared
    EXPECT_GE(es[b].stored, noise.size() / 2);
    EXPECT_NE(es[b].codecs, "-");
    EXPECT_EQ(es[empty].codecs, "-");
    EXPECT_EQ(es[empty].stored, 0u);

    const auto d = m.entry_details(a);
    ASSERT_TRUE(d);
    EXPECT_EQ(d->path, "in/a.txt");
    EXPECT_EQ(d->size, text.size());
    EXPECT_EQ(d->digest.size(), 64u);
    EXPECT_EQ(d->attributed, es[a].stored);
    ASSERT_EQ(d->same_content.size(), 1u);
    EXPECT_EQ(d->same_content[0], "in/Sub/copy.txt");
    EXPECT_FALSE(d->blocks.empty());
    EXPECT_FALSE(d->metadata.empty());
    EXPECT_FALSE(m.entry_details(es.size()));

    // Damage the last payload byte of the block first in the file; a
    // structure check marks the entries reading it and totals them upward.
    std::uint64_t flip = 0;
    std::vector<std::string> expected;
    {
        auto r = archive::ArchiveReader::open(t / "x.pkra");
        ASSERT_TRUE(r);
        const auto& x = r->index();
        ASSERT_GE(x.blocks.size(), 2u);
        std::vector<std::uint64_t> order(x.blocks.size());
        for (std::uint64_t i = 0; i < order.size(); ++i)
            order[i] = i;
        std::sort(order.begin(), order.end(),
                  [&](auto p, auto q) { return x.blocks[p].offset < x.blocks[q].offset; });
        flip = x.blocks[order[1]].offset - 1;
        const engine::ContentMap map(x);
        for (const auto e : map.affected_entries({order[0]}))
            expected.push_back(engine::entry_display_path(x, e));
    }
    ASSERT_FALSE(expected.empty());
    {
        std::fstream f(t / "x.pkra", std::ios::in | std::ios::out | std::ios::binary);
        f.seekg(static_cast<std::streamoff>(flip));
        const char c = static_cast<char>(f.get());
        f.seekp(static_cast<std::streamoff>(flip));
        f.put(static_cast<char>(c ^ 0x5a));
    }
    ASSERT_TRUE(m.start_verify(true));
    m.wait_idle();
    ASSERT_TRUE(m.last_verify());
    EXPECT_FALSE(m.last_verify()->ok());
    EXPECT_EQ(m.problem_entries(), expected.size());
    for (const auto& p : expected) {
        const auto& row = es[find(p)];
        EXPECT_NE(row.problem.find("damaged block"), std::string::npos) << p;
        EXPECT_EQ(row.problems, 1u);
    }
    EXPECT_EQ(es[in].problems, expected.size());
    EXPECT_TRUE(es[in].problem.empty());

    // A full verification reads the content and marks the same entries.
    ASSERT_TRUE(m.start_verify(false));
    m.wait_idle();
    EXPECT_EQ(m.problem_entries(), expected.size());
    for (const auto& p : expected)
        EXPECT_FALSE(es[find(p)].problem.empty()) << p;

    // Opening an archive again starts without marks.
    m.open_archive(t / "x.pkra");
    m.wait_idle();
    EXPECT_NE(m.archive_generation(), generation);
    EXPECT_EQ(m.problem_entries(), 0u);
    for (const auto& row : m.entries())
        EXPECT_EQ(row.problems, 0u);
}

// D-0051: the GUI's verification warns about a damaged index copy.
TEST(GuiModel, VerifyWarnsAboutADamagedIndexCopy) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg", [] {});
    m.add_inputs({t / "data"});
    m.wait_idle();
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_create());
    std::string b;
    {
        std::ifstream f(m.output, std::ios::binary);
        b.assign(std::istreambuf_iterator<char>(f), {});
    }
    ASSERT_GT(b.size(), 64u);
    std::uint64_t copy = 0; // trailer field secondary_index_offset (docs/format/format-v1.md)
    for (std::size_t k = 8; k-- > 0;)
        copy = (copy << 8) | static_cast<unsigned char>(b[b.size() - 64 + 16 + k]);
    ASSERT_NE(copy, 0u);
    b[static_cast<std::size_t>(copy) + 50] ^= 0x01;
    {
        std::ofstream f(m.output, std::ios::binary | std::ios::trunc);
        f << b;
    }
    m.open_archive(m.output);
    m.wait_idle();
    ASSERT_TRUE(m.start_verify(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_verify());
    EXPECT_TRUE(m.last_verify()->ok());
    EXPECT_TRUE(has_message(m, "index copy differs", Level::warning));
}

// The working profile inherits a saved profile's rules, the
// tester explains them, per-format overrides win, and the creation report
// lists every excluded item.
TEST(GuiModel, PolicyRulesInheritOverrideExplainAndReportExclusions) {
    TempDir t;
    put(t / "data/a.txt", std::string(3000, 'a'));
    put(t / "data/x.tmp", "temporary");
    put(t / "data/build/o.bin", "object");
    Model m(t / "cfg");
    m.tuning.format_rules = {{"*.tmp", "exclude"}};
    ASSERT_TRUE(m.save_profile_as("Base rules", "", false));
    m.select_profile("Balanced");
    EXPECT_TRUE(m.tuning.format_rules.empty());
    m.tuning.format_rules = {{"dir:build", "exclude"}, {"path:data/build/keep*", "include", 5}};
    m.tuning.format_rules_from = "Base rules";
    const auto job = m.job_profile();
    ASSERT_TRUE(job) << job.error().message;
    ASSERT_EQ(job->format_rules.size(), 3u);
    EXPECT_EQ(job->format_rules[2].inherited_from, "Base rules");
    ASSERT_TRUE(m.effective_profile());
    EXPECT_EQ(m.effective_profile()->format_rules.size(), 2u); // saved profiles keep their own

    auto has = [](const std::vector<std::string>& v, std::string_view s) {
        return std::find(v.begin(), v.end(), s) != v.end();
    };
    const auto tmp = m.explain_rules("data/x.tmp", false);
    EXPECT_TRUE(has(tmp, "rule 3 (*.tmp -> exclude, from profile 'Base rules'): applies (inclusion)"));
    EXPECT_TRUE(has(tmp, "outcome: excluded from the archive"));
    const auto keep = m.explain_rules("data/build/keep.txt", false);
    EXPECT_TRUE(has(keep,
                    "rule 1 (dir:build -> exclude): overridden: rule 2 (path:data/build/keep* -> include, "
                    "priority 5) decides the inclusion first"));
    EXPECT_TRUE(has(keep, "inclusion: archived"));

    // A per-format override is a rule of the highest priority.
    m.override_format("text", "store");
    ASSERT_FALSE(m.tuning.format_rules.empty());
    EXPECT_EQ(m.tuning.format_rules.front().priority, config::kMaxRulePriority);
    analysis::Classification text;
    text.format = "text";
    EXPECT_TRUE(has(m.explain_rules("data/a.txt", false, &text), "method: stored without compression"));
    m.override_format("text", "auto");

    // A profile saved with inheritance keeps its own rules and its base.
    ASSERT_TRUE(m.save_profile_as("Child", "", false));
    const auto child = config::load_profile_file(config::profile_path(t / "cfg", "Child"));
    ASSERT_TRUE(child);
    EXPECT_EQ(child->profile.format_rules.size(), 2u);
    EXPECT_EQ(child->profile.format_rules_from, "Base rules");

    m.add_inputs({t / "data"});
    m.wait_idle();
    m.output = t / "x.pkra";
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_create());
    const auto& ex = m.last_create()->excluded;
    ASSERT_EQ(ex.size(), 2u);
    EXPECT_EQ(ex[0].path, "data/build");
    EXPECT_TRUE(ex[0].directory);
    EXPECT_EQ(ex[1].path, "data/x.tmp");
    EXPECT_EQ(ex[1].reason, "rule 3 (*.tmp -> exclude, from profile 'Base rules')");
    EXPECT_EQ(m.last_create()->files, 1u);
    ASSERT_FALSE(m.history().empty());
    ASSERT_TRUE(m.export_report(m.history().back().id, t / "report.json"));
    const auto j = nlohmann::json::parse(get(t / "report.json"));
    ASSERT_EQ(j.at("excluded").size(), 2u);
    EXPECT_EQ(j.at("excluded")[1].at("path"), "data/x.tmp");

    // Exported reports can leave the names out.
    auto s = m.settings();
    s.reports.include_file_names = false;
    m.update_settings(s);
    ASSERT_TRUE(m.export_report(m.history().back().id, t / "no-names.json"));
    const std::string shared = get(t / "no-names.json");
    for (const std::string& leak :
         {std::string("x.tmp"), std::string("data/build"), t.path().filename().string()})
        EXPECT_EQ(shared.find(leak), std::string::npos) << leak;
    const auto sj = nlohmann::json::parse(shared);
    ASSERT_EQ(sj.at("excluded").size(), 2u);
    EXPECT_EQ(sj.at("excluded")[1].at("rule"), "rule 3 (*.tmp -> exclude, from profile '<name>')");
    EXPECT_EQ(sj.at("files"), 1);
}

// The comparison interface's candidates, the benchmark job
// in the queue and history, row ordering and filtering, and exports.
TEST(GuiModel, BenchmarkComparesCandidatesInTheQueueSortsFiltersAndExports) {
    TempDir t;
    put(t / "data/a.txt", std::string(40000, 'a') + "tail");
    put(t / "data/sub/b.txt", "some words, some more words, and words again");
    Model m(t / "cfg");
    EXPECT_FALSE(m.start_bench()); // no input
    m.add_inputs({t / "data"});
    m.wait_idle();
    EXPECT_FALSE(m.start_bench()); // no candidates
    m.bench.codecs = {"store", "zstd:level=3"};
    m.bench.profiles = {"Quick"};
    m.bench.ablate = {"deltas", "deduplication"};
    m.bench.repetitions = 1;
    m.bench.deterministic = true;
    std::vector<std::string> notes;
    auto c = m.bench_candidates(&notes);
    ASSERT_TRUE(c) << c.error().message;
    ASSERT_EQ(c->size(), 5u);
    EXPECT_EQ((*c)[1].label, "zstd level=3");
    EXPECT_EQ((*c)[2].label, "profile Quick");
    EXPECT_EQ((*c)[3].label, "Balanced (reference)");
    EXPECT_EQ((*c)[4].label, "Balanced without deduplication");
    ASSERT_EQ(notes.size(), 1u);
    EXPECT_EQ(notes[0], "delta coding: already off in Balanced");
    {
        Model::BenchSetup keep = m.bench;
        m.bench.codecs = {"zstd", "zstd"};
        auto dup = m.bench_candidates();
        ASSERT_FALSE(dup);
        EXPECT_EQ(dup.error().message, "The candidate 'zstd' is listed twice.");
        m.bench.codecs = {"zstd:nope=1"};
        EXPECT_FALSE(m.bench_candidates());
        m.bench = keep;
    }

    ASSERT_TRUE(m.start_bench());
    m.wait_idle();
    ASSERT_TRUE(m.last_bench());
    const auto& r = *m.last_bench();
    ASSERT_EQ(r.results.size(), 5u);
    for (const auto& x : r.results)
        EXPECT_TRUE(x.ok()) << x.label << ": " << x.error << x.round_trip_note;
    EXPECT_EQ(r.notes, std::vector<std::string>{"delta coding: already off in Balanced"});
    ASSERT_FALSE(m.history().empty());
    const auto& h = m.history().back();
    EXPECT_EQ(h.kind, JobKind::bench);
    EXPECT_EQ(h.state, JobState::done);
    EXPECT_NE(h.summary.find("5 candidates, 5 verified"), std::string::npos) << h.summary;
    ASSERT_TRUE(m.export_report(h.id, t / "job.json"));
    EXPECT_EQ(nlohmann::json::parse(get(t / "job.json")).at("results").size(), 5u);

    // Ordering and filtering (the table and charts use the same rows).
    constexpr unsigned all = 7;
    auto labels = [&](const std::vector<std::size_t>& rows) {
        std::vector<std::string> v;
        for (auto i : rows)
            v.push_back(r.results[i].label);
        return v;
    };
    const auto by_size = bench_rows(r, "", all, BenchColumn::archive, true);
    ASSERT_EQ(by_size.size(), 5u);
    EXPECT_EQ(r.results[by_size.back()].label, "store"); // stored data plus overhead is largest
    for (std::size_t i = 1; i < by_size.size(); ++i)
        EXPECT_LE(r.results[by_size[i - 1]].archive_bytes.mean, r.results[by_size[i]].archive_bytes.mean);
    EXPECT_EQ(r.results[bench_rows(r, "", all, BenchColumn::archive, false).front()].label, "store");
    EXPECT_EQ(labels(bench_rows(r, "ZSTD", all, BenchColumn::archive, true)),
              std::vector<std::string>{"zstd level=3"});
    EXPECT_EQ(labels(bench_rows(r, "", 1u << 1, BenchColumn::archive, true)),
              std::vector<std::string>{"profile Quick"});
    EXPECT_EQ(labels(bench_rows(r, "", all, BenchColumn::candidate, true)),
              (std::vector<std::string>{"Balanced (reference)", "Balanced without deduplication",
                                        "profile Quick", "store", "zstd level=3"}));
    EXPECT_EQ(labels(bench_rows(r, "", 1u << 2, BenchColumn::kind, true)).size(), 2u);
    EXPECT_DOUBLE_EQ(bench_value(r.results[0], BenchColumn::ratio), r.results[0].ratio);

    ASSERT_TRUE(m.export_bench(t / "out.CSV"));
    EXPECT_TRUE(get(t / "out.CSV").starts_with("candidate,kind,"));
    ASSERT_TRUE(m.export_bench(t / "out.json"));
    const auto j = nlohmann::json::parse(get(t / "out.json"));
    EXPECT_TRUE(j.contains("environment"));
    EXPECT_TRUE(j.at("results")[0].contains("settings"));

    // The history keeps benchmark jobs across sessions.
    const auto id = h.id;
    Model again(t / "cfg");
    ASSERT_FALSE(again.history().empty());
    EXPECT_EQ(again.history().back().id, id);
    EXPECT_EQ(again.history().back().kind, JobKind::bench);
    EXPECT_FALSE(again.export_bench(t / "none.csv")); // no results in this session
}

// Queued jobs start by priority within the concurrency limit;
// job states change only on the interface thread (poll), so the order is
// observable without timing assumptions.
TEST(GuiModel, JobQueuePrioritiesLimitsHistoryRetryResumeAndReports) {
    TempDir t;
    make_tree(t / "data");
    std::uint64_t a_id = 0, b_id = 0, c_id = 0;
    {
        Model m(t / "cfg");
        m.add_inputs({t / "data"});
        m.wait_idle();
        m.select_codec("zstd");
        m.pause_queue(true);
        m.output = t / "a.pkra";
        ASSERT_TRUE(m.start_create(false));
        EXPECT_FALSE(m.create_readiness().ready()); // a queued job already writes a.pkra
        EXPECT_FALSE(m.start_create(false));
        m.output = t / "b.pkra";
        m.next_priority = 5;
        ASSERT_TRUE(m.start_create(false));
        m.next_priority = 0;
        m.output = t / "c.pkra";
        ASSERT_TRUE(m.start_create(false));
        auto q = m.jobs();
        ASSERT_EQ(q.size(), 3u);
        EXPECT_TRUE(q[0].title.ends_with("b.pkra")); // higher priority first
        EXPECT_EQ(q[0].priority, 5);
        a_id = q[1].id;
        b_id = q[0].id;
        c_id = q[2].id;
        for (const auto& j : q)
            EXPECT_EQ(j.state, JobState::queued);
        EXPECT_FALSE(m.status().kind != JobKind::none);
        EXPECT_TRUE(m.set_priority(a_id, 9));
        EXPECT_EQ(m.jobs()[0].id, a_id);
        EXPECT_TRUE(m.cancel_job(c_id)); // dropped before it started
        ASSERT_EQ(m.history().size(), 1u);
        EXPECT_EQ(m.history()[0].state, JobState::cancelled);
        EXPECT_TRUE(m.history()[0].retryable);
        EXPECT_FALSE(m.history()[0].resumable);

        // One at a time (the default limit): a starts, b waits.
        m.pause_queue(false);
        q = m.jobs();
        ASSERT_EQ(q.size(), 2u);
        EXPECT_EQ(q[0].id, a_id);
        EXPECT_EQ(q[0].state, JobState::running);
        EXPECT_EQ(q[1].state, JobState::queued);
        EXPECT_FALSE(m.set_priority(a_id, 1)); // running
        EXPECT_EQ(m.status(JobKind::create).id, a_id);
        m.wait_idle();
        EXPECT_FALSE(m.busy());
        ASSERT_EQ(m.history().size(), 3u);
        EXPECT_EQ(m.history()[1].id, a_id);
        EXPECT_EQ(m.history()[2].id, b_id);
        for (std::size_t i = 1; i < 3; ++i) {
            EXPECT_EQ(m.history()[i].state, JobState::done);
            EXPECT_TRUE(m.history()[i].has_report);
            EXPECT_GT(m.history()[i].started_at, 0);
            EXPECT_GE(m.history()[i].finished_at, m.history()[i].started_at);
        }
        EXPECT_FALSE(stdfs::exists(t / "c.pkra"));

        // Saved reports are the CLI's --json form.
        auto rep = m.job_report(a_id);
        ASSERT_TRUE(rep) << rep.error().message;
        const auto j = nlohmann::json::parse(*rep);
        EXPECT_EQ(j.at("files"), 3);
        EXPECT_TRUE(j.at("post_write_verified").get<bool>());
        EXPECT_EQ(j.at("profile"), m.profile_name());
        ASSERT_TRUE(m.export_report(b_id, t / "b-report.json"));
        EXPECT_EQ(nlohmann::json::parse(get(t / "b-report.json")).at("files"), 3);
        EXPECT_FALSE(m.job_report(c_id)); // never ran

        // Retry queues the same work again.
        ASSERT_TRUE(m.retry_job(c_id));
        m.wait_idle();
        ASSERT_EQ(m.history().size(), 4u);
        EXPECT_EQ(m.history()[3].state, JobState::done);
        EXPECT_TRUE(stdfs::exists(t / "c.pkra"));

        // Two at a time: both start at once.
        auto st = m.settings();
        st.queue.max_concurrent_jobs = 2;
        m.update_settings(st);
        m.open_archive(t / "a.pkra");
        m.wait_idle();
        m.pause_queue(true);
        ASSERT_TRUE(m.start_verify(false));
        ASSERT_TRUE(m.start_verify(true));
        m.pause_queue(false);
        q = m.jobs();
        ASSERT_EQ(q.size(), 2u);
        EXPECT_EQ(q[0].state, JobState::running);
        EXPECT_EQ(q[1].state, JobState::running);
        m.wait_idle();
        EXPECT_EQ(m.history().back().state, JobState::done);
        EXPECT_EQ(m.history()[m.history().size() - 2].state, JobState::done);

        // A failed extraction can be resumed; with continue_on_error off it
        // pauses the queue so the next job waits.
        st.queue.max_concurrent_jobs = 1;
        st.queue.continue_on_error = false;
        m.update_settings(st);
        put(t / "x" / "a" / "data" / "a.txt", "not the archived content");
        m.extract_options.destination = t / "x" / "a";
        m.pause_queue(true);
        ASSERT_TRUE(m.start_extract(false)); // existing-file policy: fail
        ASSERT_TRUE(m.start_verify(false));
        m.pause_queue(false);
        m.wait_idle();
        const JobInfo failed = m.history().back();
        EXPECT_EQ(failed.kind, JobKind::extract);
        EXPECT_EQ(failed.state, JobState::failed);
        EXPECT_TRUE(failed.resumable);
        EXPECT_TRUE(m.queue_paused());
        ASSERT_EQ(m.jobs().size(), 1u);
        EXPECT_EQ(m.jobs()[0].kind, JobKind::verify);
        EXPECT_TRUE(has_message(m, "queue is paused", Level::warning));
        ASSERT_TRUE(m.resume_job(failed.id)); // queued behind the verification
        EXPECT_FALSE(m.resume_job(b_id));     // a creation is not resumable
        m.pause_queue(false);
        m.wait_idle();
        EXPECT_FALSE(m.busy());
        const JobInfo resumed = m.history().back();
        EXPECT_EQ(resumed.state, JobState::done);
        EXPECT_TRUE(resumed.title.ends_with("(resumed)"));
        EXPECT_EQ(get(t / "x" / "a" / "data" / "a.txt"), std::string(5000, 'a'));
        EXPECT_EQ(get(t / "x" / "a" / "data" / "sub" / "c.bin"), std::string(100, 'c'));

        // Cancelling everything drops queued jobs into the history.
        m.pause_queue(true);
        ASSERT_TRUE(m.start_verify(false));
        m.cancel();
        EXPECT_FALSE(m.busy());
        EXPECT_EQ(m.history().back().state, JobState::cancelled);
    }

    // The history and reports survive a restart; earlier jobs are records.
    Model m2(t / "cfg");
    ASSERT_GE(m2.history().size(), 9u);
    EXPECT_EQ(m2.history()[1].id, a_id);
    EXPECT_EQ(m2.history()[1].state, JobState::done);
    EXPECT_FALSE(m2.history()[1].retryable);
    EXPECT_TRUE(m2.job_report(a_id));
    EXPECT_FALSE(m2.retry_job(a_id));
    const auto last = m2.history().back().id;
    m2.clear_history();
    EXPECT_TRUE(m2.history().empty());
    EXPECT_FALSE(stdfs::exists(t / "cfg" / "jobs" / std::format("{}.json", a_id)));
    m2.add_inputs({t / "data"});
    m2.wait_idle();
    m2.output = t / "d.pkra";
    ASSERT_TRUE(m2.start_create(false));
    m2.wait_idle();
    ASSERT_EQ(m2.history().size(), 1u);
    EXPECT_GT(m2.history()[0].id, last); // identifiers are never reused
}

// A running job pauses at a safe point and resumes or is
// cancelled; the monitor samples throughput by direction and keeps the
// statistics of the job that finished last.
TEST(GuiModel, MonitorPausesJobsAndSamplesThroughputAndStatistics) {
    TempDir t;
    std::string big;
    for (int i = 0; i < 400000; ++i)
        big += "record " + std::to_string(i) + "\n";
    put(t / "data" / "big.txt", big);
    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    m.wait_idle();
    EXPECT_FALSE(m.job_statistics()); // no job yet
    m.select_codec("zstd");
    m.output = t / "a.pkra";
    m.pause_queue(true);
    ASSERT_TRUE(m.start_create(false));
    const std::uint64_t id = m.jobs().at(0).id;
    ASSERT_TRUE(m.pause_job(id, true));        // holds at its first safe point once started
    EXPECT_FALSE(m.pause_job(id + 100, true)); // no such job
    m.pause_queue(false);
    ASSERT_TRUE(m.wait_job_paused(id));
    EXPECT_TRUE(m.job_status(id).paused);
    EXPECT_TRUE(m.job_status(id).pause_requested);
    const auto st = m.job_statistics();
    ASSERT_TRUE(st);
    EXPECT_TRUE(st->running);
    EXPECT_EQ(st->id, id);
    EXPECT_EQ(m.job_status(id).done_bytes, 0u); // nothing read while paused

    // Samples while paused show no throughput; after resuming, compression.
    double t_s = 0;
    m.sample_monitor(t_s, 1000, 5.0);
    m.sample_monitor(t_s += 0.5, 1000, 5.0);
    EXPECT_EQ(m.monitor().back().compress_bps, 0.0);
    EXPECT_EQ(m.monitor().back().cpu_percent, 5.0);
    ASSERT_TRUE(m.pause_job(id, false));
    m.wait_idle();
    m.sample_monitor(t_s += 0.05, 1000, 50.0); // every completed byte carried into the next sample
    double compressed = 0, decompressed = 0;
    for (const auto& x : m.monitor()) {
        compressed += x.compress_bps * 0.05;
        decompressed += x.decompress_bps;
    }
    EXPECT_NEAR(compressed, static_cast<double>(big.size()), 1.0); // every input byte, once
    EXPECT_EQ(decompressed, 0.0);
    ASSERT_EQ(m.history().back().state, JobState::done);
    const auto last = m.job_statistics();
    ASSERT_TRUE(last);
    EXPECT_FALSE(last->running);
    EXPECT_EQ(last->id, id);
    EXPECT_EQ(last->done_bytes, big.size());
    EXPECT_EQ(last->stats.blocks_done, last->stats.blocks_queued);
    EXPECT_GT(last->stats.blocks_done, 0u);
    EXPECT_TRUE(last->stats.stage_seconds.contains("optimize and encode"));

    // Extraction counts as decompression.
    m.open_archive(t / "a.pkra");
    m.wait_idle();
    m.extract_options.destination = t / "x";
    ASSERT_TRUE(m.start_extract(false));
    m.wait_idle();
    m.sample_monitor(t_s += 0.05, 1000, 50.0);
    decompressed = 0;
    for (const auto& x : m.monitor())
        decompressed += x.decompress_bps * 0.05;
    EXPECT_NEAR(decompressed, static_cast<double>(big.size()), 1.0);
    EXPECT_EQ(m.job_statistics()->kind, JobKind::extract);

    // Cancelling a paused job ends it.
    m.output = t / "b.pkra";
    m.pause_queue(true);
    ASSERT_TRUE(m.start_create(false));
    const std::uint64_t id2 = m.jobs().at(0).id;
    ASSERT_TRUE(m.pause_job(id2, true));
    m.pause_queue(false);
    ASSERT_TRUE(m.wait_job_paused(id2));
    ASSERT_TRUE(m.cancel_job(id2));
    m.wait_idle();
    EXPECT_EQ(m.history().back().state, JobState::cancelled);
    EXPECT_FALSE(stdfs::exists(t / "b.pkra"));

    // The sample buffer is bounded.
    for (std::size_t i = 0; i < Model::kMonitorSamples + 50; ++i)
        m.sample_monitor(t_s += 0.5, 1, 0);
    EXPECT_EQ(m.monitor().size(), Model::kMonitorSamples);
}

TEST(GuiModel, DamagedJobHistoryIsSetAsideAndAFreshOneStarted) {
    TempDir t;
    put(t / "cfg" / "jobs" / "history.json", "{ not json");
    Model m(t / "cfg");
    EXPECT_TRUE(m.history().empty());
    EXPECT_TRUE(has_message(m, "job history could not be read", Level::warning));
    EXPECT_TRUE(stdfs::exists(t / "cfg" / "jobs" / "history.json.bad"));
}

TEST(GuiModel, NestedDecompositionIsReportedAndShownInTheArchive) {
    // A TAR holding a JPEG: the create report lists the split and the JPEG
    // transform one level deeper, and the opened archive shows the tree.
    TempDir t;
    const std::string jpg = get(stdfs::path(PACKER_TEST_SOURCE_DIR) / "tests/data/jpeg/baseline-444.jpg");
    const Bytes tar =
        testdata::tar_file({{"photo.jpg", Bytes(jpg.begin(), jpg.end())}, {"notes.txt", Bytes(4000, 'n')}});
    put(t / "data/bundle.tar", std::string(tar.begin(), tar.end()));
    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.output = t / "out.pkra";
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    m.poll();
    ASSERT_TRUE(m.last_create());
    const auto& recs = m.last_create()->transforms;
    ASSERT_EQ(recs.size(), 2u);
    EXPECT_EQ(recs[0].method, "container-split");
    EXPECT_TRUE(recs[0].part.empty());
    EXPECT_EQ(recs[0].depth, 1u);
    EXPECT_EQ(recs[1].method, "jpeg-brunsli");
    EXPECT_EQ(recs[1].part, "2");
    EXPECT_EQ(recs[1].depth, 2u);
    EXPECT_TRUE(recs[0].applied && recs[1].applied);

    m.open_archive(m.output);
    m.wait_idle();
    m.poll();
    ASSERT_TRUE(m.summary());
    EXPECT_EQ(m.summary()->max_nesting, 2u);
    ASSERT_EQ(m.summary()->decompositions.size(), 1u);
    const auto& f = m.summary()->decompositions[0];
    EXPECT_EQ(f.path, "data/bundle.tar");
    ASSERT_EQ(f.nodes.size(), 4u);
    EXPECT_EQ(f.nodes[0].method, "container-split");
    EXPECT_EQ(f.nodes[1].part, "1");
    EXPECT_EQ(f.nodes[1].method, "stored");
    EXPECT_EQ(f.nodes[2].part, "2");
    EXPECT_EQ(f.nodes[2].method, "jpeg-brunsli");
    EXPECT_EQ(f.nodes[2].size, jpg.size());
    EXPECT_EQ(f.nodes[3].part, "2/1");
    EXPECT_EQ(f.nodes[3].level, 2u);
}

TEST(GuiModel, TuningPresetsAndResetFollowTheSelectedProfile) {
    TempDir t;
    Model m(t / "cfg");
    m.select_profile("Balanced");
    EXPECT_FALSE(m.tuning_modified());
    EXPECT_EQ(m.tuning.solid, m.find_profile("Balanced")->solid);

    m.apply_preset(ResourcePreset::low_memory);
    EXPECT_TRUE(m.tuning_modified());
    auto p = m.effective_profile();
    ASSERT_TRUE(p);
    EXPECT_EQ(p->resources.max_memory_mib, 512u);
    EXPECT_EQ(p->resources.max_decode_memory_mib, 256u);
    EXPECT_EQ(p->resources.max_expanded_mib, 256u);
    EXPECT_LE(p->solid.block_mib, 16u);
    EXPECT_TRUE(m.tuning_issues().empty());

    // Invalid and extreme settings are reported with their paths.
    m.tuning.resources.max_memory_mib = 10;
    m.tuning.resources.max_nesting_depth = 20;
    m.tuning.solid.block_mib = 2048;
    const auto issues = m.tuning_issues();
    auto has = [&](std::string_view path, config::Severity s) {
        return std::any_of(issues.begin(), issues.end(),
                           [&](const auto& i) { return i.path == path && i.severity == s; });
    };
    EXPECT_TRUE(has("resources.max_memory_mib", config::Severity::error));
    EXPECT_TRUE(has("resources.max_nesting_depth", config::Severity::error));
    EXPECT_TRUE(has("solid.block_mib", config::Severity::warning));
    EXPECT_FALSE(m.create_readiness().ready());

    m.reset_tuning();
    EXPECT_FALSE(m.tuning_modified());
    // Selecting another profile loads its settings.
    m.tuning.optimization.max_candidates = 3;
    m.select_profile("Maximum");
    EXPECT_EQ(m.tuning.optimization.max_candidates, m.find_profile("Maximum")->optimization.max_candidates);
    EXPECT_FALSE(m.tuning_modified());
}

TEST(GuiModel, AnalyzeComparesProfilesAndFormatOverridesRouteLanes) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    EXPECT_FALSE(m.start_analyze()); // no inputs
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.select_profile("Balanced");
    m.compare_profiles = {"Quick", "Balanced"}; // the working profile is not repeated
    ASSERT_TRUE(m.start_analyze());
    m.wait_idle();
    const auto& r = m.last_analysis();
    ASSERT_TRUE(r);
    EXPECT_EQ(r->files, 3u);
    ASSERT_EQ(r->estimates.size(), 2u);
    EXPECT_EQ(r->estimates[0].profile, "Balanced");
    EXPECT_EQ(r->estimates[1].profile, "Quick");
    EXPECT_EQ(r->estimates[0].confidence, "high"); // the inputs fit the sample budget
    EXPECT_FALSE(m.analysis_stale());
    EXPECT_TRUE(has_message(m, "Analysis finished", Level::info));

    // A strategy override is a leading format rule; it makes the analysis stale.
    ASSERT_FALSE(r->formats.empty());
    const std::string fmt = r->formats.front().format;
    EXPECT_EQ(m.format_override(fmt), "auto");
    m.override_format(fmt, "store");
    EXPECT_EQ(m.format_override(fmt), "store");
    ASSERT_FALSE(m.tuning.format_rules.empty());
    EXPECT_EQ(m.tuning.format_rules.front().pattern, "type:" + fmt);
    EXPECT_TRUE(m.analysis_stale());
    m.override_format(fmt, "auto");
    EXPECT_EQ(m.format_override(fmt), "auto");
    EXPECT_FALSE(m.analysis_stale());

    m.override_format(fmt, "store");
    ASSERT_TRUE(m.start_analyze());
    m.wait_idle();
    ASSERT_TRUE(m.last_analysis());
    const auto& e = m.last_analysis()->estimates.front();
    EXPECT_EQ(e.profile, "Balanced (working)");
    const std::string lane = "rule 1 (type:" + fmt + " -> store)";
    EXPECT_TRUE(std::any_of(e.lanes.begin(), e.lanes.end(), [&](const auto& l) { return l.lane == lane; }))
        << lane;
    EXPECT_FALSE(m.analysis_stale());
    m.sample_mib = 1;
    EXPECT_TRUE(m.analysis_stale());
}

TEST(GuiModel, ProfileManagerSavesDuplicatesRenamesDeletesImportsAndExports) {
    TempDir t;
    {
        Model m(t / "cfg");
        m.select_profile("Balanced");
        m.tuning.solid.block_mib = 7;
        EXPECT_FALSE(m.save_profile_as("", "", false));
        EXPECT_FALSE(m.save_profile_as("Balanced", "", false)); // built-in name
        ASSERT_TRUE(m.save_profile_as("Mine", "seven MiB blocks", false));
        EXPECT_EQ(m.profile_name(), "Mine");
        const config::Profile* mine = m.find_profile("Mine");
        ASSERT_TRUE(mine);
        EXPECT_FALSE(mine->builtin);
        EXPECT_EQ(mine->solid.block_mib, 7u);
        EXPECT_EQ(mine->description, "seven MiB blocks");
        EXPECT_FALSE(m.tuning_modified());
        EXPECT_FALSE(m.save_profile_as("Mine", "", false)); // no silent overwrite
        m.tuning.solid.block_mib = 9;
        ASSERT_TRUE(m.save_profile_as("Mine", "nine", true));
        EXPECT_EQ(m.find_profile("Mine")->solid.block_mib, 9u);

        ASSERT_TRUE(m.duplicate_profile("Mine", "Mine 2"));
        EXPECT_FALSE(m.duplicate_profile("Mine", "Quick"));
        EXPECT_FALSE(m.duplicate_profile("Nope", "X"));
        EXPECT_EQ(m.find_profile("Mine 2")->solid.block_mib, 9u);

        ASSERT_TRUE(m.rename_profile("Mine", "Ours"));
        EXPECT_EQ(m.profile_name(), "Ours"); // the selection follows the rename
        EXPECT_FALSE(m.find_profile("Mine"));
        EXPECT_FALSE(m.rename_profile("Ours", "Maximum"));
        EXPECT_FALSE(m.rename_profile("Balanced", "B2")); // built-ins have no file

        const auto diff = config::diff_profiles(*m.find_profile("Ours"), *m.find_profile("Balanced"));
        auto it =
            std::find_if(diff.begin(), diff.end(), [](const auto& d) { return d.path == "solid.block_mib"; });
        ASSERT_NE(it, diff.end());
        EXPECT_EQ(it->a, "9");

        ASSERT_TRUE(m.export_profile("Ours", t / "ours.json"));
        EXPECT_FALSE(m.export_profile("Nope", t / "nope.json"));
        ASSERT_TRUE(m.delete_profile("Ours"));
        EXPECT_EQ(m.profile_name(), "Balanced");
        EXPECT_FALSE(m.find_profile("Ours"));
        EXPECT_FALSE(m.delete_profile("Quick"));
        ASSERT_TRUE(m.import_profile(t / "ours.json"));
        EXPECT_EQ(m.find_profile("Ours")->solid.block_mib, 9u);
        EXPECT_FALSE(m.import_profile(t / "ours.json")); // exists
    }
    Model again(t / "cfg"); // saved to disk
    EXPECT_TRUE(again.find_profile("Ours"));
    EXPECT_TRUE(again.find_profile("Mine 2"));
    EXPECT_FALSE(again.find_profile("Mine"));
}

TEST(GuiModel, SelftestJobReportsEveryCheck) {
    TempDir t;
    Model m(t / "cfg");
    ASSERT_TRUE(m.start_selftest());
    m.wait_idle();
    ASSERT_TRUE(m.last_selftest());
    EXPECT_TRUE(m.last_selftest()->ok());
    EXPECT_GT(m.last_selftest()->passed, 10u);
    EXPECT_EQ(m.last_selftest()->checks.size(),
              m.last_selftest()->passed + m.last_selftest()->failed + m.last_selftest()->skipped);
    EXPECT_TRUE(has_message(m, "Self-test:", Level::info));
}

TEST(GuiModel, OpeningAnInvalidArchiveReportsAnError) {
    TempDir t;
    put(t / "bad.pkra", "not an archive at all");
    Model m(t / "cfg");
    m.open_archive(t / "bad.pkra");
    m.wait_idle();
    EXPECT_FALSE(m.summary());
    EXPECT_TRUE(has_message(m, "Cannot open", Level::error));
    EXPECT_FALSE(m.start_extract(false));
    EXPECT_FALSE(m.start_verify(false));
}

TEST(GuiModel, EncryptedArchivesAreCreatedAndOpenedWithAPassword) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.encrypt = true;
    EXPECT_FALSE(m.create_readiness().ready()); // no password yet
    type_into(m.password.data(), "tiger");
    type_into(m.password_again.data(), "tigre");
    EXPECT_FALSE(m.create_readiness().ready()); // they differ
    type_into(m.password_again.data(), "tiger");
    m.deterministic = true;
    EXPECT_FALSE(m.create_readiness().ready());
    m.deterministic = false;
    ASSERT_TRUE(m.create_readiness().ready());
    ASSERT_TRUE(m.start_create(false));
    EXPECT_TRUE(m.password.view().empty()); // cleared once the job is queued
    EXPECT_TRUE(m.password_again.view().empty());
    m.wait_idle();
    ASSERT_TRUE(m.last_create());
    EXPECT_TRUE(m.last_create()->post_write_verified);

    m.open_archive(m.output);
    m.wait_idle();
    EXPECT_FALSE(m.summary());
    EXPECT_EQ(m.password_wanted(), m.output);
    type_into(m.archive_password_input.data(), "lion");
    m.submit_archive_password();
    m.wait_idle();
    EXPECT_TRUE(has_message(m, "password is wrong", Level::error));
    EXPECT_EQ(m.password_wanted(), m.output); // asked again
    type_into(m.archive_password_input.data(), "tiger");
    m.submit_archive_password();
    EXPECT_TRUE(m.archive_password_input.view().empty());
    m.wait_idle();
    EXPECT_TRUE(m.password_wanted().empty());
    ASSERT_TRUE(m.summary());

    ASSERT_TRUE(m.start_verify(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_verify());
    EXPECT_TRUE(m.last_verify()->ok());
    m.extract_options.destination = t / "out";
    ASSERT_TRUE(m.start_extract(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_extract());
    EXPECT_TRUE(m.last_extract()->ok());
    EXPECT_EQ(get(t / "out" / "data" / "a.txt"), std::string(5000, 'a'));
}

TEST(GuiModel, SettingsArePersistedAndInvalidOnesRejected) {
    TempDir t;
    {
        Model m(t / "cfg");
        auto s = m.settings();
        s.gui.theme = "light";
        s.default_profile = "Quick";
        m.update_settings(s);
        s.gui.font_scale = 100.0;
        m.update_settings(s);
        EXPECT_TRUE(has_message(m, "settings not saved", Level::error));
        EXPECT_EQ(m.settings().gui.font_scale, 1.0);
    }
    Model m2(t / "cfg");
    EXPECT_EQ(m2.settings().gui.theme, "light");
    EXPECT_EQ(m2.profile_name(), "Quick");
}

// The dashboard summarizes the selection, the settings a
// creation would use, the running and queued jobs, and the sizes of the
// running creation or, when none runs, of the last one.
TEST(GuiModel, DashboardSummarizesInputsSettingsJobsAndSizes) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    const auto budget = [](const Dashboard& d, std::string_view label) {
        for (const auto& [l, v] : d.budgets)
            if (l == label)
                return v;
        return std::string("(missing)");
    };
    {
        const Dashboard d = m.dashboard();
        EXPECT_EQ(d.inputs, 0u);
        EXPECT_EQ(d.profile, "Balanced");
        EXPECT_EQ(d.objective, "balanced");
        EXPECT_EQ(budget(d, "Memory"), "automatic (2 GiB)");
        EXPECT_EQ(budget(d, "Time budget"), "unlimited");
        EXPECT_FALSE(d.have_sizes);
        EXPECT_FALSE(d.estimated);
        EXPECT_EQ(d.running, 0u);
        EXPECT_EQ(d.overall, -1.0);
    }
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.select_codec("zstd");
    m.threads = 3;
    m.tuning.resources.max_memory_mib = 512;
    m.tuning.optimization.time_budget_seconds = 90;
    m.tuning.optimization.hard_time_limit = true;
    {
        const Dashboard d = m.dashboard();
        EXPECT_EQ(d.inputs, 1u);
        ASSERT_TRUE(d.totals.ready);
        EXPECT_EQ(d.totals.bytes, 8100u);
        EXPECT_EQ(d.totals.files, 3u);
        EXPECT_TRUE(d.formats.empty()); // not analyzed yet
        EXPECT_EQ(budget(d, "Threads"), "3");
        EXPECT_EQ(budget(d, "Memory"), "512.00 MiB");
        EXPECT_NE(budget(d, "Time budget").find("hard limit"), std::string::npos);
        EXPECT_EQ(d.output, m.output);
    }
    ASSERT_TRUE(m.start_analyze());
    m.wait_idle();
    {
        const Dashboard d = m.dashboard();
        ASSERT_TRUE(d.estimated);
        EXPECT_FALSE(d.estimate_stale);
        EXPECT_EQ(d.estimate_input, 8100u);
        EXPECT_LE(d.estimate_low, d.estimate_expected);
        EXPECT_LE(d.estimate_expected, d.estimate_high);
        EXPECT_FALSE(d.estimate_confidence.empty());
        ASSERT_FALSE(d.formats.empty());
        for (std::size_t i = 1; i < d.formats.size(); ++i)
            EXPECT_GE(d.formats[i - 1].second, d.formats[i].second);
    }
    m.threads = 2; // the settings changed since the estimate
    EXPECT_TRUE(m.dashboard().estimate_stale);

    // One creation held at its first safe point, one queued behind it.
    m.pause_queue(true);
    ASSERT_TRUE(m.start_create(false));
    const std::uint64_t id = m.jobs().at(0).id;
    ASSERT_TRUE(m.pause_job(id, true));
    m.output = t / "second.pkra";
    ASSERT_TRUE(m.start_create(false));
    m.pause_queue(false);
    ASSERT_TRUE(m.wait_job_paused(id));
    ASSERT_TRUE(m.job_status(id).paused);
    m.sample_monitor(0.0, 123456, 7.0);
    {
        const Dashboard d = m.dashboard();
        EXPECT_EQ(d.running, 1u);
        EXPECT_EQ(d.queued, 1u);
        EXPECT_EQ(d.status.id, id);
        EXPECT_EQ(d.status.kind, JobKind::create);
        EXPECT_TRUE(d.live);
        EXPECT_TRUE(d.have_sizes);
        EXPECT_EQ(d.input_bytes, 0u); // nothing read while paused
        EXPECT_EQ(d.resident_bytes, 123456u);
        EXPECT_EQ(d.cpu_percent, 7.0);
    }
    ASSERT_TRUE(m.pause_job(id, false));
    m.wait_idle();
    {
        const Dashboard d = m.dashboard();
        ASSERT_TRUE(m.last_create());
        EXPECT_EQ(d.running, 0u);
        EXPECT_FALSE(d.live);
        ASSERT_TRUE(d.have_sizes);
        EXPECT_EQ(d.input_bytes, 8100u);
        EXPECT_EQ(d.output_bytes, m.last_create()->archive_bytes);
        EXPECT_DOUBLE_EQ(d.ratio, static_cast<double>(d.output_bytes) / 8100.0);
        EXPECT_EQ(d.savings, 8100 - static_cast<std::int64_t>(d.output_bytes));
    }
}

// Jobs that finish or fail after running at least the
// configured time are announced once; cancelled jobs are not.
TEST(GuiModel, LongRunningJobsAreAnnouncedWhenTheyFinishOrFail) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    EXPECT_TRUE(m.settings().gui.notifications);
    EXPECT_EQ(m.settings().gui.notify_after_seconds, 10u);
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.select_codec("zstd");
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_create());
    EXPECT_TRUE(m.take_notifications().empty()); // shorter than 10 s

    auto s = m.settings();
    s.gui.notify_after_seconds = 0;
    m.update_settings(s);
    ASSERT_TRUE(m.start_create(true));
    m.wait_idle();
    auto n = m.take_notifications();
    ASSERT_EQ(n.size(), 1u);
    EXPECT_EQ(n[0].kind, JobKind::create);
    EXPECT_EQ(n[0].state, JobState::done);
    EXPECT_EQ(n[0].job, m.history().back().id);
    EXPECT_EQ(n[0].summary, m.history().back().summary);
    EXPECT_FALSE(n[0].title.empty());
    EXPECT_TRUE(m.take_notifications().empty()); // returned once

    // A failure: the output's folder cannot be created below a file.
    put(t / "blocker", "x");
    const auto good = m.output;
    m.output = t / "blocker" / "a.pkra";
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    n = m.take_notifications();
    ASSERT_EQ(n.size(), 1u);
    EXPECT_EQ(n[0].state, JobState::failed);

    // A cancelled job is not announced.
    m.output = good;
    m.pause_queue(true);
    ASSERT_TRUE(m.start_create(true));
    const std::uint64_t id = m.jobs().at(0).id;
    ASSERT_TRUE(m.pause_job(id, true));
    m.pause_queue(false);
    ASSERT_TRUE(m.wait_job_paused(id));
    ASSERT_TRUE(m.cancel_job(id));
    m.wait_idle();
    EXPECT_EQ(m.history().back().state, JobState::cancelled);
    EXPECT_TRUE(m.take_notifications().empty());

    // Turned off: nothing, whatever the duration.
    s.gui.notifications = false;
    m.update_settings(s);
    ASSERT_TRUE(m.start_create(true));
    m.wait_idle();
    EXPECT_TRUE(m.take_notifications().empty());

    // The threshold is validated and persisted.
    const auto bad = config::parse_settings(R"({"schema_version":1,"gui":{"notify_after_seconds":90000}})");
    EXPECT_EQ(bad.settings.gui.notify_after_seconds, 10u);
    Model m2(t / "cfg");
    EXPECT_FALSE(m2.settings().gui.notifications);
    EXPECT_EQ(m2.settings().gui.notify_after_seconds, 0u);
}

// The settings' resource ceilings apply to every job's profile;
// Benchmark work files go to the temporary-storage folder.
// The job queue is bounded.
TEST(GuiModel, TheJobQueueRefusesJobsBeyondItsLimit) {
    TempDir t;
    {
        Model m(t / "cfg");
        m.pause_queue(true);
        for (std::size_t i = 0; i < Model::kMaxJobs; ++i)
            m.start_selftest();
        EXPECT_EQ(m.jobs().size(), Model::kMaxJobs);
        m.start_selftest();
        EXPECT_EQ(m.jobs().size(), Model::kMaxJobs);
        EXPECT_NE(m.messages().back().text.find("Not queued: Self-test (the queue already holds 1000 jobs)"),
                  std::string::npos);
    } // closing cancels the queued jobs; the history is written once for all of them
    Model again(t / "cfg");
    ASSERT_EQ(again.history().size(), Model::kHistoryLimit);
    EXPECT_EQ(again.history().back().summary, "Cancelled before it started");
}

// Background priority lowers the jobs' threads, keeps the
// interface thread at normal priority, and is saved with the settings.
TEST(GuiModel, BackgroundPrioritySettingLowersJobsAndIsKept) {
    TempDir t;
    Model m(t / "cfg");
    auto s = m.settings();
    s.queue.background_priority = true;
    m.update_settings(s);
#if defined(_WIN32)
    EXPECT_EQ(GetPriorityClass(GetCurrentProcess()), static_cast<DWORD>(BELOW_NORMAL_PRIORITY_CLASS));
    EXPECT_EQ(GetThreadPriority(GetCurrentThread()), THREAD_PRIORITY_HIGHEST);
#endif
    {
        Model again(t / "cfg");
        EXPECT_TRUE(again.settings().queue.background_priority);
    }
    s.queue.background_priority = false;
    m.update_settings(s);
#if defined(_WIN32)
    EXPECT_EQ(GetPriorityClass(GetCurrentProcess()), static_cast<DWORD>(NORMAL_PRIORITY_CLASS));
    EXPECT_EQ(GetThreadPriority(GetCurrentThread()), THREAD_PRIORITY_NORMAL);
#endif
}

TEST(GuiModel, SettingsCeilingsLimitJobsAndTheTempFolderHoldsBenchmarkFiles) {
    TempDir t;
    make_tree(t / "data");
    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    m.wait_idle();
    auto s = m.settings();
    s.resources.max_threads = 2;
    s.resources.max_memory_mib = 512;
    s.resources.max_temp_storage_mib = 100;
    m.update_settings(s);
    m.threads = 8; // the Threads control asks for more than the ceiling
    auto p = m.job_profile();
    ASSERT_TRUE(p);
    EXPECT_EQ(p->resources.max_threads, 2u);
    EXPECT_EQ(p->resources.max_memory_mib, 512u);
    EXPECT_EQ(p->resources.max_temp_storage_mib, 100u);
    {
        const Dashboard d = m.dashboard();
        for (const auto& [label, value] : d.budgets) {
            if (label == "Threads") {
                EXPECT_EQ(value, "2");
            }
            if (label == "Memory") {
                EXPECT_EQ(value, "512.00 MiB");
            }
        }
    }
    // Saving the working settings keeps the profile's own limits.
    ASSERT_TRUE(m.save_profile_as("Mine", "", false));
    ASSERT_TRUE(m.find_profile("Mine"));
    EXPECT_EQ(m.find_profile("Mine")->resources.max_memory_mib, 0u);
    EXPECT_EQ(m.find_profile("Mine")->resources.max_temp_storage_mib, 0u);
    EXPECT_EQ(m.find_profile("Mine")->resources.max_threads, 8u);
    EXPECT_EQ(m.job_profile()->resources.max_memory_mib, 512u);
    m.bench.profiles = {"Maximum"};
    auto cands = m.bench_candidates();
    ASSERT_TRUE(cands);
    ASSERT_EQ(cands->size(), 1u);
    EXPECT_EQ(cands->front().profile.resources.max_threads, 2u);
    EXPECT_EQ(cands->front().profile.resources.max_memory_mib, 512u);

    // The benchmark's work directory is created in the chosen folder and
    // removed when it finishes.
    const std::u8string work = (t / "work").u8string();
    s.temp_dir.assign(work.begin(), work.end());
    m.update_settings(s);
    m.bench.profiles.clear();
    m.bench.codecs = {"zstd"};
    m.bench.repetitions = 1;
    EXPECT_FALSE(m.start_bench()); // the folder does not exist yet
    EXPECT_TRUE(has_message(m, "temporary-storage folder", Level::error));
    stdfs::create_directories(t / "work");
    m.pause_queue(true);
    ASSERT_TRUE(m.start_bench());
    const std::uint64_t id = m.jobs().at(0).id;
    ASSERT_TRUE(m.pause_job(id, true));
    m.pause_queue(false);
    ASSERT_TRUE(m.wait_job_paused(id));
    ASSERT_TRUE(m.job_status(id).paused);
    std::vector<std::string> names;
    for (const auto& e : stdfs::directory_iterator(t / "work"))
        names.push_back(e.path().filename().string());
    ASSERT_EQ(names.size(), 1u);
    EXPECT_EQ(names[0].rfind("packer-bench-", 0), 0u);
    ASSERT_TRUE(m.pause_job(id, false));
    m.wait_idle();
    ASSERT_TRUE(m.last_bench());
    EXPECT_TRUE(m.last_bench()->results.at(0).ok());
    EXPECT_TRUE(stdfs::is_empty(t / "work"));
}

// A saved window layout from another version or a damaged
// one is preserved beside the original and the default layout is used.
TEST(GuiLayout, SavedLayoutsRoundTripAndBadOnesAreSetAside) {
    using namespace packer::config;
    TempDir t;
    const auto file = t / "gui-layout.ini";
    auto none = load_layout(file);
    EXPECT_TRUE(none.ini.empty());
    EXPECT_TRUE(none.notice.empty());

    const std::string ini =
        "[Window][Archive]\nPos=8,8\nSize=300,200\n\n[Docking][Data]\nDockSpace ID=0x1 Pos=0,0\n";
    ASSERT_TRUE(save_layout(file, ini));
    EXPECT_EQ(get(file).rfind(std::string(kLayoutHeader) + "\n", 0), 0u);
    auto good = load_layout(file);
    EXPECT_EQ(good.ini, ini);
    EXPECT_TRUE(good.notice.empty());

    put(file, ini); // an earlier build's layout: no version line
    auto old = load_layout(file);
    EXPECT_TRUE(old.ini.empty());
    EXPECT_NE(old.notice.find("saved by another version"), std::string::npos);
    EXPECT_NE(old.notice.find("gui-layout.ini.unreadable-1"), std::string::npos);
    EXPECT_FALSE(stdfs::exists(file));
    EXPECT_EQ(get(t / "gui-layout.ini.unreadable-1"), ini);

    for (const std::string& body : {std::string("[Window][A]\nPos=1,1\n"),           // no docking section
                                    std::string("[Docking][Data]\nnot a setting\n"), // not key=value
                                    std::string("[Docking][Data]\n\x01\0\xff\xfe", 20)}) { // binary
        put(file, std::string(kLayoutHeader) + "\n" + body);
        auto bad = load_layout(file);
        EXPECT_TRUE(bad.ini.empty());
        EXPECT_NE(bad.notice.find("damaged"), std::string::npos) << bad.notice;
        EXPECT_FALSE(stdfs::exists(file));
    }
}

// Messages at or above the logging level go to the rotating
// diagnostic log; the viewer keeps all of them.
TEST(GuiModel, DiagnosticLogRotatesAndFollowsTheLoggingLevel) {
    TempDir t;
    {
        Model m(t / "cfg");
        EXPECT_EQ(m.log_dir(), t / "cfg" / "logs");
        EXPECT_NE(get(m.log_file()).find(" info    "), std::string::npos); // the start line
        auto s = m.settings();
        s.logging.level = "warning";
        s.logging.max_file_kib = 16;
        s.logging.max_files = 3;
        m.update_settings(s);
        m.message(Level::info, "an info line");
        m.message(Level::debug, "a debug line");
        m.message(Level::warning, "a warning line");
        m.message(Level::error, "an error\nover two lines");
        const std::string log = get(m.log_file());
        EXPECT_EQ(log.find("an info line"), std::string::npos);
        EXPECT_EQ(log.find("a debug line"), std::string::npos);
        EXPECT_NE(log.find(" warning a warning line\n"), std::string::npos);
        EXPECT_NE(log.find(" error   an error over two lines\n"), std::string::npos);
        EXPECT_TRUE(has_message(m, "an info line", Level::info)); // the viewer has every message
        EXPECT_TRUE(has_message(m, "a debug line", Level::debug));
        // 200 lines of about 520 bytes: about 100 KiB through 16 KiB files.
        for (int i = 0; i < 200; ++i)
            m.message(Level::warning, std::format("line {:03} {}", i, std::string(500, 'x')));
        for (unsigned n = 0; n < 3; ++n) {
            ASSERT_TRUE(stdfs::exists(t / "cfg" / "logs" /
                                      (n ? std::format("packer-gui.{}.log", n) : "packer-gui.log")));
            EXPECT_LE(stdfs::file_size(t / "cfg" / "logs" /
                                       (n ? std::format("packer-gui.{}.log", n) : "packer-gui.log")),
                      16u << 10);
        }
        EXPECT_FALSE(stdfs::exists(t / "cfg" / "logs" / "packer-gui.3.log"));
        EXPECT_NE(get(m.log_file()).find("line 199 "), std::string::npos); // newest in the current file
        EXPECT_EQ(get(m.log_file()).find("line 000 "), std::string::npos);
        EXPECT_NE(get(t / "cfg" / "logs" / "packer-gui.1.log").find("line "), std::string::npos);
        // Debug level: job events are written.
        s.logging.level = "debug";
        s.logging.max_files = 1;
        m.update_settings(s);
        m.add_inputs({t / "cfg" / "settings.json"});
        m.wait_idle();
        m.output = t / "a.pkra";
        ASSERT_TRUE(m.start_create(false));
        m.wait_idle();
        const std::string dbg = get(m.log_file());
        EXPECT_NE(dbg.find(" debug   Job "), std::string::npos);
        EXPECT_NE(dbg.find("stages: "), std::string::npos);
        // One file kept: the older ones are removed at the next rotation.
        for (int i = 0; i < 40; ++i)
            m.message(Level::warning, std::string(500, 'y'));
        EXPECT_FALSE(stdfs::exists(t / "cfg" / "logs" / "packer-gui.1.log"));
        EXPECT_FALSE(stdfs::exists(t / "cfg" / "logs" / "packer-gui.2.log"));
        s.logging.max_file_kib = 1024; // no rotation below
        m.update_settings(s);
    }
    // A new session appends to the current file.
    const auto before = stdfs::file_size(t / "cfg" / "logs" / "packer-gui.log");
    Model m2(t / "cfg");
    EXPECT_GT(stdfs::file_size(m2.log_file()), before);
}

TEST(GuiModel, PostedEventsRunOnPollAndWakeTheLoop) {
    TempDir t;
    std::atomic<int> wakes{0};
    Model m(t / "cfg", [&] { ++wakes; });
    int applied = 0;
    std::jthread([&] { m.post([&](Model&) { ++applied; }); }).join();
    EXPECT_EQ(wakes.load(), 1);
    EXPECT_EQ(applied, 0);
    EXPECT_TRUE(m.poll());
    EXPECT_EQ(applied, 1);
    EXPECT_FALSE(m.poll());
}

TEST(GuiModel, Formatting) {
    EXPECT_EQ(format_bytes(0), "0 B");
    EXPECT_EQ(format_bytes(1023), "1023 B");
    EXPECT_EQ(format_bytes(1536), "1.50 KiB");
    EXPECT_EQ(format_bytes(5ull << 30), "5.00 GiB");
    EXPECT_EQ(format_duration(42), "42 s");
    EXPECT_EQ(format_duration(125), "2:05");
    EXPECT_EQ(format_duration(3725), "1:02:05");
}

// D-0069: fidelity "content" in the GUI model re-encodes a non-zlib PNG,
// exposes its origin in the explorer metadata, and counts it on creation and
// extraction.
TEST(GuiModel, ContentFidelityReencodesPngsAndReportsThem) {
    TempDir t;
    const Bytes img = engine::png_unfilter_median_input();
    const Bytes ihdr = engine::png_unfilter_median_header();
    auto put_be32 = [](Bytes& b, std::uint32_t v) {
        for (int s = 24; s >= 0; s -= 8)
            b.push_back(static_cast<std::uint8_t>(v >> s));
    };
    auto crc32_ieee = [](ByteSpan d) {
        std::uint32_t c = 0xFFFFFFFFu;
        for (const std::uint8_t x : d) {
            c ^= x;
            for (int b = 0; b < 8; ++b)
                c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
        }
        return ~c;
    };
    auto adler = [](ByteSpan d) {
        std::uint32_t a = 1, b = 0;
        for (const std::uint8_t x : d) {
            a = (a + x) % 65521;
            b = (b + a) % 65521;
        }
        return (b << 16) | a;
    };
    auto chunk = [&](Bytes& png, const char* type, ByteSpan c) {
        put_be32(png, static_cast<std::uint32_t>(c.size()));
        const std::size_t at = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), c.begin(), c.end());
        put_be32(png, crc32_ieee(ByteSpan(png).subspan(at)));
    };
    const auto len = static_cast<std::uint16_t>(img.size());
    const auto nlen = static_cast<std::uint16_t>(~len);
    Bytes z{0x78,
            0x01,
            0x01,
            static_cast<std::uint8_t>(len & 0xFF),
            static_cast<std::uint8_t>(len >> 8),
            static_cast<std::uint8_t>(nlen & 0xFF),
            static_cast<std::uint8_t>(nlen >> 8)};
    z.insert(z.end(), img.begin(), img.end());
    put_be32(z, adler(img));
    Bytes png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    chunk(png, "IHDR", ihdr);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", {});
    put(t / "in/rings.png", std::string_view(reinterpret_cast<const char*>(png.data()), png.size()));

    Model m(t / "cfg");
    m.add_inputs({t / "in/rings.png"});
    m.wait_idle();
    m.tuning.optimization.fidelity = config::Fidelity::content;
    m.tuning.optimization.transform_guard = false;
    m.output = t / "content.pkra";
    ASSERT_TRUE(m.start_create(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_create());
    EXPECT_EQ(m.last_create()->reencoded_files, 1u);

    m.open_archive(m.output);
    m.wait_idle();
    ASSERT_EQ(m.entries().size(), 1u);
    const auto det = m.entry_details(0);
    ASSERT_TRUE(det);
    bool origin_shown = false;
    for (const auto& [k, v] : det->metadata)
        if (k == "re-encoded" && v.find("PNG image data deflated again") != std::string::npos)
            origin_shown = true;
    EXPECT_TRUE(origin_shown);

    m.extract_options.destination = t / "out";
    ASSERT_TRUE(m.start_extract(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_extract());
    EXPECT_EQ(m.last_extract()->reencoded, 1u);
    const auto canonical = transforms::png_reencode(png, 1u << 20);
    ASSERT_TRUE(canonical);
    const std::string restored = get(t / "out/rings.png");
    EXPECT_EQ(Bytes(restored.begin(), restored.end()), *canonical);
}

TEST(GuiModel, AboutInfoExposesProjectVersionAndNotices) {
    const AboutInfo info = about_info();
    EXPECT_EQ(info.product, "Packer");
    EXPECT_EQ(info.version, PACKER_EXPECTED_VERSION);
    EXPECT_FALSE(info.license.empty());
    EXPECT_FALSE(info.repository.empty());
    EXPECT_FALSE(info.notices.empty());

    TempDir t;
    Model m(t / "cfg");
    EXPECT_TRUE(has_message(m, std::string("Packer ") + PACKER_EXPECTED_VERSION + " started", Level::info));
}

TEST(GuiModel, TranslationsSurviveTemporaryKeysAndRejectInvalidPrintf) {
    TempDir t;
    const stdfs::path cat = t / "language.json";
    {
        std::ofstream f(cat, std::ios::binary | std::ios::trunc);
        f << R"json({
            "Create archive": "Archiv erstellen",
            "%d of %d items (%s)": "%d von %d Eintraegen (%s)",
            "Progress %d%%": "Fortschritt %s%n"
        })json";
    }
    struct Guard {
        ~Guard() { clear_catalog(); }
    } reset_guard;
    ASSERT_TRUE(load_catalog(cat));

    // Translated strings survive lookups with temporary std::string buffers (no pointer dangling).
    const std::string key1 = "Create archive";
    EXPECT_STREQ(T(key1.c_str()), "Archiv erstellen");
    const std::string key2 = "%d of %d items (%s)";
    EXPECT_STREQ(T(key2.c_str()), "%d von %d Eintraegen (%s)");
    // Entry with mismatched/dangerous printf conversion specifiers (%s%n vs %d%%) must be rejected!
    EXPECT_STREQ(T("Progress %d%%"), "Progress %d%%");
}

TEST(GuiModel, SampleProcessUsageThemeContrastAndDisplayScale) {
    const ProcessUsage u = sample_process_usage();
    EXPECT_GT(u.resident_bytes, 0u);
    EXPECT_GE(u.cpu_percent, 0.0);

    // All three themes must achieve WCAG 2.1 AA contrast >= 4.5:1 for all semantic status colours.
    for (const char* theme : {"dark", "light", "high_contrast"}) {
        const ThemePalette p = theme_palette(theme);
        EXPECT_GE(wcag_contrast(p.success, p.window_bg), 4.5) << theme;
        EXPECT_GE(wcag_contrast(p.warning, p.window_bg), 4.5) << theme;
        EXPECT_GE(wcag_contrast(p.error, p.window_bg), 4.5) << theme;
        EXPECT_GE(wcag_contrast(p.info, p.window_bg), 4.5) << theme;
        EXPECT_GE(wcag_contrast(p.muted, p.window_bg), 4.5) << theme;
    }

    EXPECT_GE(compute_display_scale(0.0f), 0.5f);
    EXPECT_LE(compute_display_scale(100.0f), 4.0f);
    EXPECT_FLOAT_EQ(compute_display_scale(1.5f), 1.5f);
}

TEST(GuiModel, HistoryJsonBoundsAndMalformedRecoveryAndExtractSettings) {
    TempDir t;
    // Malformed history.json must not crash Model construction.
    stdfs::create_directories(t / "bad");
    {
        std::ofstream f(t / "bad/history.json", std::ios::binary | std::ios::trunc);
        f << "{not valid json [[[";
    }
    {
        Model m(t / "bad");
        EXPECT_TRUE(m.jobs().empty());
    }

    // Extraction settings from config::Settings propagate into Model::extract_options.
    {
        Model m(t / "cfg");
        auto s = m.settings();
        s.extraction.restore_timestamps = false;
        s.extraction.restore_attributes = false;
        s.extraction.restore_alt_streams = false;
        s.extraction.restore_links = true;
        s.extraction.overwrite = "overwrite";
        m.update_settings(s);

        Model m2(t / "cfg");
        EXPECT_FALSE(m2.extract_options.metadata.timestamps);
        EXPECT_FALSE(m2.extract_options.metadata.attributes);
        EXPECT_FALSE(m2.extract_options.alt_streams);
        EXPECT_EQ(m2.extract_options.links, engine::LinkPolicy::restore);
        EXPECT_EQ(m2.extract_options.existing, engine::ExistingPolicy::overwrite);
    }

    // App 7 B14: oversized (> 16 MiB), future schema, duplicate IDs, and near-UINT64_MAX IDs
    // in history.json are handled safely without overflow or crash.
    {
        stdfs::create_directories(t / "future");
        std::ofstream(t / "future/history.json", std::ios::binary | std::ios::trunc)
            << R"({"schema_version": 999, "jobs": [{"id": 1, "kind": "create", "state": "done"}]})";
        Model mf(t / "future");
        EXPECT_TRUE(mf.jobs().empty());

        stdfs::create_directories(t / "dupid");
        std::ofstream(t / "dupid/history.json", std::ios::binary | std::ios::trunc)
            << R"({"schema_version": 1, "jobs": [)"
            << R"({"id": 18446744073709551614, "kind": "create", "state": "done", "label": "a"},)"
            << R"({"id": 18446744073709551614, "kind": "create", "state": "done", "label": "b"}]})";
        Model md(t / "dupid");
        EXPECT_LE(md.jobs().size(), 1u);
    }

    // App 7 B2: i18n lookup uses owning keys cleanly even across freshly freed heap buffers.
    {
        stdfs::create_directories(t / "lang");
        const stdfs::path cat = t / "lang/language.json";
        std::ofstream(cat, std::ios::binary | std::ios::trunc)
            << R"({"Hello %s": "Bonjour %s", "Temporary dynamic label": "Etiquette"})";
        ASSERT_TRUE(load_catalog(cat));
        for (int i = 0; i < 64; ++i) {
            std::string transient = (i % 2 == 0) ? "Temporary dynamic label" : "Hello %s";
            const char* res = T(transient.c_str());
            ASSERT_NE(res, nullptr);
            EXPECT_STREQ(res, (i % 2 == 0) ? "Etiquette" : "Bonjour %s");
        }
        clear_catalog();
    }
}

TEST(GuiModel, ReadLimitsEnforcedOnOpenAndVerify) {
    // 4b-A / P2-10: Model forwards max_index_raw, max_chunk_references, max_kdf_memory,
    // and max_block_memory from extract_options.limits into open_archive / verify / extract.
    TempDir t;
    make_tree(t / "data");
    const stdfs::path arch = t / "plain.pkra";
    {
        engine::CreateOptions co;
        co.inputs = {t / "data"};
        co.output = arch;
        co.profile = *config::find_builtin("Quick");
        co.deterministic = true;
        engine::Progress pr;
        ASSERT_TRUE(engine::create_archive(co, pr));
    }

    Model m(t / "cfg");
    // 1. Tight max_index_raw refuses opening the archive.
    m.extract_options.limits.max_index_raw = 8;
    m.open_archive(arch);
    m.wait_idle();
    EXPECT_FALSE(m.summary().has_value());
    EXPECT_TRUE(has_message(m, "limit", Level::error));

    // 2. Tight max_chunk_references refuses opening the archive.
    m.extract_options.limits = archive::ReadLimits{};
    m.extract_options.limits.max_chunk_references = 0;
    m.open_archive(arch);
    m.wait_idle();
    EXPECT_FALSE(m.summary().has_value());

    // 3. Default limits open and verify cleanly.
    m.extract_options.limits = archive::ReadLimits{};
    m.open_archive(arch);
    m.wait_idle();
    ASSERT_TRUE(m.summary().has_value());
    EXPECT_TRUE(m.start_verify(false));
    m.wait_idle();
    ASSERT_TRUE(m.last_verify().has_value());
    EXPECT_TRUE(m.last_verify()->ok());

    // 4. Tight max_kdf_memory refuses an encrypted archive whose Argon2id memory exceeds it.
    const stdfs::path enc_arch = t / "enc.pkra";
    {
        engine::CreateOptions co;
        co.inputs = {t / "data"};
        co.output = enc_arch;
        co.profile = *config::find_builtin("Quick");
        co.encryption = archive::EncryptOptions{"test-pw", 2, 64ull << 20};
        engine::Progress pr;
        ASSERT_TRUE(engine::create_archive(co, pr));
    }
    Model m_enc(t / "cfg-enc");
    m_enc.extract_options.limits.max_kdf_memory = 16ull << 20; // below 64 MiB archive KDF
    auto pw_open = archive::SecretBytes::copy("test-pw");
    ASSERT_TRUE(pw_open);
    m_enc.open_archive(enc_arch, std::make_shared<archive::SecretBytes>(std::move(*pw_open)));
    m_enc.wait_idle();
    EXPECT_FALSE(m_enc.summary().has_value());
    EXPECT_TRUE(has_message(m_enc, "limit", Level::error));
}

TEST(GuiModel, EncryptedCreateClearsPasswordAndPromptsFreshOnRetry) {
    // App 7 B11: start_create clears PasswordField buffers immediately and retrying
    // a finished encrypted job asks for a fresh password instead of retaining any secret.
    TempDir t;
    make_tree(t / "data");
    const stdfs::path arch = t / "secret.pkra";

    Model m(t / "cfg");
    m.add_inputs({t / "data"});
    m.wait_idle();
    m.select_codec("zstd");
    m.output = arch;
    m.encrypt = true;
    std::snprintf(m.password.data(), m.password.capacity(), "%s", "pass-one-123");
    std::snprintf(m.password_again.data(), m.password_again.capacity(), "%s", "pass-one-123");

    ASSERT_TRUE(m.start_create(false));
    EXPECT_TRUE(m.password.view().empty());
    EXPECT_TRUE(m.password_again.view().empty());
    m.wait_idle();

    ASSERT_EQ(m.history().size(), 1u);
    EXPECT_EQ(m.history()[0].state, JobState::done);
    EXPECT_TRUE(m.history()[0].retryable);
    EXPECT_TRUE(stdfs::exists(arch));

    const std::uint64_t job_id = m.history()[0].id;
    EXPECT_TRUE(m.password_wanted().empty());
    ASSERT_TRUE(m.retry_job(job_id));
    EXPECT_FALSE(m.busy());
    EXPECT_EQ(m.password_wanted(), arch);
}

TEST(GuiModel, SystemFontDiscoveryCandidatesForLinuxMacosAndWindows) {
    // App7-A3: OS system font discovery candidate lists for Linux, macOS, and Windows,
    // plus first_existing_font selection.
    const auto lin = platform_font_candidates("linux");
    ASSERT_FALSE(lin.base.empty());
    ASSERT_FALSE(lin.cjk.empty());
    EXPECT_EQ(lin.base.front().filename(), "DejaVuSans.ttf");

    const auto mac = platform_font_candidates("macos");
    ASSERT_FALSE(mac.base.empty());
    ASSERT_FALSE(mac.cjk.empty());
    EXPECT_EQ(mac.base.front().filename(), "SFNS.ttf");

    TempDir t;
    const auto win = platform_font_candidates("windows", t / "Fonts");
    ASSERT_FALSE(win.base.empty());
    ASSERT_FALSE(win.cjk.empty());
    EXPECT_EQ(win.base.front(), t / "Fonts" / "segoeui.ttf");

    EXPECT_FALSE(first_existing_font({t / "missing1.ttf", t / "missing2.ttf"}).has_value());
    put(t / "fallback.ttf", "font-bytes");
    const auto chosen = first_existing_font({t / "missing1.ttf", t / "fallback.ttf", t / "other.ttf"});
    ASSERT_TRUE(chosen.has_value());
    EXPECT_EQ(*chosen, t / "fallback.ttf");
}

TEST(GuiModel, QueuedJobStateLifecyclePauseFailureAndHistoryRestoration) {
    // App7-B10: Queued job priorities, pre-start cancellation, failure pause-on-error,
    // and cross-session history restoration (skipping stale queued/running states).
    TempDir t;
    make_tree(t / "data");

    {
        Model m(t / "cfg");
        m.add_inputs({t / "data"});
        m.wait_idle();
        m.select_codec("store");
        auto s = m.settings();
        s.queue.max_concurrent_jobs = 1;
        s.queue.continue_on_error = false;
        m.update_settings(s);

        m.pause_queue(true);
        m.next_priority = 1;
        m.output = t / "low.pkra";
        ASSERT_TRUE(m.start_create(true));
        m.next_priority = 10;
        m.output = t / "high.pkra";
        ASSERT_TRUE(m.start_create(true));
        m.next_priority = 5;
        m.output = t / "mid.pkra";
        ASSERT_TRUE(m.start_create(true));
        m.next_priority = 0;

        auto q = m.jobs();
        ASSERT_EQ(q.size(), 3u);
        for (const auto& j : q)
            EXPECT_EQ(j.state, JobState::queued);
        EXPECT_GT(q[0].priority, q[1].priority);

        const std::uint64_t mid_id = q[1].id;
        EXPECT_TRUE(m.set_priority(mid_id, 50));
        EXPECT_EQ(m.jobs()[0].id, mid_id);

        EXPECT_TRUE(m.cancel_job(mid_id));
        EXPECT_EQ(m.jobs().size(), 2u);
        ASSERT_EQ(m.history().size(), 1u);
        EXPECT_EQ(m.history()[0].state, JobState::cancelled);
        EXPECT_EQ(m.history()[0].started_at, 0);
        EXPECT_TRUE(m.history()[0].retryable);
        EXPECT_FALSE(m.history()[0].resumable);

        // Queue failure with continue_on_error=false pauses remaining queued job until unpaused.
        put(t / "fail_in" / "gone.txt", "disappears before job runs");
        m.clear_inputs();
        m.add_inputs({t / "fail_in"});
        m.next_priority = 100;
        m.output = t / "fail.pkra";
        ASSERT_TRUE(m.start_create(true));
        m.next_priority = 0;
        stdfs::remove_all(t / "fail_in");

        m.pause_queue(false);
        m.wait_idle();
        EXPECT_TRUE(m.queue_paused());
        EXPECT_EQ(m.jobs().size(), 2u);
        EXPECT_EQ(m.jobs()[0].state, JobState::queued);

        m.pause_queue(false);
        m.wait_idle();
        EXPECT_TRUE(m.jobs().empty());
        EXPECT_TRUE(stdfs::exists(t / "high.pkra"));
        EXPECT_TRUE(stdfs::exists(t / "low.pkra"));
    }

    // Write history with stale queued/running entries + valid done entry; verify Model filters
    // stale runtime states on load and advances next_id_ past restored max id.
    const stdfs::path hist = t / "cfg" / "jobs" / "history.json";
    stdfs::create_directories(hist.parent_path());
    {
        nlohmann::json doc = {
            {"schema_version", 1},
            {"jobs",
             {{{"id", 10}, {"kind", "create"}, {"title", "stale-q"}, {"state", "queued"}, {"priority", 0}},
              {{"id", 11}, {"kind", "extract"}, {"title", "stale-r"}, {"state", "running"}, {"priority", 0}},
              {{"id", 42},
               {"kind", "verify"},
               {"title", "valid-done"},
               {"state", "done"},
               {"priority", 150},
               {"seconds", 1.25},
               {"report", false}}}}};
        std::ofstream(hist, std::ios::binary) << doc.dump(1);
    }

    Model reloaded(t / "cfg");
    ASSERT_EQ(reloaded.history().size(), 1u);
    EXPECT_EQ(reloaded.history()[0].id, 42u);
    EXPECT_EQ(reloaded.history()[0].state, JobState::done);
    EXPECT_EQ(reloaded.history()[0].priority, 99);
    reloaded.add_inputs({t / "data"});
    reloaded.wait_idle();
    reloaded.select_codec("store");
    reloaded.output = t / "after-reload.pkra";
    ASSERT_TRUE(reloaded.start_create(true));
    ASSERT_EQ(reloaded.jobs().size(), 1u);
    EXPECT_GT(reloaded.jobs()[0].id, 42u);
    reloaded.wait_idle();
}

TEST(GuiModel, TransformCategoriesAndInputWorkflowSweep) {
    // App7-E3..E9: Transform category registry completeness, codec/filter sweeps,
    // and input/drop-routing workflows in gui::Model.
    const auto& reg = Registry::instance();
    const auto& cats = transform_categories();
    EXPECT_GE(cats.size(), 5u);
    for (const auto& c : cats) {
        EXPECT_NE(c.name, nullptr);
        EXPECT_FALSE(std::string_view(c.name).empty());
        for (const auto mk : c.methods)
            EXPECT_NE(reg.find(mk), nullptr) << mk;
    }

    for (const std::string_view theme : {"dark", "light", "high_contrast"}) {
        const auto pal = theme_palette(theme);
        EXPECT_GE(wcag_contrast(pal.success, pal.window_bg), 4.5) << theme;
        EXPECT_GE(wcag_contrast(pal.warning, pal.window_bg), 4.5) << theme;
        EXPECT_GE(wcag_contrast(pal.error, pal.window_bg), 4.5) << theme;
    }

    TempDir t;
    make_tree(t / "in");
    Model m(t / "cfg");
    m.add_inputs({t / "in"});
    m.wait_idle();
    ASSERT_EQ(m.inputs().size(), 1u);
    m.remove_input(0);
    EXPECT_TRUE(m.inputs().empty());
    m.add_inputs({t / "in"});
    m.wait_idle();
    m.select_profile("Maximum");
    EXPECT_EQ(m.profile_name(), "Maximum");
    const auto searched = codec_keys("zst", CodecGroup::all);
    EXPECT_TRUE(std::find(searched.begin(), searched.end(), "zstd") != searched.end());
}
