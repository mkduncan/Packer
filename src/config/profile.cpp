#include "config/profile.hpp"

#include "core/unicode.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <format>
#include <nlohmann/json.hpp>
#include <set>

namespace packer::config {

using nlohmann::json;

std::string_view objective_name(Objective o) noexcept {
    switch (o) {
    case Objective::minimize_size:
        return "minimize_archive_size";
    case Objective::balanced:
        return "balanced";
    case Objective::maximize_speed:
        return "maximize_speed";
    case Objective::fast_extraction:
        return "fast_extraction";
    case Objective::minimize_memory:
        return "minimize_memory";
    case Objective::constrained_size:
        return "constrained_size_fastest";
    case Objective::custom:
        return "custom_weighted";
    }
    return "balanced";
}

std::optional<Objective> parse_objective(std::string_view s) noexcept {
    for (auto o : kAllObjectives)
        if (objective_name(o) == s)
            return o;
    return std::nullopt;
}

std::string_view fidelity_name(Fidelity f) noexcept {
    return f == Fidelity::content ? "content" : "bytes";
}

std::optional<Fidelity> parse_fidelity(std::string_view s) noexcept {
    if (s == "bytes")
        return Fidelity::bytes;
    if (s == "content")
        return Fidelity::content;
    return std::nullopt;
}

namespace {

class Parser {
public:
    explicit Parser(std::vector<Issue>& issues) : issues_(issues) {}

    void warn(std::string path, std::string msg) {
        issues_.push_back({Severity::warning, std::move(path), std::move(msg)});
    }
    void error(std::string path, std::string msg) {
        issues_.push_back({Severity::error, std::move(path), std::move(msg)});
    }

    // Reports keys of `obj` that are not in `known`.
    void unknown_keys(const json& obj, const std::string& path,
                      std::initializer_list<std::string_view> known) {
        for (auto it = obj.begin(); it != obj.end(); ++it) {
            const std::string& k = it.key();
            if (std::find(known.begin(), known.end(), k) == known.end())
                warn(join(path, k), "unknown key ignored");
        }
    }

    template <typename T>
    void field(const json& obj, const std::string& path, const char* key, T& out) {
        const auto it = obj.find(key);
        if (it == obj.end())
            return;
        const std::string p = join(path, key);
        if constexpr (std::is_same_v<T, bool>) {
            if (!it->is_boolean())
                return error(p, "expected true or false");
            out = it->template get<bool>();
        } else if constexpr (std::is_same_v<T, std::string>) {
            if (!it->is_string())
                return error(p, "expected a string");
            out = it->template get<std::string>();
        } else if constexpr (std::is_same_v<T, double>) {
            if (!it->is_number())
                return error(p, "expected a number");
            out = it->template get<double>();
        } else {
            static_assert(std::is_integral_v<T>);
            if (!it->is_number_integer() ||
                (std::is_unsigned_v<T> && it->is_number_integer() && !it->is_number_unsigned() &&
                 it->template get<std::int64_t>() < 0))
                return error(p, "expected a non-negative integer");
            if constexpr (std::is_unsigned_v<T>) {
                const auto v = it->template get<std::uint64_t>();
                if (v > std::numeric_limits<T>::max())
                    return error(p, "value too large");
                out = static_cast<T>(v);
            } else {
                out = static_cast<T>(it->template get<std::int64_t>());
            }
        }
    }

    const json* object(const json& obj, const std::string& path, const char* key) {
        const auto it = obj.find(key);
        if (it == obj.end())
            return nullptr;
        if (!it->is_object()) {
            error(join(path, key), "expected an object");
            return nullptr;
        }
        return &*it;
    }

    static std::string join(const std::string& a, std::string_view b) {
        return a.empty() ? std::string(b) : a + "." + std::string(b);
    }

private:
    std::vector<Issue>& issues_;
};

// Schema migrations: each step upgrades a document by one version and every
// older step is kept.
//  1 -> 2: adds optimization.weights, candidate_deadline_ms,
//          min_savings_percent, max_concurrent_candidates and
//          resources.max_task_memory_mib, max_decode_memory_mib,
//          max_dictionary_mib. All are optional with defaults that keep
//          version 1 behavior, so the step only records the upgrade.
//  2 -> 3: adds resources.max_nesting_depth, max_expansion_ratio,
//          max_expanded_mib, item_deadline_seconds (recursive decomposition);
//          optional with defaults, so the step only records the upgrade.
//  3 -> 4: adds deduplication.scope, similarity_threshold, max_delta_depth
//          and the dictionaries object (Phase 8); optional with defaults,
//          so the step only records the upgrade.
//  4 -> 5: adds optimization.transform_guard (D-0061); optional with a
//          default, so the step only records the upgrade.
//  5 -> 6: adds verification.redundant_index (D-0063); optional with a
//          default, so the step only records the upgrade.
//  6 -> 7: adds optimization.fidelity (D-0069); optional with a default,
//          so the step only records the upgrade.
using MigrationStep = void (*)(json&);
void migrate_1_to_2(json& doc) {
    doc["schema_version"] = 2;
}
void migrate_2_to_3(json& doc) {
    doc["schema_version"] = 3;
}
void migrate_3_to_4(json& doc) {
    doc["schema_version"] = 4;
}
void migrate_4_to_5(json& doc) {
    doc["schema_version"] = 5;
}
void migrate_5_to_6(json& doc) {
    doc["schema_version"] = 6;
}
void migrate_6_to_7(json& doc) {
    doc["schema_version"] = 7;
}
constexpr MigrationStep kMigrations[] = {migrate_1_to_2, migrate_2_to_3, migrate_3_to_4, migrate_4_to_5,
                                         migrate_5_to_6, migrate_6_to_7}; // index v-1 upgrades v -> v+1

void parse_method_settings(Parser& ps, const json& obj, const std::string& path,
                           std::map<std::string, MethodSetting>& out) {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        const std::string p = Parser::join(path, it.key());
        MethodSetting ms;
        if (it->is_boolean()) {
            ms.enabled = it->get<bool>();
        } else if (it->is_object()) {
            for (auto f = it->begin(); f != it->end(); ++f) {
                if (f.key() == "enabled") {
                    if (!f->is_boolean())
                        ps.error(Parser::join(p, "enabled"), "expected true or false");
                    else
                        ms.enabled = f->get<bool>();
                } else if (f->is_number_integer()) {
                    ms.params[f.key()] = f->get<std::int64_t>();
                } else if (f->is_boolean()) {
                    ms.params[f.key()] = f->get<bool>() ? 1 : 0;
                } else {
                    ps.error(Parser::join(p, f.key()), "expected an integer parameter value");
                }
            }
        } else {
            ps.error(p, "expected an object or true/false");
            continue;
        }
        out[it.key()] = std::move(ms);
    }
}

} // namespace

