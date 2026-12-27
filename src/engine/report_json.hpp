// Machine-readable job reports: what `packer <command> --json` prints and what
// the GUI saves with each finished job and exports. Each
// function returns two-space indented JSON ending in a newline.
#pragma once

#include "archive/format.hpp"
#include "engine/analyze.hpp"
#include "engine/bench.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/repair.hpp"
#include "engine/selftest.hpp"
#include "engine/update.hpp"
#include "engine/verify.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace packer::engine {

std::string create_report_json(const CreateReport& r, std::string_view profile);
// `records` adds every file's classification.
std::string analysis_report_json(const AnalysisReport& r, bool records);
std::string selftest_report_json(const SelftestReport& r);
// "items" lists every selected entry when `all_items`, else those not
// restored exactly as recorded; "outcomes" counts all of them.
std::string extract_report_json(const ExtractReport& r, const std::filesystem::path& archive,
                                bool all_items = false);
std::string verify_report_json(const VerifyReport& r, bool structure_only);
std::string repair_report_json(const RepairReport& r, bool dry_run);
std::string update_report_json(const UpdateReport& r);
// `settings` adds each candidate's complete profile.
std::string bench_report_json(const BenchReport& r, bool settings);

// The report with its file and folder names left out, for sharing it
//: each name becomes "<name N>" (one N per name, wherever it
// appears, messages included), and what message_without_names removes is
// removed from every other string. Fails when `report` is not a JSON object.
Result<std::string> report_without_names(std::string_view report);
// `message` with each single-quoted name replaced by '<name>' (a quote
// opened after a space, parenthesis, colon, or equals sign, or at the start)
// and each absolute path by <path>.
std::string message_without_names(std::string_view message);

// "key vN, ..." for methods, by registry key where known.
std::string method_list(const std::vector<archive::MethodRef>& v);
// UTF-8 display form of a path (unpaired surrogates and controls escaped).
std::string path_text(const std::filesystem::path& p);

} // namespace packer::engine
