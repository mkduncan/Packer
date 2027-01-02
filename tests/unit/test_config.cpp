#include "config/profile.hpp"
#include "config/settings.hpp"
#include "filesystem/file.hpp"
#include "registry/registry.hpp"

#include <filesystem>
#include <gtest/gtest.h>
#include <random>

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace packer;
using namespace packer::config;
namespace stdfs = std::filesystem;

namespace {

stdfs::path temp_dir() {
    std::random_device rd;
    auto p = stdfs::temp_directory_path() / ("packer-cfg-" + std::to_string(rd()) + std::to_string(rd()));
    stdfs::create_directories(p);
    return p;
}

bool has_issue_at(const std::vector<Issue>& v, std::string_view path, Severity s = Severity::error) {
    for (const auto& i : v)
        if (i.path == path && i.severity == s)
            return true;
    return false;
}

} // namespace

TEST(Profiles, BuiltinsExistAndValidateInThisBuild) {
    const auto profiles = builtin_profiles();
    const char* names[] = {"Quick",           "Balanced", "Maximum", "Extreme", "Archive Preservation",
                           "Fast Extraction", "Custom"};
    ASSERT_EQ(profiles.size(), std::size(names));
    for (std::size_t i = 0; i < profiles.size(); ++i) {
        EXPECT_EQ(profiles[i].name, names[i]);
        const auto issues = validate_profile(profiles[i]);
        EXPECT_FALSE(has_errors(issues)) << profiles[i].name << ":\n" << format_issues(issues);
        EXPECT_FALSE(profiles[i].experimental) << "no built-in profile is labeled experimental yet";
        EXPECT_TRUE(method_enabled(profiles[i], "store"));
    }
    EXPECT_TRUE(find_builtin("archive-preservation").has_value());
    EXPECT_TRUE(find_builtin("fast extraction").has_value());
    EXPECT_FALSE(find_builtin("nope").has_value());
    // Minutes of search and of extraction for 5% of an xz file (D-0111).
    EXPECT_FALSE(method_enabled(*find_builtin("Balanced"), "xz-rebuild"));
    EXPECT_FALSE(method_enabled(*find_builtin("Maximum"), "xz-rebuild"));
    EXPECT_TRUE(method_enabled(*find_builtin("Extreme"), "xz-rebuild"));
    // LZ4 is a setting of the fast profiles, with the level they had it at (D-0115).
    for (const auto& [name, level] : {std::pair{"Quick", 1}, {"Fast Extraction", 9}}) {
        const Profile p = *find_builtin(name);
        EXPECT_FALSE(method_enabled(p, "lz4")) << name;
        EXPECT_EQ(p.codecs.at("lz4").params.at("level"), level) << name;
        EXPECT_TRUE(method_enabled(p, "zstd")) << name;
    }
}

TEST(Profiles, SameAsBuiltinComparesWhatIsCompressedAndNotTheName) {
    for (const auto& b : builtin_profiles()) {
        // Custom begins with the settings of Balanced.
        const std::string want = b.name == "Custom" ? "Balanced" : b.name;
        Profile p = b;
        EXPECT_EQ(same_as_builtin(p), want);
        p.name = "Mine";
        p.description = "text";
        p.builtin = false;
        p.resources.max_threads = 3;
        p.resources.max_memory_mib = 1024;
        p.resources.max_temp_storage_mib = 4096;
        p.resources.max_task_memory_mib = 900;
        p.verification.post_write_archive_verification = false;
        p.verification.redundant_index = false;
        EXPECT_EQ(same_as_builtin(p), want);
        EXPECT_EQ(same_as_builtin(parse_profile(profile_to_json(p))->profile), want);
        // The desktop program writes out every codec with all its parameters, defaults too.
        for (const auto& m : Registry::instance().methods()) {
            const std::string key(m.info.key);
            if (m.info.kind != MethodKind::codec)
                continue;
            const auto values = effective_params(b, key);
            p.codecs[key].enabled = method_enabled(b, key);
            for (std::size_t i = 0; i < values.size(); ++i)
                p.codecs[key].params[std::string(m.info.params[i].key)] = values[i];
        }
        EXPECT_EQ(same_as_builtin(p), want);
        p.codecs["zstd"].enabled = !p.codecs["zstd"].enabled;
        EXPECT_NE(same_as_builtin(p), want);
    }
    // An exported and edited profile keeps its name but not its settings.
    Profile level = *find_builtin("Maximum");
    level.codecs["zstd"].params["level"] = 18;
    EXPECT_EQ(same_as_builtin(level), "");
    Profile rule = *find_builtin("Balanced");
    rule.format_rules.push_back({"*.txt", "exclude"});
    EXPECT_EQ(same_as_builtin(rule), "");
    Profile decoder = *find_builtin("Balanced");
    decoder.resources.max_decode_memory_mib = 64;
    EXPECT_EQ(same_as_builtin(decoder), "");
}