Result<ProfileParse> parse_profile(std::string_view text) {
    json doc =
        json::parse(text.begin(), text.end(), nullptr, /*allow_exceptions=*/false, /*ignore_comments=*/false);
    if (doc.is_discarded())
        return make_error(ErrorCode::invalid_argument, "profile is not valid JSON");
    if (!doc.is_object())
        return make_error(ErrorCode::invalid_argument, "profile must be a JSON object");
    const auto sv = doc.find("schema_version");
    if (sv == doc.end() || !sv->is_number_integer())
        return make_error(ErrorCode::invalid_argument, "profile has no integer schema_version");
    const auto version = sv->get<std::int64_t>();
    if (version > kProfileSchemaVersion)
        return make_error(ErrorCode::unsupported, "profile schema version " + std::to_string(version) +
                                                      " is newer than this build supports (" +
                                                      std::to_string(kProfileSchemaVersion) + ")");
    if (version < 1)
        return make_error(ErrorCode::invalid_argument, "invalid profile schema version");

    ProfileParse out;
    for (auto v = version; v < kProfileSchemaVersion; ++v) {
        kMigrations[v - 1](doc);
        out.migrations.push_back("migrated schema " + std::to_string(v) + " -> " + std::to_string(v + 1));
    }
    Parser ps(out.issues);
    Profile& p = out.profile;
    try {
        ps.unknown_keys(doc, "",
                        {"schema_version", "profile_name", "description", "experimental", "preservation",
                         "optimization", "resources", "codecs", "transforms", "deduplication", "dictionaries",
                         "solid", "verification", "format_rules", "format_rules_from"});
        ps.field(doc, "", "profile_name", p.name);
        ps.field(doc, "", "description", p.description);
        ps.field(doc, "", "experimental", p.experimental);
        ps.field(doc, "", "preservation", p.preservation);
        ps.field(doc, "", "format_rules_from", p.format_rules_from);
        if (const json* o = ps.object(doc, "", "optimization")) {
            ps.unknown_keys(*o, "optimization",
                            {"objective", "time_budget_seconds", "hard_time_limit", "target_archive_ratio",
                             "target_is_best_effort", "analysis_depth", "max_candidates", "weights",
                             "candidate_deadline_ms", "min_savings_percent", "max_concurrent_candidates",
                             "transform_guard", "fidelity"});
            std::string obj;
            ps.field(*o, "optimization", "objective", obj);
            if (!obj.empty()) {
                if (auto parsed = parse_objective(obj))
                    p.optimization.objective = *parsed;
                else
                    ps.error("optimization.objective", "unknown objective '" + obj + "'");
            }
            ps.field(*o, "optimization", "time_budget_seconds", p.optimization.time_budget_seconds);
            ps.field(*o, "optimization", "hard_time_limit", p.optimization.hard_time_limit);
            if (auto t = o->find("target_archive_ratio"); t != o->end() && !t->is_null()) {
                double r = 0;
                ps.field(*o, "optimization", "target_archive_ratio", r);
                p.optimization.target_archive_ratio = r;
            }
            ps.field(*o, "optimization", "target_is_best_effort", p.optimization.target_is_best_effort);
            ps.field(*o, "optimization", "analysis_depth", p.optimization.analysis_depth);
            ps.field(*o, "optimization", "max_candidates", p.optimization.max_candidates);
            if (const json* w = ps.object(*o, "optimization", "weights")) {
                auto& W = p.optimization.weights;
                ps.unknown_keys(*w, "optimization.weights",
                                {"size", "compression_speed", "decompression_speed", "memory"});
                ps.field(*w, "optimization.weights", "size", W.size);
                ps.field(*w, "optimization.weights", "compression_speed", W.compression_speed);
                ps.field(*w, "optimization.weights", "decompression_speed", W.decompression_speed);
                ps.field(*w, "optimization.weights", "memory", W.memory);
            }
            ps.field(*o, "optimization", "candidate_deadline_ms", p.optimization.candidate_deadline_ms);
            ps.field(*o, "optimization", "min_savings_percent", p.optimization.min_savings_percent);
            ps.field(*o, "optimization", "max_concurrent_candidates",
                     p.optimization.max_concurrent_candidates);
            ps.field(*o, "optimization", "transform_guard", p.optimization.transform_guard);
            std::string fid;
            ps.field(*o, "optimization", "fidelity", fid);
            if (!fid.empty()) {
                if (auto parsed = parse_fidelity(fid))
                    p.optimization.fidelity = *parsed;
                else
                    ps.error("optimization.fidelity", "unknown fidelity '" + fid + "' (bytes or content)");
            }
        }
        if (const json* o = ps.object(doc, "", "resources")) {
            ps.unknown_keys(*o, "resources",
                            {"max_memory_mib", "max_threads", "max_temp_storage_mib", "max_task_memory_mib",
                             "max_decode_memory_mib", "max_dictionary_mib", "max_nesting_depth",
                             "max_expansion_ratio", "max_expanded_mib", "item_deadline_seconds"});
            ps.field(*o, "resources", "max_memory_mib", p.resources.max_memory_mib);
            ps.field(*o, "resources", "max_threads", p.resources.max_threads);
            ps.field(*o, "resources", "max_temp_storage_mib", p.resources.max_temp_storage_mib);
            ps.field(*o, "resources", "max_task_memory_mib", p.resources.max_task_memory_mib);
            ps.field(*o, "resources", "max_decode_memory_mib", p.resources.max_decode_memory_mib);
            ps.field(*o, "resources", "max_dictionary_mib", p.resources.max_dictionary_mib);
            ps.field(*o, "resources", "max_nesting_depth", p.resources.max_nesting_depth);
            ps.field(*o, "resources", "max_expansion_ratio", p.resources.max_expansion_ratio);
            ps.field(*o, "resources", "max_expanded_mib", p.resources.max_expanded_mib);
            ps.field(*o, "resources", "item_deadline_seconds", p.resources.item_deadline_seconds);
        }
        if (const json* o = ps.object(doc, "", "codecs"))
            parse_method_settings(ps, *o, "codecs", p.codecs);
        if (const json* o = ps.object(doc, "", "transforms")) {
            for (auto it = o->begin(); it != o->end(); ++it) {
                if (!it->is_boolean())
                    ps.error("transforms." + it.key(), "expected true or false");
                else
                    p.transforms[it.key()] = it->get<bool>();
            }
        }
        if (const json* o = ps.object(doc, "", "deduplication")) {
            ps.unknown_keys(*o, "deduplication",
                            {"enabled", "chunking", "average_chunk_kib", "scope", "similarity_detection",
                             "similarity_threshold", "max_delta_depth"});
            ps.field(*o, "deduplication", "enabled", p.deduplication.enabled);
            ps.field(*o, "deduplication", "chunking", p.deduplication.chunking);
            ps.field(*o, "deduplication", "average_chunk_kib", p.deduplication.average_chunk_kib);
            ps.field(*o, "deduplication", "scope", p.deduplication.scope);
            ps.field(*o, "deduplication", "similarity_detection", p.deduplication.similarity_detection);
            ps.field(*o, "deduplication", "similarity_threshold", p.deduplication.similarity_threshold);
            ps.field(*o, "deduplication", "max_delta_depth", p.deduplication.max_delta_depth);
        }
        if (const json* o = ps.object(doc, "", "dictionaries")) {
            ps.unknown_keys(*o, "dictionaries", {"enabled", "size_kib", "training_effort"});
            ps.field(*o, "dictionaries", "enabled", p.dictionaries.enabled);
            ps.field(*o, "dictionaries", "size_kib", p.dictionaries.size_kib);
            ps.field(*o, "dictionaries", "training_effort", p.dictionaries.training_effort);
        }
        if (const json* o = ps.object(doc, "", "solid")) {
            ps.unknown_keys(*o, "solid", {"enabled", "block_mib", "group_by_type"});
            ps.field(*o, "solid", "enabled", p.solid.enabled);
            ps.field(*o, "solid", "block_mib", p.solid.block_mib);
            ps.field(*o, "solid", "group_by_type", p.solid.group_by_type);
        }
        if (const json* o = ps.object(doc, "", "verification")) {
            ps.unknown_keys(*o, "verification", {"post_write_archive_verification", "redundant_index"});
            ps.field(*o, "verification", "post_write_archive_verification",
                     p.verification.post_write_archive_verification);
            ps.field(*o, "verification", "redundant_index", p.verification.redundant_index);
        }
        if (auto fr = doc.find("format_rules"); fr != doc.end()) {
            if (!fr->is_array()) {
                ps.error("format_rules", "expected an array");
            } else {
                for (std::size_t i = 0; i < fr->size(); ++i) {
                    const json& r = (*fr)[i];
                    const std::string path = "format_rules[" + std::to_string(i) + "]";
                    if (!r.is_object()) {
                        ps.error(path, "expected an object");
                        continue;
                    }
                    ps.unknown_keys(r, path, {"pattern", "action", "priority"});
                    FormatRule rule;
                    ps.field(r, path, "pattern", rule.pattern);
                    ps.field(r, path, "action", rule.action);
                    std::int64_t priority = 0;
                    ps.field(r, path, "priority", priority);
                    if (priority < -kMaxRulePriority || priority > kMaxRulePriority)
                        ps.error(path + ".priority", std::format("expected -{0}..{0}", kMaxRulePriority));
                    else
                        rule.priority = static_cast<std::int32_t>(priority);
                    p.format_rules.push_back(std::move(rule));
                }
            }
        }
    } catch (const json::exception& e) {
        return make_error(ErrorCode::invalid_argument, std::string("profile: ") + e.what());
    }
    return out;
}

