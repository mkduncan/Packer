// Versioned compression profiles. Parameter names and ranges
// are not hard-coded here: they come from the capability registry, so a
// profile is validated against exactly the methods compiled into this build.
#pragma once

#include "core/error.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace packer::config {

inline constexpr int kProfileSchemaVersion = 7;

// Optimization objectives. Objectives are soft preferences;
// budgets and limits (time, memory, size, savings) are hard constraints.
enum class Objective : std::uint8_t {
    minimize_size,    // smallest archive
    balanced,         // size against compression and extraction time
    maximize_speed,   // fastest compression
    fast_extraction,  // fastest decompression
    minimize_memory,  // least decoder memory
    constrained_size, // meet target_archive_ratio with the least processing time
    custom,           // optimization.weights
};
inline constexpr Objective kAllObjectives[] = {Objective::minimize_size,   Objective::balanced,
                                               Objective::maximize_speed,  Objective::fast_extraction,
                                               Objective::minimize_memory, Objective::constrained_size,
                                               Objective::custom};
std::string_view objective_name(Objective o) noexcept;
std::optional<Objective> parse_objective(std::string_view s) noexcept;

// What extraction restores (D-0069, D-0085): the original bytes, or, where a
// re-encoding with the same decoded content is stored smaller, that
// re-encoding (PNG, gzip, or Zstandard streams).
enum class Fidelity : std::uint8_t { bytes, content };
std::string_view fidelity_name(Fidelity f) noexcept;
std::optional<Fidelity> parse_fidelity(std::string_view s) noexcept;

struct MethodSetting {
    bool enabled = true;
    std::map<std::string, std::int64_t> params; // registry ParamSpec keys
    friend bool operator==(const MethodSetting&, const MethodSetting&) = default;
};

// Per-format processing policy (D-0041). `pattern` is a
// case-insensitive glob ('*', '?') over the file name, or
//   path:<glob>  the item's path in the archive ('/' separators),
//   dir:<glob>   a directory's name: the directory and everything below it,
//   type:<name>  a detected format, category, or content group,
//   mime:<glob>  the detected MIME type.
// Actions, by aspect: exclude | include (inclusion); auto | store |
// codec:<key> (method); no_transforms | depth:<n> (transforms: nested
// processing at most n levels deep); solid:<name> (solid group). Rules are
// evaluated by priority, higher first, then in list order; for each aspect
// the first matching rule applies (engine/policy.hpp).
struct FormatRule {
    std::string pattern;
    std::string action = "auto";
    std::int32_t priority = 0;  // -1000..1000
    std::string inherited_from; // the profile it came from (inherit_format_rules); not stored
    friend bool operator==(const FormatRule&, const FormatRule&) = default;
};
inline constexpr std::int32_t kMaxRulePriority = 1000;

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct Profile {
    int schema_version = kProfileSchemaVersion;
    std::string name;
    std::string description;
    bool builtin = false;
    bool experimental = false; // must be set for any experimental-tier method to be enabled
    bool preservation = false; // restrict to stable, publicly specified formats

    struct Optimization {
        Objective objective = Objective::balanced;
        std::uint32_t time_budget_seconds = 0; // 0 = unlimited
        bool hard_time_limit = false;
        std::optional<double> target_archive_ratio; // (0, 1]
        bool target_is_best_effort = true;
        std::uint32_t analysis_depth = 1; // 0 = none, 1 = sample, 2 = trial, 3 = exhaustive
        std::uint32_t max_candidates = 4;
        // Relative priorities (0-100) used by the custom objective.
        struct Weights {
            std::uint32_t size = 60;
            std::uint32_t compression_speed = 20;
            std::uint32_t decompression_speed = 20;
            std::uint32_t memory = 0;
            friend bool operator==(const Weights&, const Weights&) = default;
        } weights;
        std::uint32_t candidate_deadline_ms = 0;     // per-block candidate evaluation budget; 0 = none
        std::uint32_t min_savings_percent = 0;       // a codec must save at least this much, else store
        std::uint32_t max_concurrent_candidates = 1; // candidate trials run in parallel per block
        // An item goes through its stream transforms only when its parts are
        // estimated smaller than the item as it is (D-0061).
        bool transform_guard = true;
        Fidelity fidelity = Fidelity::bytes;
        friend bool operator==(const Optimization&, const Optimization&) = default;
    } optimization;

    struct Resources {
        std::uint64_t max_memory_mib = 0;        // 0 = automatic (2 GiB)
        std::uint32_t max_threads = 0;           // 0 = all logical processors
        std::uint64_t max_temp_storage_mib = 0;  // 0 = unlimited (the archive's temporary file)
        std::uint64_t max_task_memory_mib = 0;   // per block task; 0 = automatic
        std::uint64_t max_decode_memory_mib = 0; // decoder memory any block may require; 0 = unlimited
        std::uint64_t max_dictionary_mib = 0;    // codec window/dictionary cap; 0 = codec settings
        // Recursive decomposition, per archived item: stream
        // transforms applied to the parts of other transforms, at most this
        // deep (0 = no stream transforms, 1 = on items only); the parts at
        // every level may total at most ratio x the item's size, and the item
        // plus its parts at most max_expanded_mib; a new transform is not
        // attempted after item_deadline_seconds (0 = none). A limit reached
        // stores the affected part as it is.
        std::uint32_t max_nesting_depth = 8;
        std::uint32_t max_expansion_ratio = 64;
        std::uint64_t max_expanded_mib = 1024;
        std::uint32_t item_deadline_seconds = 60;
        friend bool operator==(const Resources&, const Resources&) = default;
    } resources;

    std::map<std::string, MethodSetting> codecs; // codecs and block filters
    std::map<std::string, bool> transforms;      // stream transforms

    // Deduplication and delta coding (D-0034). chunking:
    // fastcdc | fixed | whole-file; scope: archive | group (content group) |
    // file. Similar streams (estimated resemblance >= similarity_threshold
    // percent) are delta-coded against an earlier one; a reference chain is
    // at most max_delta_depth long.
    struct Deduplication {
        bool enabled = true;
        std::string chunking = "fastcdc";
        std::uint32_t average_chunk_kib = 8;
        std::string scope = "archive";
        bool similarity_detection = false;
        std::uint32_t similarity_threshold = 50;
        std::uint32_t max_delta_depth = 2;
        friend bool operator==(const Deduplication&, const Deduplication&) = default;
    } deduplication;

    // Shared compression dictionaries trained per content group.
    // training_effort: 1 fast, 2 normal, 3 thorough.
    struct Dictionaries {
        bool enabled = true;
        std::uint32_t size_kib = 112;
        std::uint32_t training_effort = 2;
        friend bool operator==(const Dictionaries&, const Dictionaries&) = default;
    } dictionaries;

    struct Solid {
        bool enabled = true;
        std::uint32_t block_mib = 32;
        bool group_by_type = true;
        friend bool operator==(const Solid&, const Solid&) = default;
    } solid;

    struct Verification {
        // Verification before commit is unconditional and has no key.
        bool post_write_archive_verification = true;
        // A second copy of the index before the trailer (docs/format/format-v1.md).
        bool redundant_index = true;
        friend bool operator==(const Verification&, const Verification&) = default;
    } verification;

    std::vector<FormatRule> format_rules;
    // A profile whose rules follow this one's own (inheritance; empty: none).
    std::string format_rules_from;

    friend bool operator==(const Profile&, const Profile&) = default;
};