TEST(Profiles, StoreAloneTurnsCodecsFiltersAndStreamTransformsOff) {
    Profile p = *find_builtin("Balanced");
    ASSERT_TRUE(method_enabled(p, "deflate-rebuild"));
    Profile z = p;
    ASSERT_TRUE(select_single_codec(z, "zstd"));
    EXPECT_TRUE(method_enabled(z, "deflate-rebuild")); // its parts are compressed by the codec
    EXPECT_FALSE(method_enabled(z, "lzma2"));
    ASSERT_TRUE(select_single_codec(p, "store"));
    EXPECT_FALSE(p.transforms.empty());
    for (const auto& [key, on] : p.transforms)
        EXPECT_FALSE(on) << key;
    EXPECT_FALSE(method_enabled(p, "zstd"));
    EXPECT_TRUE(method_enabled(p, "store"));
}

TEST(Profiles, JsonRoundTrip) {
    Profile p = *find_builtin("Maximum");
    p.name = "Mine";
    p.builtin = false;
    p.optimization.target_archive_ratio = 0.55;
    p.optimization.time_budget_seconds = 7200;
    p.format_rules = {{"*.jpg", "store"}, {"type:png", "auto"}};
    const std::string json = profile_to_json(p);
    auto parsed = parse_profile(json);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_TRUE(parsed->issues.empty()) << format_issues(parsed->issues);
    EXPECT_EQ(parsed->profile, p);
}

TEST(Profiles, ParserReportsProblemsClearly) {
    auto r = parse_profile(R"({"schema_version":1,"profile_name":"x","bogus":1,
        "optimization":{"objective":"fastest","time_budget_seconds":-5},
        "codecs":{"store":{"enabled":"yes"}}})");
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(has_issue_at(r->issues, "bogus", Severity::warning));
    EXPECT_TRUE(has_issue_at(r->issues, "optimization.objective"));
    EXPECT_TRUE(has_issue_at(r->issues, "optimization.time_budget_seconds"));
    EXPECT_TRUE(has_issue_at(r->issues, "codecs.store.enabled"));
}

TEST(Profiles, RejectsUnusableDocuments) {
    EXPECT_FALSE(parse_profile("not json").has_value());
    EXPECT_FALSE(parse_profile("[1,2]").has_value());
    EXPECT_FALSE(parse_profile(R"({"profile_name":"x"})").has_value()) << "missing schema_version";
    auto newer = parse_profile(R"({"schema_version":99,"profile_name":"x"})");
    ASSERT_FALSE(newer.has_value());
    EXPECT_EQ(newer.error().code, ErrorCode::unsupported);
}