std::string profile_to_json(const Profile& p) {
    json j = json::object();
    j["schema_version"] = kProfileSchemaVersion;
    j["profile_name"] = p.name;
    if (!p.description.empty())
        j["description"] = p.description;
    j["experimental"] = p.experimental;
    j["preservation"] = p.preservation;
    json o = json::object();
    o["objective"] = std::string(objective_name(p.optimization.objective));
    o["time_budget_seconds"] = p.optimization.time_budget_seconds;
    o["hard_time_limit"] = p.optimization.hard_time_limit;
    o["target_archive_ratio"] =
        p.optimization.target_archive_ratio ? json(*p.optimization.target_archive_ratio) : json();
    o["target_is_best_effort"] = p.optimization.target_is_best_effort;
    o["analysis_depth"] = p.optimization.analysis_depth;
    o["max_candidates"] = p.optimization.max_candidates;
    const auto& W = p.optimization.weights;
    o["weights"] = {{"size", W.size},
                    {"compression_speed", W.compression_speed},
                    {"decompression_speed", W.decompression_speed},
                    {"memory", W.memory}};
    o["candidate_deadline_ms"] = p.optimization.candidate_deadline_ms;
    o["min_savings_percent"] = p.optimization.min_savings_percent;
    o["max_concurrent_candidates"] = p.optimization.max_concurrent_candidates;
    o["transform_guard"] = p.optimization.transform_guard;
    o["fidelity"] = std::string(fidelity_name(p.optimization.fidelity));
    j["optimization"] = std::move(o);
    j["resources"] = {{"max_memory_mib", p.resources.max_memory_mib},
                      {"max_threads", p.resources.max_threads},
                      {"max_temp_storage_mib", p.resources.max_temp_storage_mib},
                      {"max_task_memory_mib", p.resources.max_task_memory_mib},
                      {"max_decode_memory_mib", p.resources.max_decode_memory_mib},
                      {"max_dictionary_mib", p.resources.max_dictionary_mib},
                      {"max_nesting_depth", p.resources.max_nesting_depth},
                      {"max_expansion_ratio", p.resources.max_expansion_ratio},
                      {"max_expanded_mib", p.resources.max_expanded_mib},
                      {"item_deadline_seconds", p.resources.item_deadline_seconds}};
    json c = json::object();
    for (const auto& [k, ms] : p.codecs) {
        json m = json::object();
        m["enabled"] = ms.enabled;
        for (const auto& [pk, pv] : ms.params)
            m[pk] = pv;
        c[k] = std::move(m);
    }
    j["codecs"] = std::move(c);
    json t = json::object();
    for (const auto& [k, v] : p.transforms)
        t[k] = v;
    j["transforms"] = std::move(t);
    j["deduplication"] = {{"enabled", p.deduplication.enabled},
                          {"chunking", p.deduplication.chunking},
                          {"average_chunk_kib", p.deduplication.average_chunk_kib},
                          {"scope", p.deduplication.scope},
                          {"similarity_detection", p.deduplication.similarity_detection},
                          {"similarity_threshold", p.deduplication.similarity_threshold},
                          {"max_delta_depth", p.deduplication.max_delta_depth}};
    j["dictionaries"] = {{"enabled", p.dictionaries.enabled},
                         {"size_kib", p.dictionaries.size_kib},
                         {"training_effort", p.dictionaries.training_effort}};
    j["solid"] = {{"enabled", p.solid.enabled},
                  {"block_mib", p.solid.block_mib},
                  {"group_by_type", p.solid.group_by_type}};
    j["verification"] = {{"post_write_archive_verification", p.verification.post_write_archive_verification},
                         {"redundant_index", p.verification.redundant_index}};
    json rules = json::array();
    for (const auto& r : p.format_rules) {
        json rule = {{"pattern", r.pattern}, {"action", r.action}};
        if (r.priority)
            rule["priority"] = r.priority;
        rules.push_back(std::move(rule));
    }
    j["format_rules"] = std::move(rules);
    if (!p.format_rules_from.empty())
        j["format_rules_from"] = p.format_rules_from;
    return j.dump(2) + "\n";
}

