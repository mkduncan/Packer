#include "engine/report_json.hpp"

#include "core/unicode.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <nlohmann/json.hpp>
#include <regex>
#include <unordered_map>

namespace packer::engine {
namespace {

using nlohmann::json;

std::string dump(const json& j) {
    return j.dump(2) + "\n";
}

json issues_json(const std::vector<ItemIssue>& v) {
    json arr = json::array();
    for (const auto& i : v)
        arr.push_back({{"path", i.path}, {"message", i.message}, {"skipped", i.skipped}});
    return arr;
}

json candidate_json(const CandidateResult& c) {
    json j = {{"method", c.method},
              {"stage", c.stage},
              {"stored_cost", c.stored_cost},
              {"stored_cost_measured", c.measured},
              {"decode_memory", c.decode_memory},
              {"modeled_encode_seconds", c.encode_seconds},
              {"modeled_decode_seconds", c.decode_seconds},
              {"score", c.score}};
    if (!c.note.empty())
        j["note"] = c.note;
    if (c.sample_in) {
        j["sample_bytes"] = c.sample_in;
        j["sample_compressed_bytes"] = c.sample_out;
    }
    if (c.payload)
        j["payload_bytes"] = c.payload;
    return j;
}

json decision_json(const BlockDecision& d) {
    json cands = json::array();
    for (const auto& c : d.candidates)
        cands.push_back(candidate_json(c));
    json j = {{"block", d.block},
              {"raw_size", d.raw_size},
              {"lane", d.lane},
              {"content", d.content},
              {"entropy", d.entropy},
              {"chosen", d.chosen},
              {"stored_cost", d.stored_cost},
              {"reason", d.reason},
              {"candidates", std::move(cands)}};
    if (!d.setting.empty())
        j["setting"] = d.setting;
    return j;
}

json classification_json(const analysis::Classification& c) {
    json j = {{"format", c.format},
              {"description", c.description},
              {"mime", c.mime},
              {"category", analysis::category_name(c.category)},
              {"confidence", analysis::confidence_name(c.confidence)},
              {"evidence", c.evidence},
              {"existing_compression", c.existing_compression},
              {"entropy", c.entropy},
              {"inspected_bytes", c.inspected_bytes},
              {"compressibility", analysis::compressibility_name(c.compressibility)},
              {"heuristic_ratio", c.estimated_ratio},
              {"recommended_transforms", c.recommended_transforms},
              {"candidate_codecs", c.candidate_codecs},
              {"risk", analysis::risk_name(c.risk)},
              {"extension_mismatch", c.extension_mismatch}};
    if (!c.structure.empty())
        j["structure"] = c.structure;
    if (!c.risk_reason.empty())
        j["risk_reason"] = c.risk_reason;
    return j;
}

json estimate_json(const Estimate& e) {
    json lanes = json::array();
    for (const auto& l : e.lanes)
        lanes.push_back({{"lane", l.lane},
                         {"bytes", l.bytes},
                         {"sampled_bytes", l.sampled_bytes},
                         {"samples", l.samples},
                         {"sample_block_bytes", l.sample_block},
                         {"ratio", l.ratio},
                         {"ratio_low", l.ratio_low},
                         {"ratio_high", l.ratio_high},
                         {"measured", l.measured},
                         {"exact", l.exact}});
    json methods = json::array();
    for (const auto& [m, b] : e.methods)
        methods.push_back({{"method", m}, {"sampled_bytes", b}});
    json ds = json::array();
    for (const auto& d : e.sample_decisions)
        ds.push_back(decision_json(d));
    json j = {{"profile", e.profile},
              {"objective", e.objective},
              {"codecs", e.codecs},
              {"input_bytes", e.input_bytes},
              {"sampled_bytes", e.sampled_bytes},
              {"archive_bytes_low", e.size_low},
              {"archive_bytes_expected", e.size_expected},
              {"archive_bytes_high", e.size_high},
              {"confidence", e.confidence},
              {"basis", e.basis},
              {"compress_seconds", e.compress_seconds},
              {"extract_seconds", e.extract_seconds},
              {"time_basis", e.time_basis},
              {"peak_memory_bytes", e.peak_memory},
              {"temp_storage_bytes", e.temp_storage},
              {"max_decode_memory_bytes", e.max_decode_memory},
              {"lanes", std::move(lanes)},
              {"methods", std::move(methods)},
              {"sample_decisions", std::move(ds)},
              {"guarantee", false}};
    if (e.target)
        j["target"] = *e.target;
    return j;
}

} // namespace

std::string path_text(const std::filesystem::path& p) {
#if defined(_WIN32)
    return unicode::to_display_utf8(unicode::wide_to_wtf8(p.native()));
#else
    return unicode::to_display_utf8(p.native());
#endif
}

namespace {

json leftovers_json(const std::vector<fs::Leftover>& v) {
    json arr = json::array();
    for (const auto& l : v)
        arr.push_back({{"path", path_text(l.path)}, {"removed", l.removed}, {"reason", l.reason}});
    return arr;
}

} // namespace

std::string method_list(const std::vector<archive::MethodRef>& v) {
    std::string s;
    for (const auto& m : v) {
        const auto* e = Registry::instance().find(m.id);
        if (!s.empty())
            s += ", ";
        s += std::format("{} v{}", e ? std::string(e->info.key) : std::to_string(m.id), m.version);
    }
    return s;
}

static json exclusions_json(const std::vector<fs::ScanExclusion>& v) {
    json a = json::array();
    for (const auto& x : v)
        a.push_back({{"path", x.path}, {"rule", x.reason}, {"directory", x.directory}});
    return a;
}

std::string create_report_json(const CreateReport& rep, std::string_view profile) {
    const double ratio =
        rep.input_bytes ? static_cast<double>(rep.archive_bytes) / static_cast<double>(rep.input_bytes) : 0.0;
    json j = {{"archive", path_text(rep.archive)},
              {"profile", profile},
              {"files", rep.files},
              {"directories", rep.directories},
              {"links", rep.links},
              {"hardlinks", rep.hardlinks},
              {"specials", rep.specials},
              {"input_bytes", rep.input_bytes},
              {"archive_bytes", rep.archive_bytes},
              {"encryption_overhead_bytes", rep.encryption_overhead_bytes},
              {"recovery_bytes", rep.recovery_bytes},
              {"reencoded_files", rep.reencoded_files},
              {"ratio", ratio},
              {"blocks", rep.blocks},
              {"stored_blocks", rep.stored_blocks},
              {"methods", rep.methods},
              {"post_write_verified", rep.post_write_verified},
              {"seconds", rep.seconds},
              {"objective", rep.objective},
              {"notes", rep.notes},
              {"issues", issues_json(rep.issues)},
              {"leftovers", leftovers_json(rep.leftovers)},
              {"excluded", exclusions_json(rep.excluded)}};
    if (rep.target_ratio) {
        j["target_ratio"] = *rep.target_ratio;
        j["target_met"] = rep.target_met;
    }
    json ds = json::array();
    for (const auto& d : rep.decisions)
        ds.push_back(decision_json(d));
    j["decisions"] = std::move(ds);
    json ts = json::array();
    for (const auto& t : rep.transforms)
        ts.push_back({{"item", t.item},
                      {"part", t.part},
                      {"depth", t.depth},
                      {"method", t.method},
                      {"applied", t.applied},
                      {"note", t.note}});
    j["transforms"] = std::move(ts);
    json skipped = json::array();
    for (const auto& s : rep.skipped_candidates) {
        json entry = {{"kind", s.kind}, {"candidate", s.candidate}, {"reason", s.reason}};
        if (!s.cap.empty())
            entry["cap"] = s.cap;
        if (s.block)
            entry["block"] = *s.block;
        if (!s.item.empty())
            entry["item"] = s.item;
        skipped.push_back(std::move(entry));
    }
    j["skipped_candidates"] = std::move(skipped);
    j["deduplication"] = {{"strategy", rep.dedup.strategy},
                          {"duplicate_chunks", rep.dedup.duplicate_chunks},
                          {"duplicate_chunk_bytes", rep.dedup.duplicate_chunk_bytes},
                          {"shared_streams", rep.dedup.shared_streams},
                          {"shared_stream_bytes", rep.dedup.shared_stream_bytes},
                          {"index_full", rep.dedup.index_full}};
    j["dictionaries"] = {{"trained", rep.dictionaries.trained},
                         {"stored", rep.dictionaries.stored},
                         {"stored_bytes", rep.dictionaries.stored_bytes},
                         {"blocks_using", rep.dictionaries.blocks_using},
                         {"notes", rep.dictionaries.notes}};
    j["deltas"] = {{"similar", rep.deltas.similar},
                   {"stored", rep.deltas.stored},
                   {"stored_bytes", rep.deltas.stored_bytes},
                   {"blocks_using", rep.deltas.blocks_using},
                   {"notes", rep.deltas.notes}};
    return dump(j);
}

std::string analysis_report_json(const AnalysisReport& rep, bool records) {
    json formats = json::array();
    for (const auto& f : rep.formats)
        formats.push_back({{"format", f.format},
                           {"description", f.description},
                           {"category", f.category},
                           {"files", f.files},
                           {"bytes", f.bytes},
                           {"entropy", f.entropy},
                           {"compressibility", f.compressibility},
                           {"transforms", f.transforms}});
    json sizes = json::array();
    for (const auto& b : rep.size_distribution)
        sizes.push_back({{"range", b.range}, {"files", b.files}, {"bytes", b.bytes}});
    json dups = json::array();
    for (const auto& d : rep.duplicates)
        dups.push_back({{"size", d.size}, {"paths", d.paths}, {"exact", d.exact}});
    json ests = json::array();
    for (const auto& e : rep.estimates)
        ests.push_back(estimate_json(e));
    json j = {{"files", rep.files},
              {"directories", rep.directories},
              {"hardlinks", rep.hardlinks},
              {"bytes", rep.bytes},
              {"formats", std::move(formats)},
              {"size_distribution", std::move(sizes)},
              {"duplicates", std::move(dups)},
              {"duplicate_bytes", rep.duplicate_bytes},
              {"estimates", std::move(ests)},
              {"issues", rep.issues},
              {"excluded", exclusions_json(rep.excluded)},
              {"seconds", rep.seconds}};
    if (records) {
        json files = json::array();
        for (const auto& f : rep.records)
            files.push_back({{"path", f.path},
                             {"size", f.size},
                             {"classification", classification_json(f.classification)}});
        j["records"] = std::move(files);
    }
    return dump(j);
}

std::string selftest_report_json(const SelftestReport& rep) {
    json checks = json::array();
    for (const auto& c : rep.checks)
        checks.push_back({{"group", c.group},
                          {"name", c.name},
                          {"result", c.skipped  ? "skipped"
                                     : c.passed ? "passed"
                                                : "failed"},
                          {"detail", c.detail},
                          {"seconds", c.seconds}});
    return dump({{"passed", rep.passed},
                 {"failed", rep.failed},
                 {"skipped", rep.skipped},
                 {"seconds", rep.seconds},
                 {"checks", std::move(checks)}});
}

static const char* entry_type_key(archive::EntryType t) {
    switch (t) {
    case archive::EntryType::file:
        return "file";
    case archive::EntryType::directory:
        return "directory";
    case archive::EntryType::symlink:
        return "symlink";
    case archive::EntryType::hardlink:
        return "hardlink";
    case archive::EntryType::special:
        return "special";
    }
    return "?";
}

std::string extract_report_json(const ExtractReport& rep, const std::filesystem::path& archive,
                                bool all_items) {
    json outcomes = json::object();
    for (std::size_t k = 0; k < kItemOutcomes; ++k) {
        const auto o = static_cast<ItemOutcome>(k);
        outcomes[item_outcome_key(o)] = rep.count(o);
    }
    const auto notes = item_notes(rep);
    json items = json::array();
    for (std::size_t k = 0; k < rep.items.size(); ++k) {
        const auto& x = rep.items[k];
        if (!all_items && x.outcome == ItemOutcome::restored)
            continue;
        items.push_back({{"entry", x.entry},
                         {"path", x.path},
                         {"type", entry_type_key(x.type)},
                         {"outcome", item_outcome_key(x.outcome)},
                         {"notes", notes[k]}});
    }
    return dump({{"archive", path_text(archive)},
                 {"destination", path_text(rep.destination)},
                 {"dry_run", rep.dry_run},
                 {"files", rep.files},
                 {"resumed", rep.resumed},
                 {"reencoded", rep.reencoded},
                 {"directories", rep.directories},
                 {"links", rep.links},
                 {"hardlinks", rep.hardlinks},
                 {"alt_streams", rep.alt_streams},
                 {"bytes_written", rep.bytes_written},
                 {"planned_bytes", rep.planned_bytes},
                 {"blocks_decoded", rep.blocks_decoded},
                 {"skipped", rep.skipped},
                 {"stopped_early", rep.stopped_early},
                 {"index_warning", rep.index_warning},
                 {"seconds", rep.seconds},
                 {"failures", issues_json(rep.failures)},
                 {"warnings", issues_json(rep.warnings)},
                 {"leftovers", leftovers_json(rep.leftovers)},
                 {"outcomes", std::move(outcomes)},
                 {"items_complete", all_items},
                 {"items", std::move(items)}});
}

std::string verify_report_json(const VerifyReport& rep, bool structure_only) {
    return dump({{"ok", rep.ok()},
                 {"recovery_warning", rep.recovery_warning},
                 {"mode", structure_only ? "structure" : "full"},
                 {"entries_checked", rep.entries_checked},
                 {"blocks_checked", rep.blocks_checked},
                 {"bytes_checked", rep.bytes_checked},
                 {"missing_methods", method_list(rep.missing_methods)},
                 {"index_warning", rep.index_warning},
                 {"seconds", rep.seconds},
                 {"affected_entries", rep.affected_entries},
                 {"problems", issues_json(rep.problems)}});
}

std::string repair_report_json(const RepairReport& rep, bool dry_run) {
    return dump({{"archive", path_text(rep.archive)},
                 {"output", rep.written ? json(path_text(rep.output)) : json(nullptr)},
                 {"dry_run", dry_run},
                 {"damaged", rep.damaged()},
                 {"repairable", rep.unrepairable.empty()},
                 {"reason", rep.unrepairable},
                 {"file_bytes", rep.file_bytes},
                 {"archive_bytes", rep.archive_bytes},
                 {"data_sectors", rep.data_sectors},
                 {"repairable_sectors", rep.parity_sectors},
                 {"damaged_data_sectors", rep.damaged_data},
                 {"damaged_parity_sectors", rep.damaged_parity},
                 {"damaged_checksum_sectors", rep.damaged_controls},
                 {"end_damaged", rep.end_damaged},
                 {"seconds", rep.seconds}});
}

std::string update_report_json(const UpdateReport& rep) {
    const double ratio =
        rep.input_bytes ? static_cast<double>(rep.archive_bytes) / static_cast<double>(rep.input_bytes) : 0.0;
    json changes = json::array();
    for (const auto& c : rep.changes) {
        json entry = {{"path", c.path}, {"action", update_action_name(c.action)}, {"size", c.size}};
        if (!c.from_path.empty())
            entry["from_path"] = c.from_path;
        changes.push_back(std::move(entry));
    }
    json j = {{"archive", path_text(rep.archive)},
              {"profile", rep.profile},
              {"profile_from_archive", rep.profile_from_archive},
              {"dry_run", rep.dry_run},
              {"rebuilt_fresh", rep.rebuilt_fresh},
              {"written", rep.written},
              {"post_write_verified", rep.post_write_verified},
              {"added", rep.added},
              {"changed", rep.changed},
              {"moved", rep.moved},
              {"deleted", rep.deleted},
              {"kept_deleted", rep.kept_deleted},
              {"unchanged", rep.unchanged},
              {"untouched_files", rep.untouched_files},
              {"untouched_roots", rep.untouched_roots},
              {"files", rep.files},
              {"directories", rep.directories},
              {"links", rep.links},
              {"hardlinks", rep.hardlinks},
              {"specials", rep.specials},
              {"input_bytes", rep.input_bytes},
              {"old_archive_bytes", rep.old_archive_bytes},
              {"archive_bytes", rep.archive_bytes},
              {"encryption_overhead_bytes", rep.encryption_overhead_bytes},
              {"recovery_bytes", rep.recovery_bytes},
              {"recovery_percent", rep.recovery_percent},
              {"reencoded_files", rep.reencoded_files},
              {"ratio", ratio},
              {"blocks", rep.blocks},
              {"blocks_copied", rep.blocks_copied},
              {"blocks_encoded", rep.blocks_encoded},
              {"blocks_reencoded", rep.blocks_reencoded},
              {"blocks_joined", rep.blocks_joined},
              {"stored_blocks", rep.stored_blocks},
              {"raw_bytes_kept", rep.raw_bytes_kept},
              {"dead_bytes_kept", rep.dead_bytes_kept},
              {"methods", rep.methods},
              {"seconds", rep.seconds},
              {"objective", rep.objective},
              {"changes", std::move(changes)},
              {"notes", rep.notes},
              {"issues", issues_json(rep.issues)},
              {"leftovers", leftovers_json(rep.leftovers)},
              {"excluded", exclusions_json(rep.excluded)}};
    if (rep.target_ratio) {
        j["target_ratio"] = *rep.target_ratio;
        j["target_met"] = rep.target_met;
    }
    json ds = json::array();
    for (const auto& d : rep.decisions)
        ds.push_back(decision_json(d));
    j["decisions"] = std::move(ds);
    json ts = json::array();
    for (const auto& t : rep.transforms)
        ts.push_back({{"item", t.item},
                      {"part", t.part},
                      {"depth", t.depth},
                      {"method", t.method},
                      {"applied", t.applied},
                      {"note", t.note}});
    j["transforms"] = std::move(ts);
    json skipped = json::array();
    for (const auto& s : rep.skipped_candidates) {
        json entry = {{"kind", s.kind}, {"candidate", s.candidate}, {"reason", s.reason}};
        if (!s.cap.empty())
            entry["cap"] = s.cap;
        if (s.block)
            entry["block"] = *s.block;
        if (!s.item.empty())
            entry["item"] = s.item;
        skipped.push_back(std::move(entry));
    }
    j["skipped_candidates"] = std::move(skipped);
    j["deduplication"] = {{"strategy", rep.dedup.strategy},
                          {"duplicate_chunks", rep.dedup.duplicate_chunks},
                          {"duplicate_chunk_bytes", rep.dedup.duplicate_chunk_bytes},
                          {"shared_streams", rep.dedup.shared_streams},
                          {"shared_stream_bytes", rep.dedup.shared_stream_bytes},
                          {"index_full", rep.dedup.index_full}};
    j["dictionaries"] = {{"trained", rep.dictionaries.trained},
                         {"stored", rep.dictionaries.stored},
                         {"stored_bytes", rep.dictionaries.stored_bytes},
                         {"blocks_using", rep.dictionaries.blocks_using},
                         {"notes", rep.dictionaries.notes}};
    j["deltas"] = {{"similar", rep.deltas.similar},
                   {"stored", rep.deltas.stored},
                   {"stored_bytes", rep.deltas.stored_bytes},
                   {"blocks_using", rep.deltas.blocks_using},
                   {"notes", rep.deltas.notes}};
    return dump(j);
}

namespace {
json stat_json(const BenchStat& s) {
    return {{"mean", s.mean}, {"min", s.min}, {"max", s.max}, {"stddev", s.stddev}};
}
} // namespace

std::string bench_report_json(const BenchReport& rep, bool settings) {
    const auto& env = rep.environment;
    json results = json::array();
    for (const auto& r : rep.results) {
        json j = {{"candidate", r.label}, {"kind", bench_kind_name(r.kind)}, {"profile", r.profile}};
        if (!r.error.empty()) {
            j["error"] = r.error;
        } else {
            json runs = json::array();
            for (const auto& x : r.runs)
                runs.push_back({{"archive_bytes", x.archive_bytes},
                                {"compress_seconds", x.compress_seconds},
                                {"extract_seconds", x.extract_seconds},
                                {"compress_cpu_percent", x.compress_cpu_percent},
                                {"compress_memory_bytes", x.compress_memory},
                                {"extract_memory_bytes", x.extract_memory},
                                {"temp_bytes", x.temp_bytes},
                                {"round_trip_ok", x.round_trip_ok}});
            j.update({{"input_bytes", r.input_bytes},
                      {"files", r.files},
                      {"blocks", r.blocks},
                      {"archive_bytes", stat_json(r.archive_bytes)},
                      {"ratio", r.ratio},
                      {"payload_bytes", r.payload_bytes},
                      {"overhead_bytes", r.overhead_bytes},
                      {"compress_seconds", stat_json(r.compress_seconds)},
                      {"extract_seconds", stat_json(r.extract_seconds)},
                      {"compress_mib_per_second", r.compress_mib_s},
                      {"extract_mib_per_second", r.extract_mib_s},
                      {"compress_memory_bytes", stat_json(r.compress_memory)},
                      {"extract_memory_bytes", stat_json(r.extract_memory)},
                      {"compress_cpu_percent", stat_json(r.cpu_percent)},
                      {"temp_bytes", r.temp_bytes},
                      {"methods", r.methods},
                      {"round_trip_ok", r.round_trip_ok},
                      {"compared_files", r.compared_files},
                      {"compared_reencoded", r.compared_reencoded},
                      {"compared_bytes", r.compared_bytes},
                      {"runs", runs}});
            if (!r.round_trip_note.empty())
                j["round_trip_note"] = r.round_trip_note;
        }
        if (settings)
            j["settings"] = json::parse(r.settings_json);
        results.push_back(std::move(j));
    }
    return dump({{"environment",
                  {{"processor", env.system.processor},
                   {"logical_processors", env.system.logical_processors},
                   {"memory_bytes", env.system.memory_bytes},
                   {"os", env.system.os},
                   {"cpu_features", env.system.cpu_features},
                   {"build", env.build},
                   {"libraries", env.libraries}}},
                 {"repetitions", rep.repetitions},
                 {"input_bytes", rep.input_bytes},
                 {"files", rep.files},
                 {"seconds", rep.seconds},
                 {"notes", rep.notes},
                 {"results", results}});
}

namespace {

// Keys whose values (a string, or an array of strings) are file or folder names.
bool is_name_key(std::string_view k) {
    return k == "archive" || k == "destination" || k == "from_path" || k == "item" || k == "output" ||
           k == "path" || k == "paths" || k == "untouched_roots";
}

bool before_name(char c) {
    return c == ' ' || c == '\'' || c == '"' || c == '(' || c == '/' || c == '\\' || c == '=';
}
bool after_name(char c) {
    return c == ' ' || c == ':' || c == '\'' || c == '"' || c == ')' || c == ',' || c == ';' || c == '/' ||
           c == '\\' || c == '.'; // a temporary name: "<name>.<suffix>.packer-tmp"
}

// Replaces each occurrence of `needle` that starts and ends at a path
// boundary, so a short name never replaces part of a word.
void replace_bounded(std::string& s, const std::string& needle, const std::string& with) {
    for (std::size_t at = s.find(needle); at != std::string::npos; at = s.find(needle, at)) {
        const std::size_t end = at + needle.size();
        if ((at == 0 || before_name(s[at - 1])) && (end == s.size() || after_name(s[end]))) {
            s.replace(at, needle.size(), with);
            at += with.size();
        } else {
            ++at;
        }
    }
}

} // namespace

Result<std::string> report_without_names(std::string_view report) {
    json j = json::parse(report, nullptr, false);
    if (j.is_discarded() || !j.is_object())
        return make_error(ErrorCode::invalid_argument, "not a JSON report");
    std::unordered_map<std::string, std::string> placeholder;
    std::vector<std::pair<std::string, std::string>> needles; // longest first
    std::size_t count = 0;
    auto add = [&](const std::string& name) {
        if (name.empty() || placeholder.contains(name))
            return;
        const std::string p = std::format("<name {}>", ++count);
        std::string other = name;
        std::replace(other.begin(), other.end(), '/', '\x01');
        std::replace(other.begin(), other.end(), '\\', '/');
        std::replace(other.begin(), other.end(), '\x01', '\\');
        for (const std::string& n : {name, other})
            if (placeholder.emplace(n, p).second)
                needles.emplace_back(n, p);
    };
    std::function<void(const json&)> collect = [&](const json& v) {
        if (v.is_object()) {
            for (auto it = v.begin(); it != v.end(); ++it) {
                if (is_name_key(it.key())) {
                    if (it->is_string())
                        add(it->get<std::string>());
                    if (it->is_array())
                        for (const auto& e : *it)
                            if (e.is_string())
                                add(e.get<std::string>());
                }
                collect(*it);
            }
        } else if (v.is_array()) {
            for (const auto& e : v)
                collect(e);
        }
    };
    collect(j);
    std::stable_sort(needles.begin(), needles.end(), [](const auto& a, const auto& b) {
        // NOLINTNEXTLINE(clang-analyzer-cplusplus.Move): MSVC STL sort false positive
        return a.first.size() > b.first.size();
    });
    std::function<void(json&)> rewrite = [&](json& v) {
        if (v.is_object() || v.is_array()) {
            for (auto& e : v)
                rewrite(e);
        } else if (v.is_string()) {
            std::string s = v.get<std::string>();
            if (const auto it = placeholder.find(s); it != placeholder.end()) {
                v = it->second;
                return;
            }
            for (const auto& [n, p] : needles)
                if (n.size() <= s.size())
                    replace_bounded(s, n, p);
            v = message_without_names(s);
        }
    };
    rewrite(j);
    return dump(j);
}

std::string message_without_names(std::string_view message) {
    // Quoted: opened after a boundary and closed before one, so that "the
    // archive's" is not an opening quote; a placeholder already put there is
    // kept. Absolute: a drive letter or a UNC prefix up to a colon or quote,
    // or a POSIX path after a boundary.
    static const std::regex quoted(R"((^|[\s(=:])'(?!<name \d+>')[^'\r\n]*'(?=$|[\s),.:;]))");
    static const std::regex absolute(R"([A-Za-z]:[\\/][^:'"\r\n]*|\\\\[^\s:'"]+|(^|[\s"(=])/[^\s:'"()]+)");
    return std::regex_replace(std::regex_replace(std::string(message), quoted, "$1'<name>'"), absolute,
                              "$1<path>");
}

} // namespace packer::engine