TEST(Profiles, DecompositionLimitsMigrateRoundTripAndAreBounded) {
    // A version 2 document gains the decomposition defaults.
    auto v2 = parse_profile(R"({"schema_version":2,"profile_name":"old","resources":{"max_threads":2}})");
    ASSERT_TRUE(v2.has_value()) << v2.error().message;
    EXPECT_EQ(v2->profile.schema_version, kProfileSchemaVersion);
    EXPECT_EQ(v2->profile.resources.max_nesting_depth, 8u);
    EXPECT_EQ(v2->profile.resources.max_expansion_ratio, 64u);
    EXPECT_EQ(v2->profile.resources.max_expanded_mib, 1024u);
    EXPECT_EQ(v2->profile.resources.item_deadline_seconds, 60u);
    EXPECT_EQ(v2->profile.resources.max_threads, 2u);

    Profile p = *find_builtin("Balanced");
    p.name = "Limits";
    p.builtin = false;
    p.resources.max_nesting_depth = 3;
    p.resources.max_expansion_ratio = 10;
    p.resources.max_expanded_mib = 512;
    p.resources.item_deadline_seconds = 0;
    auto back = parse_profile(profile_to_json(p));
    ASSERT_TRUE(back.has_value()) << back.error().message;
    EXPECT_EQ(back->profile, p);
    EXPECT_TRUE(validate_profile(p).empty()) << format_issues(validate_profile(p));

    p.resources.max_nesting_depth = 17;
    p.resources.max_expansion_ratio = 0;
    p.resources.max_expanded_mib = 4096;
    p.resources.item_deadline_seconds = 90000;
    const auto v = validate_profile(p);
    EXPECT_TRUE(has_issue_at(v, "resources.max_nesting_depth"));
    EXPECT_TRUE(has_issue_at(v, "resources.max_expansion_ratio"));
    EXPECT_TRUE(has_issue_at(v, "resources.max_expanded_mib"));
    EXPECT_TRUE(has_issue_at(v, "resources.item_deadline_seconds"));
    p.resources.max_expanded_mib = 8;
    EXPECT_TRUE(has_issue_at(validate_profile(p), "resources.max_expanded_mib"));
}

TEST(Profiles, ValidationAgainstRegistry) {
    Profile p = *find_builtin("Balanced");
    p.codecs["no-such-codec"] = {true, {}};
    p.codecs["bzip3"] = {true, {}};        // excluded by license
    p.codecs["store"].params["level"] = 3; // store has no parameters
    p.transforms["no-such-transform"] = true;
    p.transforms["preflate"] = true;       // not compiled (Rust toolchain absent)
    p.optimization.hard_time_limit = true; // contradictory: no budget
    p.optimization.time_budget_seconds = 0;
    p.optimization.target_archive_ratio = 1.5;
    p.format_rules = {{"*.x", "codec:no-such"}, {"", "store"}, {"*.y", "explode"}};
    const auto v = validate_profile(p);
    EXPECT_TRUE(has_issue_at(v, "codecs.no-such-codec"));
    EXPECT_TRUE(has_issue_at(v, "codecs.bzip3"));
    EXPECT_TRUE(has_issue_at(v, "codecs.store.level"));
    EXPECT_TRUE(has_issue_at(v, "transforms.no-such-transform"));
    EXPECT_TRUE(has_issue_at(v, "transforms.preflate"));
    EXPECT_TRUE(has_issue_at(v, "optimization.hard_time_limit"));
    EXPECT_TRUE(has_issue_at(v, "optimization.target_archive_ratio"));
    EXPECT_TRUE(has_issue_at(v, "format_rules[0].action"));
    EXPECT_TRUE(has_issue_at(v, "format_rules[1].pattern"));
    EXPECT_TRUE(has_issue_at(v, "format_rules[2].action"));
    // A disabled unavailable method is only a warning.
    Profile q = *find_builtin("Balanced");
    q.codecs["bzip3"] = {false, {}};
    EXPECT_TRUE(has_issue_at(validate_profile(q), "codecs.bzip3", Severity::warning));
    EXPECT_FALSE(has_errors(validate_profile(q)));
    // In range for the ParamSpec but unusable by the codec (zstd window_log 1..9).
    Profile w = *find_builtin("Balanced");
    w.codecs["zstd"].params["window_log"] = 5;
    EXPECT_TRUE(has_issue_at(validate_profile(w), "codecs.zstd"));
    w.codecs["zstd"].params["window_log"] = 10;
    EXPECT_FALSE(has_errors(validate_profile(w)));
}