std::vector<ProfileDifference> diff_profiles(const Profile& a, const Profile& b) {
    const nlohmann::json fa = nlohmann::json::parse(profile_to_json(a)).flatten();
    const nlohmann::json fb = nlohmann::json::parse(profile_to_json(b)).flatten();
    std::set<std::string> keys;
    for (const auto& [k, v] : fa.items())
        keys.insert(k);
    for (const auto& [k, v] : fb.items())
        keys.insert(k);
    std::vector<ProfileDifference> out;
    for (const auto& k : keys) {
        const bool ia = fa.contains(k), ib = fb.contains(k);
        if (ia && ib && fa[k] == fb[k])
            continue;
        std::string path = k.substr(1);
        std::replace(path.begin(), path.end(), '/', '.');
        out.push_back({std::move(path), ia ? fa[k].dump() : "absent", ib ? fb[k].dump() : "absent"});
    }
    return out;
}

bool has_errors(const std::vector<Issue>& issues) noexcept {
    return std::any_of(issues.begin(), issues.end(),
                       [](const Issue& i) { return i.severity == Severity::error; });
}

std::string format_issues(const std::vector<Issue>& issues) {
    std::string s;
    for (const auto& i : issues) {
        s += i.severity == Severity::error ? "error: " : "warning: ";
        if (!i.path.empty())
            s += i.path + ": ";
        s += i.message + "\n";
    }
    return s;
}