// Appends the rules of the profile `p.format_rules_from` names, and of its
// own base in turn, after p's rules, each marked with the profile it comes
// from. Fails on a base that `find` does not know or on a cycle.
using ProfileLookup = std::function<std::optional<Profile>(std::string_view name)>;
Status inherit_format_rules(Profile& p, const ProfileLookup& find);

enum class Severity : std::uint8_t { warning, error };

struct Issue {
    Severity severity = Severity::error;
    std::string path; // JSON pointer-like location, e.g. "codecs.zstd.level"
    std::string message;
};

// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct ProfileParse {
    Profile profile;
    std::vector<Issue> issues;           // parse problems (unknown keys, wrong types)
    std::vector<std::string> migrations; // applied schema migrations, human readable
};

// Parses profile JSON. Fails only when the document cannot be used at all
// (not JSON, not an object, newer schema version, missing version).
Result<ProfileParse> parse_profile(std::string_view json_text);
std::string profile_to_json(const Profile& p);

// Validates against the registry: unknown or unavailable methods, unknown
// parameters, out-of-range values, experimental methods in an unlabeled
// profile, and contradictory policies are reported.
std::vector<Issue> validate_profile(const Profile& p);

// Settings that differ between two profiles, by key path (e.g.
// "codecs.zstd.params.level"), with each side's JSON value ("absent" when
// the key exists on one side only).
struct ProfileDifference {
    std::string path, a, b;
};
std::vector<ProfileDifference> diff_profiles(const Profile& a, const Profile& b);
bool has_errors(const std::vector<Issue>& issues) noexcept;
std::string format_issues(const std::vector<Issue>& issues);

// Built-in profiles (Quick, Balanced, Maximum, Extreme, Archive
// Preservation, Fast Extraction, Custom), materialized against this build's
// registry so that each is valid in every distribution.
std::vector<Profile> builtin_profiles();
std::optional<Profile> find_builtin(std::string_view name);
// The name of the built-in profile that compresses as `p` does: all settings
// are equal but for threads, memory and temporary storage, and verification.
// Empty when there is none. The name `p` gives itself does not count.
std::string same_as_builtin(const Profile& p);

// Effective parameter values of a method under a profile (registry defaults
// overridden by the profile's settings).
std::vector<std::int64_t> effective_params(const Profile& p, std::string_view method_key);
bool method_enabled(const Profile& p, std::string_view method_key);
// Restricts compression to one codec without block filters ("store" disables
// every codec and stream transform: with no codec to compress their parts,
// they would only expand the data) and optionally sets its leading
// parameters in ParamSpec order.
// Validate the profile afterwards: parameter ranges are checked there.
Status select_single_codec(Profile& p, std::string_view key, std::span<const std::int64_t> params = {});

} // namespace packer::config