// Rule priorities, the new patterns and actions, and rule
// inheritance between profiles.
TEST(Profiles, FormatRulePrioritiesActionsAndInheritance) {
    const auto parsed =
        parse_profile(R"({"schema_version": 4, "profile_name": "Mine", "format_rules_from": "Base",
        "format_rules": [{"pattern": "*.tmp", "action": "exclude", "priority": 5},
                         {"pattern": "dir:vendor", "action": "depth:1"},
                         {"pattern": "*.c", "action": "solid:sources", "priority": -3}]})");
    ASSERT_TRUE(parsed) << parsed.error().message;
    EXPECT_TRUE(parsed->issues.empty());
    const Profile& p = parsed->profile;
    EXPECT_EQ(p.format_rules_from, "Base");
    ASSERT_EQ(p.format_rules.size(), 3u);
    EXPECT_EQ(p.format_rules[0].priority, 5);
    EXPECT_EQ(p.format_rules[1].priority, 0);
    EXPECT_EQ(p.format_rules[2].priority, -3);
    const std::string json = profile_to_json(p);
    EXPECT_EQ(json.find("\"priority\": 0"), std::string::npos); // written only when set
    const auto again = parse_profile(json);
    ASSERT_TRUE(again);
    EXPECT_EQ(again->profile.format_rules, p.format_rules);
    EXPECT_EQ(again->profile.format_rules_from, "Base");
    const auto bad = parse_profile(
        R"({"schema_version": 4, "profile_name": "B", "format_rules": [{"pattern": "*", "action": "auto", "priority": 5000}]})");
    ASSERT_TRUE(bad);
    EXPECT_TRUE(has_issue_at(bad->issues, "format_rules[0].priority"));

    Profile v = *find_builtin("Balanced");
    v.format_rules = {{"type:text", "exclude"}, {"mime:image/*", "include"}, {"*.x", "depth:abc"},
                      {"*.y", "solid:"},        {"path:", "store"},          {"*.z", "depth:3"},
                      {"dir:tmp", "exclude"},   {"*.c", "solid:src"}};
    const auto issues = validate_profile(v);
    EXPECT_TRUE(has_issue_at(issues, "format_rules[0].action")); // content type unknown while scanning
    EXPECT_TRUE(has_issue_at(issues, "format_rules[1].action"));
    EXPECT_TRUE(has_issue_at(issues, "format_rules[2].action"));
    EXPECT_TRUE(has_issue_at(issues, "format_rules[3].action"));
    EXPECT_TRUE(has_issue_at(issues, "format_rules[4].pattern"));
    EXPECT_FALSE(has_issue_at(issues, "format_rules[5].action"));
    EXPECT_FALSE(has_issue_at(issues, "format_rules[6].action"));
    EXPECT_FALSE(has_issue_at(issues, "format_rules[7].action"));

    // A -> B -> C: each base's rules follow, marked with their profile.
    Profile a = *find_builtin("Balanced");
    a.name = "A";
    a.format_rules = {{"*.a", "store"}};
    a.format_rules_from = "B";
    Profile b = a;
    b.name = "B";
    b.format_rules = {{"*.b", "store"}};
    b.format_rules_from = "C";
    Profile c = a;
    c.name = "C";
    c.format_rules = {{"*.c", "codec:lz4"}};
    c.format_rules_from.clear();
    auto find = [&](std::string_view n) -> std::optional<Profile> {
        if (n == "A")
            return a;
        if (n == "B")
            return b;
        if (n == "C")
            return c;
        return std::nullopt;
    };
    Profile r = a;
    ASSERT_TRUE(inherit_format_rules(r, find));
    ASSERT_EQ(r.format_rules.size(), 3u);
    EXPECT_TRUE(r.format_rules[0].inherited_from.empty());
    EXPECT_EQ(r.format_rules[1].pattern, "*.b");
    EXPECT_EQ(r.format_rules[1].inherited_from, "B");
    EXPECT_EQ(r.format_rules[2].inherited_from, "C");
    EXPECT_EQ(profile_to_json(a).find("inherited"), std::string::npos);
    c.format_rules_from = "A";
    Profile cycle = a;
    const auto s = inherit_format_rules(cycle, find);
    ASSERT_FALSE(s);
    EXPECT_NE(s.error().message.find("cycle"), std::string::npos);
    Profile unknown = a;
    unknown.format_rules_from = "Nope";
    EXPECT_EQ(inherit_format_rules(unknown, find).error().code, ErrorCode::not_found);
}