std::vector<Issue> validate_profile(const Profile& p) {
    std::vector<Issue> out;
    auto err = [&](std::string path, std::string msg) {
        out.push_back({Severity::error, std::move(path), std::move(msg)});
    };
    auto warn = [&](std::string path, std::string msg) {
        out.push_back({Severity::warning, std::move(path), std::move(msg)});
    };
    const auto& reg = Registry::instance();

    if (p.name.empty())
        err("profile_name", "a profile needs a name");
    if (!unicode::is_valid_utf8(p.name))
        err("profile_name", "must be UTF-8 text");
    if (p.optimization.analysis_depth > 3)
        err("optimization.analysis_depth", "must be between 0 and 3");
    if (p.optimization.max_candidates == 0 || p.optimization.max_candidates > 64)
        err("optimization.max_candidates", "must be between 1 and 64");
    if (p.optimization.hard_time_limit && p.optimization.time_budget_seconds == 0)
        err("optimization.hard_time_limit", "a hard time limit needs a non-zero time_budget_seconds");
    if (p.optimization.target_archive_ratio &&
        !(*p.optimization.target_archive_ratio > 0.0 && *p.optimization.target_archive_ratio <= 1.0))
        err("optimization.target_archive_ratio", "must be greater than 0 and at most 1");
    if (p.resources.max_threads > 1024)
        err("resources.max_threads", "must be at most 1024");
    if (p.resources.max_memory_mib != 0 && p.resources.max_memory_mib < 64)
        err("resources.max_memory_mib", "must be 0 (automatic) or at least 64");
    const auto& W = p.optimization.weights;
    if (W.size > 100 || W.compression_speed > 100 || W.decompression_speed > 100 || W.memory > 100)
        err("optimization.weights", "each weight must be between 0 and 100");
    if (p.optimization.objective == Objective::custom &&
        W.size + W.compression_speed + W.decompression_speed + W.memory == 0)
        err("optimization.weights", "the custom objective needs at least one non-zero weight");
    if (p.optimization.objective == Objective::constrained_size && !p.optimization.target_archive_ratio)
        err("optimization.objective", "constrained_size_fastest needs target_archive_ratio");
    if (p.optimization.min_savings_percent > 99)
        err("optimization.min_savings_percent", "must be between 0 and 99");
    if (p.optimization.max_concurrent_candidates < 1 || p.optimization.max_concurrent_candidates > 16)
        err("optimization.max_concurrent_candidates", "must be between 1 and 16");
    if (p.optimization.candidate_deadline_ms > 3600000)
        err("optimization.candidate_deadline_ms", "must be at most 3600000 (one hour)");
    if (p.resources.max_task_memory_mib != 0 && p.resources.max_task_memory_mib < 16)
        err("resources.max_task_memory_mib", "must be 0 (automatic) or at least 16");
    if (p.resources.max_memory_mib != 0 && p.resources.max_task_memory_mib > p.resources.max_memory_mib)
        err("resources.max_task_memory_mib", "exceeds resources.max_memory_mib");
    if (p.resources.max_decode_memory_mib != 0 && p.resources.max_decode_memory_mib < 8)
        err("resources.max_decode_memory_mib", "must be 0 (unlimited) or at least 8");
    const std::uint64_t min_decode_mib = p.solid.enabled ? p.solid.block_mib : 1;
    if (p.resources.max_decode_memory_mib != 0 && p.resources.max_decode_memory_mib < min_decode_mib)
        err("resources.max_decode_memory_mib",
            "smaller than solid.block_mib (" + std::to_string(min_decode_mib) +
                " MiB); raise resources.max_decode_memory_mib or lower solid.block_mib");
    // Decomposition limits stay within what a reader with default limits can
    // reconstruct (2 GiB held at once, archive nesting at most 32).
    if (p.resources.max_nesting_depth > 16)
        err("resources.max_nesting_depth", "must be between 0 and 16");
    if (p.resources.max_expansion_ratio < 1 || p.resources.max_expansion_ratio > 1024)
        err("resources.max_expansion_ratio", "must be between 1 and 1024");
    if (p.resources.max_expanded_mib < 16 || p.resources.max_expanded_mib > 2048)
        err("resources.max_expanded_mib", "must be between 16 and 2048");
    if (p.resources.item_deadline_seconds > 86400)
        err("resources.item_deadline_seconds", "must be at most 86400 (one day)");
    // A block task holds the raw block, the encoded copy, and a decode check.
    if (p.resources.max_task_memory_mib != 0 && p.solid.enabled &&
        3ull * p.solid.block_mib > p.resources.max_task_memory_mib)
        err("resources.max_task_memory_mib", "smaller than three solid blocks (" +
                                                 std::to_string(3ull * p.solid.block_mib) +
                                                 " MiB); lower solid.block_mib or raise the limit");
    // Extreme but valid configurations get warnings.
    if (p.resources.max_threads > 256)
        warn("resources.max_threads", "more than 256 threads is capped at 256");
    if (p.solid.block_mib > 1024)
        warn("solid.block_mib", "blocks above 1 GiB need several GiB of memory per task");
    if (p.optimization.analysis_depth == 3 && p.optimization.max_candidates > 8)
        warn("optimization.max_candidates",
             "exhaustive analysis with many candidates multiplies compression time");
    if (p.optimization.min_savings_percent >= 50)
        warn("optimization.min_savings_percent", "most data will be stored uncompressed at this threshold");
    if (p.optimization.candidate_deadline_ms != 0 && p.optimization.candidate_deadline_ms < 100)
        warn("optimization.candidate_deadline_ms", "below 100 ms most blocks get only the first candidate");
    if (p.deduplication.chunking != "fastcdc" && p.deduplication.chunking != "fixed" &&
        p.deduplication.chunking != "whole-file")
        err("deduplication.chunking",
            "unknown chunking method '" + p.deduplication.chunking + "' (fastcdc, fixed, whole-file)");
    if (p.deduplication.average_chunk_kib < 4 || p.deduplication.average_chunk_kib > 4096)
        err("deduplication.average_chunk_kib", "must be between 4 and 4096");
    if (p.deduplication.scope != "archive" && p.deduplication.scope != "group" &&
        p.deduplication.scope != "file")
        err("deduplication.scope", "unknown scope '" + p.deduplication.scope + "' (archive, group, file)");
    if (p.deduplication.similarity_threshold < 1 || p.deduplication.similarity_threshold > 100)
        err("deduplication.similarity_threshold", "must be between 1 and 100 (percent)");
    if (p.deduplication.max_delta_depth < 1 || p.deduplication.max_delta_depth > 8)
        err("deduplication.max_delta_depth", "must be between 1 and 8");
    if (p.dictionaries.size_kib < 4 || p.dictionaries.size_kib > 1024)
        err("dictionaries.size_kib", "must be between 4 and 1024");
    if (p.dictionaries.training_effort < 1 || p.dictionaries.training_effort > 3)
        err("dictionaries.training_effort", "must be 1 (fast), 2 (normal), or 3 (thorough)");
    if (p.solid.block_mib < 1 || p.solid.block_mib > 4095)
        err("solid.block_mib", "must be between 1 and 4095");

    std::size_t enabled_codecs = 0;
    for (const auto& [key, ms] : p.codecs) {
        const std::string path = "codecs." + key;
        const MethodEntry* e = reg.find(key);
        if (!e || e->info.kind == MethodKind::transform) {
            err(path, "unsupported algorithm '" + key + "'");
            continue;
        }
        if (e->availability != Availability::available) {
            if (ms.enabled)
                err(path,
                    "'" + key + "' is not available in this build: " + std::string(e->unavailable_reason));
            else
                warn(path, "'" + key + "' is not available in this build");
            continue;
        }
        if (ms.enabled && e->info.kind == MethodKind::codec)
            ++enabled_codecs;
        if (ms.enabled && e->info.tier == Tier::experimental && !p.experimental)
            err(path, "'" + key + "' is experimental; set \"experimental\": true to label the profile");
        if (ms.enabled && p.preservation && !e->info.stable_public_format)
            err(path, "'" + key + "' is not a stable public format and conflicts with \"preservation\"");
        for (const auto& [pk, pv] : ms.params) {
            const auto idx = param_index(e->info, pk);
            if (!idx) {
                err(std::format("{}.{}", path, pk), "unknown parameter for '" + key + "'");
                continue;
            }
            const ParamSpec& spec = e->info.params[*idx];
            if (pv < spec.min || pv > spec.max)
                err(std::format("{}.{}", path, pk), "value " + std::to_string(pv) + " outside " +
                                                        std::to_string(spec.min) + ".." +
                                                        std::to_string(spec.max));
        }
        if (ms.enabled && e->block)
            if (auto s = e->block->check_params(effective_params(p, key)); !s)
                err(path, s.error().message);
    }
    if (!p.codecs.empty() && enabled_codecs == 0)
        warn("codecs", "no codec is enabled; data will be stored uncompressed");
    for (const auto& [key, on] : p.transforms) {
        const std::string path = "transforms." + key;
        const MethodEntry* e = reg.find(key);
        if (!e || e->info.kind != MethodKind::transform) {
            err(path, "unsupported transformation '" + key + "'");
            continue;
        }
        if (e->availability != Availability::available) {
            if (on)
                err(path,
                    "'" + key + "' is not available in this build: " + std::string(e->unavailable_reason));
            else
                warn(path, "'" + key + "' is not available in this build");
            continue;
        }
        if (on && e->info.tier == Tier::experimental && !p.experimental)
            err(path, "'" + key + "' is experimental; set \"experimental\": true to label the profile");
        if (on && p.preservation && !e->info.stable_public_format)
            err(path, "'" + key + "' conflicts with \"preservation\"");
    }
    for (std::size_t i = 0; i < p.format_rules.size(); ++i) {
        const auto& r = p.format_rules[i];
        const std::string path = "format_rules[" + std::to_string(i) + "]";
        if (r.pattern.empty())
            err(path + ".pattern", "empty pattern");
        for (const std::string_view kind : {"path:", "dir:", "type:", "mime:"})
            if (r.pattern.starts_with(kind) && r.pattern.size() == kind.size())
                err(path + ".pattern", "empty pattern after '" + std::string(kind) + "'");
        if (r.action == "exclude" || r.action == "include") {
            // Exclusion is decided while the inputs are scanned, before any content is read.
            if (r.pattern.starts_with("type:") || r.pattern.starts_with("mime:"))
                err(path + ".action", "'" + r.action +
                                          "' rules match names, paths, and directories; the content type "
                                          "is known only after a file is read");
            continue;
        }
        if (r.action.starts_with("depth:")) {
            const std::string n = r.action.substr(6);
            if (n.empty() || n.size() > 2 ||
                !std::all_of(n.begin(), n.end(), [](char c) { return c >= '0' && c <= '9'; }))
                err(path + ".action", "expected depth:<levels>, 0-99");
            continue;
        }
        if (r.action.starts_with("solid:")) {
            if (r.action.size() == 6)
                err(path + ".action", "expected solid:<group name>");
            continue;
        }
        if (r.action == "auto" || r.action == "store" || r.action == "no_transforms")
            continue;
        if (r.action.starts_with("codec:")) {
            const std::string key = r.action.substr(6);
            const MethodEntry* e = reg.find(key);
            if (!e || e->info.kind != MethodKind::codec || e->availability != Availability::available)
                err(path + ".action", "codec '" + key + "' is not available in this build");
            else if (p.preservation && !e->info.stable_public_format)
                err(path + ".action", "codec '" + key + "' conflicts with \"preservation\"");
            else if (auto it = p.codecs.find(key); it != p.codecs.end() && !it->second.enabled)
                err(path + ".action", "rule selects codec '" + key + "' which the profile disables");
            continue;
        }
        err(path + ".action",
            "unknown action '" + r.action +
                "' (exclude, include, auto, store, codec:<name>, no_transforms, depth:<n>, solid:<name>)");
    }
    return out;
}

