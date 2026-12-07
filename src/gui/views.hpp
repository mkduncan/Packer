// ImGui rendering of the application state. Everything here reads and edits
// gui::Model; no archival work happens on the interface thread.
#pragma once

#include "gui/model.hpp"
#include "gui/platform.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace packer::gui {

struct UiState {
    bool show_about = false;
    bool show_settings = false;
    bool show_log = true;
    bool confirm_overwrite_archive = false;
    bool confirm_overwrite_extract = false;
    bool confirm_overwrite_extract_selected = false;
    bool confirm_clear_history = false;
    bool confirm_quit_busy = false;
    bool request_quit = false;
    char entry_filter[256] = {};
    // Archive explorer (Section 15.10), reset when another archive opens.
    std::uint64_t explorer_generation = 0;
    std::uint64_t explorer_dir = 0;            // folder listed: 0 = root, otherwise entry index + 1
    std::vector<bool> explorer_open;           // per entry: folder expanded in the tree
    std::optional<std::size_t> explorer_entry; // entry whose details are shown
    std::optional<engine::EntryDetails> explorer_details;
    bool explorer_problems_only = false;
    bool explorer_reveal = false; // scroll the listing and the panel to the entry shown
    // Focus requests from menu actions / drops.
    bool focus_dashboard = false;
    bool focus_create = false;
    bool focus_archive = false;
    bool focus_algorithms = false;
    bool focus_transforms = false;
    // Algorithm manager state.
    char codec_filter[128] = {};
    CodecGroup codec_group = CodecGroup::all;
    std::string codec_selected;        // codec whose details and parameters are shown
    bool build_default_layout = false; // set when no saved layout exists
    // Resources, planner, profiles, self-test.
    bool focus_resources = false;
    bool focus_planner = false;
    bool focus_profiles = false;
    bool show_selftest = false;
    std::string profile_selected; // row in the profile manager
    std::string compare_with;     // profile compared with the selected one
    int name_action = 0;          // pending name prompt: 1 save as, 2 duplicate, 3 rename
    char name_buf[128] = {};
    char desc_buf[256] = {};
    bool confirm_delete_profile = false;
    // Format policies panel (Section 15.5).
    bool focus_policies = false;
    char rule_pattern[128] = {};
    int rule_action = 0;      // index of the action kind
    char rule_value[64] = {}; // codec key, levels, or solid group name
    int rule_priority = 0;
    char rule_test[256] = {}; // path tested
    bool rule_test_dir = false;
    char rule_files[128] = {}; // filter over the analyzed files
    // Benchmark panel (Section 15.11).
    bool focus_bench = false;
    int bench_codec = 0;          // index into the codec list of the "add" row
    int bench_level = 0;          // its leading parameter
    bool bench_level_set = false; // the leading parameter is given (else the default)
    char bench_filter[128] = {};
    bool bench_kinds[3] = {true, true, true}; // codec, profile, ablation
    int bench_chart = 0;                      // metric charted
    int bench_sort_column = 2;                // BenchColumn
    bool bench_sort_ascending = true;
    // Completion and failure notices shown in the corner (Section 15.14).
    struct Toast {
        Notification notice;
        double until = 0; // ImGui time it disappears
    };
    std::vector<Toast> toasts;
    // Extraction results: outcomes shown (engine::ItemOutcome order).
    bool extract_show[engine::kItemOutcomes] = {true, true, true, true, true};
    std::vector<std::size_t> extract_rows; // reused each frame
    std::uint64_t extract_reveal = 0;      // scroll to the result once Model::extract_generation() reaches it
    // Jobs panel.
    bool focus_jobs = false;
    std::uint64_t job_selected = 0;  // history row whose details are shown
    std::uint64_t report_loaded = 0; // job whose saved report is in `report_text`
    std::string report_text;
    // Monitor.
    bool focus_monitor = false;
    std::uint64_t monitor_job = 0; // 0: the first running job, else the last finished
    double next_sample = 0;        // ImGui time of the next monitor sample
    ProcessUsage usage;            // the latest sample of process memory and CPU
    // Log viewer: shown severities (debug, info, warning, error) and search text.
    bool log_show[4] = {false, true, true, true};
    char log_search[256] = {};
};

void apply_theme(const std::string& theme);
// Brings the archive explorer to `entry`: lists its folder and shows its details.
void explorer_show(const Model& m, UiState& ui, std::size_t entry);
// Draws one frame of the interface (inside ImGui::NewFrame / Render).
void draw(Model& m, UiState& ui, Platform& platform);

} // namespace packer::gui