TEST(Profiles, SaveLoadCloneExportImport) {
    const auto dir = temp_dir();
    Profile p = *find_builtin("Quick");
    p.name = "My Quick / v2";
    p.builtin = false;
    const auto file = profile_path(dir, p.name);
    EXPECT_EQ(file.parent_path().filename(), "profiles");
    ASSERT_TRUE(save_profile_file(file, p, false).has_value());
    EXPECT_FALSE(save_profile_file(file, p, false).has_value()) << "no silent overwrite";
    auto loaded = load_profile_file(file);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->profile, p);
    Profile clone = loaded->profile;
    clone.name = "Clone";
    ASSERT_TRUE(save_profile_file(profile_path(dir, clone.name), clone, false).has_value());
    std::vector<std::string> notices;
    const auto all = load_user_profiles(dir, notices);
    EXPECT_EQ(all.size(), 2u);
    // Invalid profiles are refused rather than written.
    Profile bad = p;
    bad.codecs["no-such"] = {true, {}};
    EXPECT_FALSE(save_profile_file(dir / "bad.json", bad, true).has_value());
    stdfs::remove_all(dir);
}

TEST(Profiles, DiffRenameDelete) {
    const auto dir = temp_dir();
    Profile p = *find_builtin("Quick");
    EXPECT_TRUE(diff_profiles(p, p).empty());
    p.name = "Mine";
    p.builtin = false;
    p.solid.block_mib = 3;
    p.codecs.erase("zstd");
    const auto d = diff_profiles(p, *find_builtin("Quick"));
    auto find = [&](std::string_view path) {
        auto it = std::find_if(d.begin(), d.end(), [&](const auto& x) { return x.path == path; });
        return it == d.end() ? nullptr : &*it;
    };
    ASSERT_TRUE(find("profile_name"));
    ASSERT_TRUE(find("solid.block_mib"));
    EXPECT_EQ(find("solid.block_mib")->a, "3");
    const auto* z = find("codecs.zstd.enabled");
    ASSERT_TRUE(z);
    EXPECT_EQ(z->a, "absent");

    ASSERT_TRUE(save_profile_file(dir / "profiles" / "any-file-name.json", p, false).has_value());
    EXPECT_EQ(find_user_profile_file(dir, "Mine"), dir / "profiles" / "any-file-name.json");
    EXPECT_FALSE(find_user_profile_file(dir, "Other"));
    EXPECT_FALSE(rename_user_profile(dir, "Mine", "Balanced").has_value()); // built-in name
    EXPECT_FALSE(rename_user_profile(dir, "Mine", "").has_value());
    EXPECT_FALSE(rename_user_profile(dir, "Nope", "X").has_value());
    ASSERT_TRUE(rename_user_profile(dir, "Mine", "Ours").has_value());
    EXPECT_FALSE(find_user_profile_file(dir, "Mine"));
    const auto file = find_user_profile_file(dir, "Ours");
    ASSERT_TRUE(file);
    EXPECT_EQ(load_profile_file(*file)->profile.solid.block_mib, 3u);
    EXPECT_FALSE(rename_user_profile(dir, "Ours", "caf\xe9").has_value()); // Latin-1, not UTF-8
    EXPECT_TRUE(find_user_profile_file(dir, "Ours"));
    p.name = "Theirs";
    ASSERT_TRUE(save_profile_file(profile_path(dir, p.name), p, false).has_value());
    EXPECT_FALSE(rename_user_profile(dir, "Ours", "Theirs").has_value()); // exists
    ASSERT_TRUE(delete_user_profile(dir, "Ours").has_value());
    EXPECT_FALSE(delete_user_profile(dir, "Ours").has_value());
    std::vector<std::string> notices;
    EXPECT_EQ(load_user_profiles(dir, notices).size(), 1u);
    stdfs::remove_all(dir);
}