Status inherit_format_rules(Profile& p, const ProfileLookup& find) {
    std::vector<std::string> seen{p.name};
    for (std::string base = p.format_rules_from; !base.empty();) {
        if (std::find(seen.begin(), seen.end(), base) != seen.end())
            return make_error(ErrorCode::invalid_argument,
                              "format rule inheritance cycle through profile '" + base + "'");
        seen.push_back(base);
        const auto b = find(base);
        if (!b)
            return make_error(ErrorCode::not_found,
                              "format_rules_from names an unknown profile '" + base + "'");
        for (auto r : b->format_rules) {
            if (r.inherited_from.empty())
                r.inherited_from = base;
            p.format_rules.push_back(std::move(r));
        }
        base = b->format_rules_from;
    }
    return {};
}

namespace {

struct BuiltinCodec {
    std::string_view key;
    std::string_view param;
    std::int64_t value;
};

Profile materialize(std::string name, std::string description, Objective obj, std::uint32_t depth,
                    std::initializer_list<BuiltinCodec> codecs, bool transforms_on, bool preservation,
                    std::uint32_t solid_mib, bool dedup) {
    Profile p;
    p.name = std::move(name);
    p.description = std::move(description);
    p.builtin = true;
    p.preservation = preservation;
    p.optimization.objective = obj;
    p.optimization.analysis_depth = depth;
    p.optimization.max_candidates = depth >= 3 ? 16 : depth == 2 ? 8 : depth == 1 ? 4 : 1;
    p.solid.block_mib = solid_mib;
    p.deduplication.enabled = dedup;
    const auto& reg = Registry::instance();
    std::set<std::string_view> listed;
    for (const auto& c : codecs) {
        const MethodEntry* e = reg.find(c.key);
        listed.insert(c.key);
        if (!e || e->availability != Availability::available)
            continue;
        if (preservation && !e->info.stable_public_format)
            continue;
        if (e->info.tier == Tier::experimental)
            continue;
        MethodSetting ms;
        if (!c.param.empty()) {
            if (const auto idx = param_index(e->info, c.param)) {
                const auto& spec = e->info.params[*idx];
                ms.params[std::string(c.param)] = std::clamp(c.value, spec.min, spec.max);
            }
        }
        p.codecs[std::string(c.key)] = std::move(ms);
    }
    // Every other available codec/filter is listed as disabled so the profile
    // states its choices explicitly.
    for (const auto& e : reg.methods()) {
        if (e.availability != Availability::available)
            continue;
        if (e.info.kind == MethodKind::transform) {
            const bool on = transforms_on && e.info.tier != Tier::experimental &&
                            (!preservation || e.info.stable_public_format);
            p.transforms[std::string(e.info.key)] = on;
            continue;
        }
        if (e.info.kind == MethodKind::filter) {
            const bool on = transforms_on && e.info.tier != Tier::experimental &&
                            (!preservation || e.info.stable_public_format);
            if (!p.codecs.contains(std::string(e.info.key)))
                p.codecs[std::string(e.info.key)] = {on, {}};
            continue;
        }
        if (!listed.contains(e.info.key) && e.info.key != "store")
            p.codecs[std::string(e.info.key)] = {false, {}};
    }
    p.codecs["store"] = {true, {}};
    return p;
}

} // namespace

