// ImGui rendering of the application state. Everything here reads and edits
// gui::Model; no archival work happens on the interface thread.
#pragma once

#include "gui/model.hpp"
#include "gui/platform.hpp"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace packer::gui {

struct UiState {
    // Completion and failure notices shown in the corner.
    struct Toast {
        Notification notice;
        double until = 0; // ImGui time it disappears
    };
    // Fields ordered by alignment to minimize struct padding.
    std::uint64_t explorer_generation = 0;
    std::uint64_t explorer_dir = 0;   // folder listed: 0 = root, otherwise entry index + 1
    std::uint64_t extract_reveal = 0; // scroll to the result once Model::extract_generation() reaches it
    std::uint64_t job_selected = 0;   // history row whose details are shown
    std::uint64_t report_loaded = 0;  // job whose saved report is in `report_text`
    std::uint64_t monitor_job = 0;    // 0: the first running job, else the last finished
    double next_sample = 0;           // ImGui time of the next monitor sample
    std::optional<std::size_t> explorer_entry; // entry whose details are shown
    ProcessUsage usage;                        // the latest sample of process memory and CPU
    std::vector<Toast> toasts;
    std::vector<std::size_t> extract_rows; // reused each frame
    std::string codec_selected;            // codec whose details and parameters are shown
    std::string profile_selected;          // row in the profile manager
    std::string compare_with;              // profile compared with the selected one
    std::string report_text;
    std::vector<bool> explorer_open; // per entry: folder expanded in the tree
    std::optional<engine::EntryDetails> explorer_details;
    std::filesystem::path update_archive;
    std::vector<std::filesystem::path> update_inputs;
    int name_action = 0; // pending name prompt: 1 save as, 2 duplicate, 3 rename
    int rule_action = 0; // index of the action kind
    int rule_priority = 0;
    int bench_codec = 0;       // index into the codec list of the "add" row
    int bench_level = 0;       // its leading parameter
    int bench_chart = 0;       // metric charted
    int bench_sort_column = 2; // BenchColumn
    bool show_about = false;
    bool show_settings = false;
    bool show_update = false;
    bool update_check_content = false;
    bool update_keep_deleted = false;
    bool update_archive_profile = true;
    bool show_log = true;
    bool confirm_overwrite_archive = false;
    bool confirm_overwrite_extract = false;
    bool confirm_overwrite_extract_selected = false;
    bool confirm_clear_history = false;
    bool confirm_quit_busy = false;
    bool request_quit = false;
    bool explorer_problems_only = false;
    bool explorer_reveal = false; // scroll the listing and the panel to the entry shown
    bool focus_dashboard = false;
    bool focus_create = false;
    bool focus_archive = false;
    bool focus_algorithms = false;
    bool focus_transforms = false;
    CodecGroup codec_group = CodecGroup::all;
    bool build_default_layout = false; // set when no saved layout exists
    bool focus_resources = false;
    bool focus_planner = false;
    bool focus_profiles = false;
    bool show_selftest = false;
    bool confirm_delete_profile = false;
    bool focus_policies = false;
    bool rule_test_dir = false;
    bool focus_bench = false;
    bool bench_level_set = false; // the leading parameter is given (else the default)
    bool bench_sort_ascending = true;
    bool focus_jobs = false;
    bool focus_monitor = false;
    bool bench_kinds[3] = {true, true, true}; // codec, profile, ablation
    bool log_show[4] = {false, true, true, true};
    bool extract_show[engine::kItemOutcomes] = {true, true, true, true, true};
    char rule_value[64] = {}; // codec key, levels, or solid group name
    char codec_filter[128] = {};
    char name_buf[128] = {};
    char rule_pattern[128] = {};
    char rule_files[128] = {}; // filter over the analyzed files
    char bench_filter[128] = {};
    char entry_filter[256] = {};
    char desc_buf[256] = {};
    char rule_test[256] = {}; // path tested
    char log_search[256] = {};
};

void apply_theme(const std::string& theme);
// Brings the archive explorer to `entry`: lists its folder and shows its details.
void explorer_show(const Model& m, UiState& ui, std::size_t entry);
// Draws one frame of the interface (inside ImGui::NewFrame / Render).
void draw(Model& m, UiState& ui, Platform& platform);

} // namespace packer::gui