TEST(Settings, RoundTripAndValidation) {
    Settings s;
    s.default_profile = "Maximum";
    s.gui.theme = "light";
    s.gui.font_scale = 1.25;
    s.extraction.overwrite = "rename";
    s.queue.background_priority = true;
    s.reports.include_file_names = false;
    auto r = parse_settings(settings_to_json(s));
    EXPECT_TRUE(r.notices.empty());
    EXPECT_EQ(r.settings, s);
    auto bad = parse_settings(
        R"({"schema_version":1,"gui":{"theme":"neon","font_scale":9},"queue":{"max_concurrent_jobs":0}})");
    EXPECT_EQ(bad.settings.gui.theme, "dark");
    EXPECT_EQ(bad.settings.gui.font_scale, 1.0);
    EXPECT_EQ(bad.settings.queue.max_concurrent_jobs, 1u);
    EXPECT_GE(bad.notices.size(), 3u);
}

// Global settings: temporary-storage folder and global resource
// ceilings, which lower a job profile's limits but never raise them.
TEST(Settings, TempFolderAndResourceCeilings) {
    Settings s;
#ifdef _WIN32
    s.temp_dir = "D:\\work\\tmp";
#else
    s.temp_dir = "/var/tmp/work";
#endif
    auto r = parse_settings(settings_to_json(s));
    EXPECT_TRUE(r.notices.empty());
    EXPECT_EQ(r.settings.temp_dir, s.temp_dir);
    auto bad = parse_settings(R"({"schema_version":1,"temp_dir":"relative/dir"})");
    EXPECT_EQ(bad.settings.temp_dir, "");
    EXPECT_EQ(bad.notices.size(), 1u);

    Profile::Resources c;
    c.max_threads = 2;
    c.max_memory_mib = 512;
    c.max_temp_storage_mib = 100;
    Profile::Resources r1; // all automatic or unlimited
    apply_resource_ceilings(r1, c, 8);
    EXPECT_EQ(r1.max_threads, 2u);
    EXPECT_EQ(r1.max_memory_mib, 512u);
    EXPECT_EQ(r1.max_temp_storage_mib, 100u);
    Profile::Resources r2; // already lower
    r2.max_threads = 1;
    r2.max_memory_mib = 256;
    r2.max_temp_storage_mib = 50;
    apply_resource_ceilings(r2, c, 8);
    EXPECT_EQ(r2.max_threads, 1u);
    EXPECT_EQ(r2.max_memory_mib, 256u);
    EXPECT_EQ(r2.max_temp_storage_mib, 50u);
    Profile::Resources r3; // higher: lowered
    r3.max_threads = 16;
    r3.max_memory_mib = 8192;
    r3.max_temp_storage_mib = 1000;
    apply_resource_ceilings(r3, c, 8);
    EXPECT_EQ(r3.max_threads, 2u);
    EXPECT_EQ(r3.max_memory_mib, 512u);
    EXPECT_EQ(r3.max_temp_storage_mib, 100u);
    // Ceilings above what "automatic" stands for leave automatic alone.
    Profile::Resources high;
    high.max_threads = 64;
    high.max_memory_mib = 4096;
    Profile::Resources r4;
    apply_resource_ceilings(r4, high, 8);
    EXPECT_EQ(r4.max_threads, 0u);
    EXPECT_EQ(r4.max_memory_mib, 0u);
    EXPECT_EQ(r4.max_temp_storage_mib, 0u); // no ceiling
}