std::vector<Profile> builtin_profiles() {
    std::vector<Profile> v;
    v.push_back(materialize("Quick",
                            "Prioritizes speed: light analysis, fast codecs, no expensive transformations.",
                            Objective::maximize_speed, 0, {{"zstd", "level", 3}}, false, false, 64, true));
    // A third smaller and more than with LZ4, which stays a setting here and in
    // Fast Extraction (D-0115).
    v.back().codecs["zstd"].params["long"] = 1;
    v.back().codecs["lz4"] = {false, {{"level", 1}}};
    v.back().deduplication.chunking = "whole-file";
    v.push_back(materialize(
        "Balanced", "Moderate analysis, adaptive selection, deduplication, efficient general-purpose codecs.",
        Objective::balanced, 1, {{"zstd", "level", 9}, {"lzma2", "preset", 6}, {"lz4", "level", 1}}, true,
        false, 32, true));
    // BCJ2's call and jump streams suit the LZMA-family and BWT codecs of
    // Maximum and Extreme; with Balanced's zstd it changed the size of the
    // measured executables by -0.6% to +0.5%, so Balanced keeps the bcj-x86
    // filter alone (D-0056).
    v.back().transforms["bcj2-x86"] = false;
    v.back().transforms["jpeg-jxl"] = false;
    // 3% smaller than wav-flac, but creation takes twice as long and extraction
    // 1.9 times (D-0099).
    v.back().transforms["wav-takx"] = false;
    // Minutes for the search and for extraction, and 5% of an xz file at best (D-0111).
    v.back().transforms["xz-rebuild"] = false;
    // A window as large as the block: level 9 alone picks 4 MiB for a 32 MiB
    // block. 2^27 is the largest window a zstd decoder accepts by default
    // (D-0076).
    v.back().codecs["zstd"].params["window_log"] = 27;
    v.push_back(materialize("Maximum", "Explores reversible transformations, strong codecs, and high levels.",
                            Objective::minimize_size, 2,
                            {{"lzma2", "preset", 9}, {"bsc", "", 0}, {"ppmd", "order", 8}}, true, false, 64,
                            true));
    // 7-Zip's encoder alone: liblzma's made no block smaller (D-0113).
    v.back().codecs["lzma2"].params["extreme"] = 1;
    v.back().codecs["lzma2"].params["encoder"] = 1;
    // Similar streams in earlier blocks are delta-coded, by zstd, which is off
    // for everything else like Brotli: both take longer than the rest together
    // and make only mail 6% smaller (D-0113). Within a block the long codec
    // histories cover the full 64 MiB solid block (D-0036, D-0086).
    v.back().codecs["zstd"] = {false, {{"level", 19}, {"window_log", 26}}};
    v.back().codecs["brotli"] = {false, {{"quality", 11}, {"lgwin", 26}}};
    v.back().codecs["ppmd"].params["memory_mib"] = 64;
    v.back().deduplication.similarity_detection = true;
    v.back().transforms["xz-rebuild"] = false; // as at Balanced: 60 KB for each second of extraction
    v.push_back(materialize(
        "Extreme",
        "Permits much higher processing cost: specialized high-ratio codecs within resource budgets.",
        Objective::minimize_size, 3,
        {{"zstd", "level", 22},
         {"lzma2", "preset", 9},
         {"lzma", "preset", 9},
         {"brotli", "quality", 11},
         {"bsc", "", 0},
         {"ppmd", "order", 16},
         {"zpaq", "level", 5}},
        true, false, 256, true));
    // Match windows cover the full 256 MiB solid block (preset 9 defaults to
    // 64 MiB and zstd level 22 to 128 MiB; D-0082, D-0086).
    v.back().codecs["lzma2"].params["dict_log"] = 28;
    v.back().codecs["lzma"].params["dict_log"] = 28;
    v.back().codecs["zstd"].params["window_log"] = 28;
    v.back().codecs["brotli"].params["lgwin"] = 28;
    v.back().codecs["ppmd"].params["memory_mib"] = 256;
    v.back().deduplication.similarity_detection = true;
    v.push_back(materialize(
        "Archive Preservation",
        "Long-term decode compatibility: only stable, publicly specified formats with independent "
        "decoders; conservative choices; full verification.",
        Objective::balanced, 1,
        {{"zstd", "level", 15}, {"lzma2", "preset", 6}, {"deflate", "level", 9}, {"brotli", "quality", 9}},
        false, true, 16, true));
    v.push_back(materialize("Fast Extraction",
                            "Rapid decompression, short dependency chains, and efficient random access.",
                            Objective::fast_extraction, 1, {{"zstd", "level", 12}}, false, false, 4, true));
    v.back().codecs["lz4"] = {false, {{"level", 9}}};
    v.back().deduplication.chunking = "whole-file";
    Profile custom = v[1];
    custom.name = "Custom";
    custom.description = "Starting point for a user-defined profile; every eligible feature is configurable.";
    v.push_back(std::move(custom));
    return v;
}