// The logging level and the log files' rotation limits.
TEST(Settings, LoggingRoundTripsAndInvalidValuesFallBackToDefaults) {
    Settings s;
    s.logging.level = "debug";
    s.logging.max_file_kib = 64;
    s.logging.max_files = 3;
    auto r = parse_settings(settings_to_json(s));
    EXPECT_TRUE(r.notices.empty());
    EXPECT_EQ(r.settings, s);
    // A file written before the logging section existed keeps the defaults.
    auto old = parse_settings(R"({"schema_version":1,"gui":{"theme":"light"}})");
    EXPECT_TRUE(old.notices.empty());
    EXPECT_EQ(old.settings.logging, Settings::Logging{});
    auto bad = parse_settings(
        R"({"schema_version":1,"logging":{"level":"verbose","max_file_kib":1,"max_files":500}})");
    EXPECT_EQ(bad.settings.logging, Settings::Logging{});
    EXPECT_EQ(bad.notices.size(), 3u);
    EXPECT_EQ(validate_settings(bad.settings).size(), 0u);
}

TEST(Settings, CorruptOrNewerFilesFallBackAndArePreserved) {
    const auto dir = temp_dir();
    const auto file = dir / "settings.json";
    // Missing: defaults, no notice.
    auto missing = load_settings_file(file);
    EXPECT_TRUE(missing.notices.empty());
    EXPECT_EQ(missing.settings, Settings{});
    // Corrupt: defaults, notice, original preserved.
    ASSERT_TRUE(fs::write_file_atomic(file, as_bytes("{ not json"), true).has_value());
    auto corrupt = load_settings_file(file);
    EXPECT_FALSE(corrupt.notices.empty());
    EXPECT_EQ(corrupt.settings, Settings{});
    EXPECT_FALSE(stdfs::exists(file));
    EXPECT_TRUE(stdfs::exists(dir / "settings.json.unreadable-1"));
    // Newer schema: same treatment.
    ASSERT_TRUE(fs::write_file_atomic(file, as_bytes(R"({"schema_version":7})"), true).has_value());
    auto newer = load_settings_file(file);
    EXPECT_FALSE(newer.notices.empty());
    EXPECT_TRUE(stdfs::exists(dir / "settings.json.unreadable-2"));
    // Save is atomic and readable.
    Settings s;
    s.queue.max_concurrent_jobs = 3;
    ASSERT_TRUE(save_settings_file(file, s).has_value());
    EXPECT_EQ(load_settings_file(file).settings, s);
    stdfs::remove_all(dir);
}

TEST(Settings, PortableModeUsesExecutableDirectory) {
    // Shipped package marker name (portable.txt, App 6 B2 / App 7 B1).
    {
        const auto dir = temp_dir();
        EXPECT_FALSE(config_location(dir).portable);
        ASSERT_TRUE(fs::write_file_atomic(dir / "portable.txt", {}, true).has_value());
        const auto loc = config_location(dir);
        EXPECT_TRUE(loc.portable);
        EXPECT_EQ(loc.dir, dir / "config");
        stdfs::remove_all(dir);
    }
    // Legacy marker name fallback (packer.portable) also continues to work.
    {
        const auto dir = temp_dir();
        EXPECT_FALSE(config_location(dir).portable);
        ASSERT_TRUE(fs::write_file_atomic(dir / "packer.portable", {}, true).has_value());
        const auto loc = config_location(dir);
        EXPECT_TRUE(loc.portable);
        EXPECT_EQ(loc.dir, dir / "config");
        stdfs::remove_all(dir);
    }
}

#if defined(_WIN32)
// A --set value that is not UTF-8 (here an unpaired surrogate, which arrives
// as WTF-8) is a usage error, not an internal error from the JSON library.
TEST(Profiles, SetValueThatIsNotUtf8IsAUsageError) {
    const auto dir = temp_dir();
    std::wstring line = L"\"" + stdfs::path(PACKER_TEST_EXE).wstring() + L"\" analyze \"" + dir.wstring() +
                        L"\" --quiet --set description=x";
    line.push_back(static_cast<wchar_t>(0xD800));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    ASSERT_TRUE(CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi));
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    EXPECT_EQ(code, 2u);
    stdfs::remove_all(dir);
}
#endif