std::optional<Profile> find_builtin(std::string_view name) {
    for (auto& p : builtin_profiles()) {
        std::string a(name), b(p.name);
        auto lower = [](std::string s) {
            for (auto& ch : s)
                ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
            std::replace(s.begin(), s.end(), ' ', '-');
            return s;
        };
        if (lower(a) == lower(b))
            return p;
    }
    return std::nullopt;
}

namespace {
// `p` with the switch and all parameters of every method. A profile may leave out what has its default value.
Profile spelled_out(const Profile& p) {
    Profile q = p;
    for (const MethodEntry& m : Registry::instance().methods()) {
        const std::string key(m.info.key);
        const bool enabled = method_enabled(p, key);
        if (m.info.kind == MethodKind::transform) {
            q.transforms[key] = enabled;
            continue;
        }
        auto& settings = q.codecs[key];
        settings.enabled = enabled;
        const auto values = effective_params(p, key);
        for (std::size_t i = 0; i < values.size(); ++i)
            settings.params[std::string(m.info.params[i].key)] = values[i];
    }
    return q;
}
} // namespace

std::string same_as_builtin(const Profile& p) {
    const Profile all = spelled_out(p);
    for (const Profile& b : builtin_profiles()) {
        Profile q = all;
        q.name = b.name;
        q.description = b.description;
        q.resources.max_threads = b.resources.max_threads;
        q.resources.max_memory_mib = b.resources.max_memory_mib;
        q.resources.max_temp_storage_mib = b.resources.max_temp_storage_mib;
        q.resources.max_task_memory_mib = b.resources.max_task_memory_mib;
        q.verification = b.verification;
        if (diff_profiles(q, spelled_out(b)).empty())
            return b.name;
    }
    return {};
}

std::vector<std::int64_t> effective_params(const Profile& p, std::string_view key) {
    const MethodEntry* e = Registry::instance().find(key);
    if (!e)
        return {};
    auto v = default_params(e->info);
    if (auto it = p.codecs.find(std::string(key)); it != p.codecs.end())
        for (const auto& [pk, pv] : it->second.params)
            if (const auto idx = param_index(e->info, pk))
                v[*idx] = pv;
    return v;
}

Status select_single_codec(Profile& p, std::string_view key, std::span<const std::int64_t> params) {
    const auto& reg = Registry::instance();
    const MethodEntry* chosen = nullptr;
    if (key != "store") {
        chosen = reg.find(key);
        if (!chosen || !chosen->block || chosen->info.kind != MethodKind::codec)
            return make_error(ErrorCode::invalid_argument, "unknown codec '" + std::string(key) + "'");
        if (chosen->availability != Availability::available)
            return make_error(ErrorCode::unsupported,
                              "codec '" + std::string(key) + "' is not available in this build");
    }
    // The codec is used alone: other codecs and every block filter are off.
    for (const auto& m : reg.methods())
        if (m.block && m.info.key != "store" && m.availability == Availability::available &&
            (m.info.kind == MethodKind::codec || m.info.kind == MethodKind::filter))
            p.codecs[std::string(m.info.key)].enabled = chosen && m.info.key == key;
    if (!chosen)
        for (auto& [k, on] : p.transforms)
            on = false;
    if (!params.empty()) {
        if (!chosen || params.size() > chosen->info.params.size())
            return make_error(ErrorCode::invalid_argument,
                              "too many parameters for codec '" + std::string(key) + "'");
        auto& dst = p.codecs[std::string(key)].params;
        for (std::size_t i = 0; i < params.size(); ++i)
            dst[std::string(chosen->info.params[i].key)] = params[i];
    }
    return {};
}

bool method_enabled(const Profile& p, std::string_view key) {
    if (key == "store")
        return true;
    if (auto it = p.codecs.find(std::string(key)); it != p.codecs.end())
        return it->second.enabled;
    if (auto it = p.transforms.find(std::string(key)); it != p.transforms.end())
        return it->second;
    return false;
}

} // namespace packer::config
