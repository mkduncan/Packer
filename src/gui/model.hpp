// GUI application state: everything the interface shows or
// edits lives here, separate from rendering, so it can be tested without a
// window. Archival work runs on engine threads; the interface thread only
// issues commands and applies completion events in poll(), never blocking.
#pragma once

#include "config/profile.hpp"
#include "config/settings.hpp"
#include "core/async.hpp"
#include "core/system_info.hpp"
#include "engine/analyze.hpp"
#include "engine/bench.hpp"
#include "engine/content_map.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/inspect.hpp"
#include "engine/progress.hpp"
#include "engine/selftest.hpp"
#include "engine/update.hpp"
#include "engine/verify.hpp"
#include "gui/diagnostic_log.hpp"
#include "registry/registry.hpp"

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace packer::gui {

enum class JobKind : std::uint8_t {
    none,
    create,
    extract,
    verify,
    open_archive,
    analyze,
    selftest,
    bench,
    repair,
    update
};
const char* job_kind_name(JobKind k) noexcept;

enum class JobState : std::uint8_t { queued, running, done, failed, cancelled };
const char* job_state_name(JobState s) noexcept;

// A queued, running, or finished job. Finished jobs form the
// history, kept across sessions in <config>/jobs/history.json with each
// job's saved report in <config>/jobs/<id>.json.
struct JobInfo {
    std::uint64_t id = 0;
    JobKind kind = JobKind::none;
    std::string title;   // what the job works on
    std::string profile; // create and analyze: the profile it was queued with
    int priority = 0;    // higher runs first; equal priorities in queue order
    JobState state = JobState::queued;
    std::int64_t queued_at = 0, started_at = 0, finished_at = 0; // Unix seconds
    double seconds = 0;
    std::string summary;     // result line
    bool has_report = false; // a saved report exists
    bool retryable = false;  // can be queued again (jobs of this session)
    bool resumable = false;  // an interrupted extraction that can continue
};

class Model;
// What a job's work returns: its final state, result line, report (the
// CLI's --json form), and the changes it applies on the interface thread.
struct JobOutcome {
    JobState state = JobState::done;
    std::string summary;
    std::string report;
    std::function<void(Model&)> apply;
};

enum class Level : std::uint8_t { debug, info, warning, error };
const char* level_name(Level l) noexcept; // "debug", "info", "warning", "error"
std::optional<Level> parse_level(std::string_view name);
struct Message {
    Level level = Level::info;
    std::string text;
    std::chrono::system_clock::time_point when = std::chrono::system_clock::now();
};

struct InputItem {
    std::filesystem::path path;
    std::string display;
    bool directory = false;
};

// Totals of the current input selection, computed on a background thread.
struct InputTotals {
    bool ready = false;
    std::uint64_t bytes = 0, files = 0, directories = 0, links = 0, issues = 0;
    std::vector<std::pair<std::string, std::uint64_t>> types; // extension -> bytes, largest first
};

struct EntryRow {
    std::string path;
    std::string name;         // last path component
    std::uint64_t parent = 0; // 0 = archive root, otherwise (entry index + 1) of its directory
    archive::EntryType type = archive::EntryType::file;
    std::uint64_t size = 0;   // directories: the content below them
    std::uint64_t stored = 0; // archive bytes attributed; directories: below them
    std::uint64_t below = 0;  // directories: entries below them
    std::string codecs;       // of the blocks holding the content; "-" when none
    std::optional<std::int64_t> mtime_ns;
    std::string problem;        // reported by the last verification of this archive
    std::uint64_t problems = 0; // entries with a problem, this one and those below it
};

// Snapshot of the running job for progress displays.
struct JobStatus {
    std::uint64_t id = 0;
    JobKind kind = JobKind::none;
    engine::JobPhase phase = engine::JobPhase::idle;
    double fraction = 0; // 0..1, or -1 when unknown
    std::uint64_t done_bytes = 0, total_bytes = 0, output_bytes = 0;
    std::uint64_t done_items = 0, total_items = 0, warnings = 0, errors = 0;
    double elapsed = 0, throughput = 0; // bytes per second
    std::optional<double> eta_seconds;
    std::string item;
    bool pause_requested = false, paused = false; // paused: waiting at a safe point
    std::uint64_t memory_in_use = 0, temp_bytes = 0, temp_limit = 0;
};

// One sample of the live monitor, taken a few times a second.
struct MonitorSample {
    double t = 0;                     // seconds on the caller's clock
    double compress_bps = 0;          // input bytes per second read by creations
    double decompress_bps = 0;        // bytes per second decoded by extractions and verifications
    double cpu_percent = 0;           // of all logical processors
    std::uint64_t resident_bytes = 0; // process working set
    std::uint64_t engine_bytes = 0;   // engine buffers of running jobs
    std::uint64_t output_bytes = 0;   // archive bytes written by running creations
    std::uint64_t temp_bytes = 0, temp_limit = 0;
};

// The live statistics of a running job, or of the job that finished last.
// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct JobStatistics {
    std::uint64_t id = 0;
    JobKind kind = JobKind::none;
    std::string title;
    bool running = false;
    std::uint64_t done_bytes = 0; // input processed so far
    engine::LiveStats stats;
};

// The main dashboard: the input selection, the settings a
// creation would use, and the state of the jobs.
struct Dashboard {
    std::size_t inputs = 0;
    InputTotals totals;
    // Formats detected by the last analysis (name, bytes), largest first;
    // empty without one (totals.types lists the file name extensions).
    std::vector<std::pair<std::string, std::uint64_t>> formats;
    // The last analysis's archive size range for the working profile.
    bool estimated = false, estimate_stale = false;
    std::uint64_t estimate_input = 0, estimate_low = 0, estimate_expected = 0, estimate_high = 0;
    std::string estimate_confidence;
    std::string profile, objective;
    std::vector<std::pair<std::string, std::string>> budgets; // the job profile's resource budgets
    std::string profile_problem;                              // when the job profile is not valid
    std::filesystem::path output;
    JobStatus status; // the first running job; kind none when idle
    std::size_t running = 0, queued = 0;
    double overall = -1; // bytes done of all running jobs, 0..1; -1 when unknown
    // The running creation's sizes so far (live), else the last creation's.
    bool have_sizes = false, live = false;
    std::uint64_t input_bytes = 0, output_bytes = 0;
    double ratio = 0;         // output / input
    std::int64_t savings = 0; // input - output; negative when the archive is larger
    // The latest monitor sample.
    std::uint64_t resident_bytes = 0, engine_bytes = 0;
    double cpu_percent = 0;
};

// A completion or failure notice for a long-running job.
struct Notification {
    std::uint64_t job = 0;
    JobKind kind = JobKind::none;
    JobState state = JobState::done;
    std::string title, summary;
    double seconds = 0;
};

// Columns of the benchmark results.
enum class BenchColumn : std::uint8_t {
    candidate,
    kind,
    archive,
    ratio,
    overhead,
    compress,
    compress_speed,
    extract,
    extract_speed,
    memory,
    cpu
};
// The value a column sorts by (seconds, bytes, MiB/s, percent; 0 for text columns).
double bench_value(const engine::BenchResult& x, BenchColumn c);
// Indices of the results whose candidate contains `filter` (case-insensitive)
// and whose kind is in `kinds` (bit 1 << BenchKind), ordered by `column`;
// candidates that could not run come last.
std::vector<std::size_t> bench_rows(const engine::BenchReport& r, std::string_view filter, unsigned kinds,
                                    BenchColumn column, bool ascending);

// One codec's settings in the algorithm manager.
struct CodecChoice {
    bool enabled = false;
    std::vector<std::int64_t> params; // index-aligned with the codec's ParamSpecs
    friend bool operator==(const CodecChoice&, const CodecChoice&) = default;
};

// Groups offered for bulk selection in the algorithm manager, derived from
// registry metadata.
enum class CodecGroup : std::uint8_t { all, core, extended, experimental, stable_format };
const char* codec_group_name(CodecGroup g) noexcept;
bool in_group(const MethodEntry& e, CodecGroup g);
// Case-insensitive match of `query` against key, name, family, library,
// license, and suitability; an empty query matches everything.
bool codec_matches(const MethodEntry& e, std::string_view query);
// Codec keys (store excluded) in registry order that match `query` and `group`.
std::vector<std::string> codec_keys(std::string_view query, CodecGroup group);
// "min to max" of the codec's level-like parameter (level, quality, preset), or "-".
std::string level_range(const MethodInfo& info);

// Reversible transformations offered by the transformation manager
//: block filters (profile `codecs` entries of kind filter) and
// stream transforms (`transforms`), in registry order, unavailable ones
// included.
std::vector<std::string> transform_keys();
// Transformation coverage list: each requested transformation with the registry
// methods that implement it (possibly none) and, when none is available, why.
struct TransformCategory {
    const char* name;
    std::vector<std::string_view> methods;
    const char* note; // empty when an available method implements it
};
const std::vector<TransformCategory>& transform_categories();

// Resource, objective, and strategy settings of the working profile
// (docs/profiles.md): loaded from the selected profile, edited in the
// resources panel and the strategy planner, applied by effective_profile.
struct Tuning {
    config::Profile::Optimization optimization;
    config::Profile::Resources resources;
    config::Profile::Solid solid;
    config::Profile::Deduplication deduplication;
    config::Profile::Dictionaries dictionaries;
    std::vector<config::FormatRule> format_rules;
    std::string format_rules_from; // inheritance (D-0041)
    bool redundant_index = true;   // verification.redundant_index (D-0063)
    friend bool operator==(const Tuning&, const Tuning&) = default;
};

// Resource presets offered by the resources panel.
enum class ResourcePreset : std::uint8_t { automatic, low_memory, workstation, server };
const char* resource_preset_name(ResourcePreset p) noexcept;

// A password typed into the interface (D-0067): guarded memory that the
// text field edits in place, NUL-terminated, zeroed when cleared or released.
class PasswordField {
public:
    PasswordField();
    [[nodiscard]] char* data() noexcept { return reinterpret_cast<char*>(buf_.data()); }
    [[nodiscard]] std::size_t capacity() const noexcept { return buf_.size(); }
    [[nodiscard]] std::string_view view() const noexcept;
    void clear() noexcept;

private:
    archive::SecretBytes buf_;
};

// Problems that prevent starting a creation job; empty when ready.
struct CreateReadiness {
    std::vector<std::string> problems;
    bool output_exists = false; // needs explicit confirmation to overwrite
    [[nodiscard]] bool ready() const noexcept { return problems.empty(); }
};

// Product identity and third-party license notices shown in the About view.
struct AboutInfo {
    std::string product;
    std::string version;
    std::string license;
    std::string repository;
    std::string_view notices;
};
AboutInfo about_info();

struct ProcessUsage {
    std::uint64_t resident_bytes = 0;
    double cpu_percent = 0; // of all logical processors, since the previous sample
};
// Samples process memory and CPU use across Windows, Linux, and macOS.
ProcessUsage sample_process_usage();

// Normalizes an OS-reported display scale factor to a safe UI scaling range.
float compute_display_scale(float reported_scale) noexcept;

struct ColorRgba {
    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
};
struct ThemePalette {
    ColorRgba window_bg;
    ColorRgba success;
    ColorRgba warning;
    ColorRgba error;
    ColorRgba info;
    ColorRgba muted;
};
// Status colours per theme ("dark", "light", "high_contrast"), chosen for
// >= 4.5:1 WCAG 2.1 contrast against the theme's window background.
ThemePalette theme_palette(std::string_view theme) noexcept;
// WCAG 2.1 contrast ratio (1..21) between two opaque sRGB colours.
double wcag_contrast(ColorRgba a, ColorRgba b) noexcept;

// Ordered OS system font candidates (base UI font and CJK fallback merge list)
// for a platform tag ("windows", "macos", or "linux").
struct SystemFontPaths {
    std::vector<std::filesystem::path> base;
    std::vector<std::filesystem::path> cjk;
};
SystemFontPaths platform_font_candidates(std::string_view os_tag,
                                         const std::filesystem::path& win_fonts_dir = {});
std::optional<std::filesystem::path> first_existing_font(const std::vector<std::filesystem::path>& paths);

class Model {
public:
    // `config_dir` holds settings, profiles, and the GUI layout. `wake` is
    // called from any thread when an event is queued (the render loop uses it
    // to stop waiting for input).
    explicit Model(std::filesystem::path config_dir, std::function<void()> wake = {});
    ~Model();
    Model(const Model&) = delete;
    Model& operator=(const Model&) = delete;

    // Applies queued events (job completions, dialog results). Returns true
    // when anything changed. Call once per frame on the interface thread.
    bool poll();
    // Queues a closure to run on the interface thread in poll(); safe from any thread.
    void post(std::function<void(Model&)> event);

    // ---- configuration
    [[nodiscard]] const std::filesystem::path& config_dir() const noexcept { return config_dir_; }
    [[nodiscard]] const config::Settings& settings() const noexcept { return settings_; }
    void update_settings(const config::Settings& s); // validated, saved atomically
    [[nodiscard]] const std::vector<config::Profile>& profiles() const noexcept { return profiles_; }
    void reload_profiles();

    // ---- creation
    void add_inputs(const std::vector<std::filesystem::path>& paths);
    void remove_input(std::size_t i);
    void clear_inputs();
    [[nodiscard]] const std::vector<InputItem>& inputs() const noexcept { return inputs_; }
    [[nodiscard]] const InputTotals& totals() const noexcept { return totals_; }

    std::filesystem::path output;
    [[nodiscard]] const std::string& profile_name() const noexcept { return profile_name_; }
    void select_profile(std::string name); // also reloads `codecs` from that profile
    // Algorithm manager: working copy of the selected profile's codec settings,
    // one entry per codec in the registry except store (unavailable codecs
    // included; they cannot be enabled). Applied by
    // effective_profile; parameter values are kept when codecs are toggled.
    std::map<std::string, CodecChoice> codecs;
    void set_codecs_enabled(const std::vector<std::string>& keys, bool on);
    void reset_codecs(); // back to the selected profile's settings
    [[nodiscard]] bool codecs_modified() const;
    // Codec override: empty = the enabled codecs above; otherwise a codec key
    // or "store", used alone with its parameters from `codecs`.
    std::string codec;
    bool deterministic = false;
    bool post_write_verify = true;
    // Encrypts the new archive; the password is typed twice and cleared once
    // the job is queued.
    bool encrypt = false;
    PasswordField password, password_again;
    unsigned recovery_percent = 0; // parity that a damaged archive can be repaired with; 0: none
    unsigned threads = 0;

    // Transformation manager: working copy of the selected profile's
    // reversible transformations (transform_keys), on or off. Applied by
    // effective_profile; a single-codec override still turns filters off.
    std::map<std::string, bool> transforms;
    // Enables or disables; a transformation with a blocker is never enabled.
    void set_transforms_enabled(const std::vector<std::string>& keys, bool on);
    void reset_transforms(); // back to the selected profile's settings
    [[nodiscard]] bool transforms_modified() const;
    // Why `key` cannot be enabled with the selected profile (unavailable in
    // this build, not a stable public format in a preservation profile,
    // experimental in a profile not marked experimental); empty when it can.
    [[nodiscard]] std::string transform_blocker(const std::string& key) const;
    // Why an enabled transformation would have no effect with the working
    // settings (a forced single codec, RLE without a codec it precedes);
    // empty when it takes part.
    [[nodiscard]] std::string transform_inactive(const std::string& key) const;

    // Resources panel and strategy planner settings (see Tuning).
    Tuning tuning;
    void reset_tuning(); // back to the selected profile's settings
    [[nodiscard]] bool tuning_modified() const;
    void apply_preset(ResourcePreset p);
    // Validation issues of the effective profile in the resource, objective,
    // and solid sections (warnings for extreme settings included).
    [[nodiscard]] std::vector<config::Issue> tuning_issues() const;

    void select_codec(std::string key);
    // The profile the job will use (selected profile + codec override), with
    // validation issues.
    [[nodiscard]] Result<config::Profile>
    effective_profile(std::vector<config::Issue>* issues = nullptr) const;
    // The effective profile with the format rules it inherits (format_rules_from)
    // appended and the settings' resource ceilings applied: what jobs and the
    // rule tester use; saved profiles keep their own rules and limits.
    [[nodiscard]] Result<config::Profile> job_profile(std::vector<config::Issue>* issues = nullptr) const;
    [[nodiscard]] Status inherit_rules(config::Profile& p) const;
    [[nodiscard]] CreateReadiness create_readiness() const;
    // Starts creation; `overwrite_confirmed` must be true when the output exists.
    bool start_create(bool overwrite_confirmed);
    [[nodiscard]] const std::optional<engine::CreateReport>& last_create() const noexcept {
        return last_create_;
    }

    // ---- strategy planner
    std::vector<std::string> compare_profiles; // estimated alongside the working profile
    std::uint32_t sample_mib = 32;
    bool start_analyze();
    [[nodiscard]] const std::optional<engine::AnalysisReport>& last_analysis() const noexcept {
        return last_analysis_;
    }
    // True when the working settings or inputs changed since the last analysis.
    [[nodiscard]] bool analysis_stale() const;
    // Overrides the strategy for one detected format with a leading format
    // rule "type:<format>" (action "store" or "codec:<key>"); "auto" removes it.
    // Per-format overrides are rules of the highest priority, so they win
    // over every profile rule of the same aspect.
    void override_format(const std::string& format, const std::string& action);
    // Rule tester: which of the job profile's rules apply to
    // `path` (in the archive) and why; `c` is its detected type when known.
    [[nodiscard]] std::vector<std::string> explain_rules(std::string_view path, bool directory,
                                                         const analysis::Classification* c = nullptr) const;
    [[nodiscard]] std::string format_override(const std::string& format) const; // "auto" when none

    // ---- profile manager
    [[nodiscard]] const config::Profile* find_profile(const std::string& name) const;
    // Saves the working settings (codecs, override, tuning) as a user profile and selects it.
    Status save_profile_as(const std::string& name, const std::string& description, bool overwrite);
    Status duplicate_profile(const std::string& source, const std::string& name);
    Status rename_profile(const std::string& from, const std::string& to);
    Status delete_profile(const std::string& name);
    Status import_profile(const std::filesystem::path& file);
    Status export_profile(const std::string& name, const std::filesystem::path& file) const;
    void reset_working(); // codecs, override, and tuning back to the selected profile

    // ---- algorithm comparison (D-0042)
    struct BenchSetup {
        std::vector<std::filesystem::path> inputs; // empty: the archive inputs
        std::vector<std::string> codecs; // "key[:param=value]...", each alone on the working profile's blocks
        std::vector<std::string> profiles; // complete profiles by name
        std::vector<std::string> ablate;   // features turned off one at a time in the working profile
        std::uint32_t repetitions = 3;
        bool deterministic = false;
    } bench;
    // The candidates `bench` names, built on the job profile; features the
    // working profile already has off are added to `notes`.
    [[nodiscard]] Result<std::vector<engine::BenchCandidate>>
    bench_candidates(std::vector<std::string>* notes = nullptr) const;
    bool start_bench();
    [[nodiscard]] const std::optional<engine::BenchReport>& last_bench() const noexcept {
        return last_bench_;
    }
    // Writes the last results: CSV when the file name ends in ".csv", else
    // JSON with each candidate's settings.
    Status export_bench(const std::filesystem::path& file) const;

    // ---- self-test
    bool start_selftest();
    [[nodiscard]] const std::optional<engine::SelftestReport>& last_selftest() const noexcept {
        return last_selftest_;
    }

    // ---- archives
    // `secret` opens an encrypted archive. Without it, or with a wrong one,
    // the archive waits in password_wanted() for submit_archive_password().
    void open_archive(const std::filesystem::path& path,
                      const std::shared_ptr<const archive::SecretBytes>& secret = {});
    [[nodiscard]] const std::filesystem::path& password_wanted() const noexcept { return password_wanted_; }
    PasswordField archive_password_input;
    void submit_archive_password(); // opens password_wanted() with archive_password_input, then clears it
    void cancel_archive_password();
    [[nodiscard]] const std::filesystem::path& archive_path() const noexcept { return archive_path_; }
    [[nodiscard]] const std::optional<engine::ArchiveSummary>& summary() const noexcept { return summary_; }
    [[nodiscard]] const std::vector<EntryRow>& entries() const noexcept { return entries_; }
    std::vector<bool> selected; // per entry, for selective extraction
    // Explorer. Entries in `parent` (0 = archive root,
    // otherwise entry index + 1): directories first, then by name.
    [[nodiscard]] const std::vector<std::size_t>& children(std::uint64_t parent) const;
    // Streams, blocks, attributed archive bytes, shared content, digest, and
    // metadata of one entry; none without an open archive.
    [[nodiscard]] std::optional<engine::EntryDetails> entry_details(std::size_t entry) const;
    // Archive bytes of blocks no entry reads (shared dictionaries).
    [[nodiscard]] std::uint64_t unattributed_bytes() const;
    // Entries the last verification of this archive reported a problem for.
    [[nodiscard]] std::uint64_t problem_entries() const noexcept { return problem_entries_; }
    // Changes whenever an archive is opened.
    [[nodiscard]] std::uint64_t archive_generation() const noexcept { return archive_generation_; }

    engine::ExtractOptions extract_options; // archive/select are filled in by start_extract
    bool start_extract(bool selection_only);
    bool start_verify(bool structure_only);
    // Writes a whole copy of a damaged archive beside it, from its recovery
    // record. The archive need not be open: too much may be damaged for that.
    bool start_repair(const std::filesystem::path& archive);
    struct UpdatePreview {
        std::filesystem::path archive;
        std::vector<std::filesystem::path> inputs;
        bool check_content = false;
        bool keep_deleted = false;
        std::string profile_key;
        engine::UpdateReport report;
    };
    // Updates an existing archive from current files/folders. `dry_run` previews
    // what will change without modifying the archive on disk. New content is
    // compressed with the profile that the archive names, or, without
    // `archive_profile`, with the working profile.
    bool start_update(const std::filesystem::path& archive, const std::vector<std::filesystem::path>& inputs,
                      bool dry_run = false, bool check_content = false, bool keep_deleted = false,
                      bool archive_profile = true,
                      const std::shared_ptr<const archive::SecretBytes>& secret = {});
    [[nodiscard]] const std::optional<UpdatePreview>& last_update_preview() const noexcept {
        return last_update_preview_;
    }
    [[nodiscard]] std::string update_profile_key(bool archive_profile) const;
    [[nodiscard]] std::uint64_t update_preview_generation() const noexcept {
        return update_preview_generation_;
    }
    void clear_update_preview() { last_update_preview_.reset(); }
    [[nodiscard]] const std::optional<engine::UpdateReport>& last_update() const noexcept {
        return last_update_;
    }
    [[nodiscard]] std::uint64_t update_generation() const noexcept { return update_generation_; }
    [[nodiscard]] const std::optional<engine::ExtractReport>& last_extract() const noexcept {
        return last_extract_;
    }
    // engine::item_notes of the last extraction, each item's joined by "; ".
    [[nodiscard]] const std::vector<std::string>& extract_notes() const noexcept { return extract_notes_; }
    // Counts the extraction results received (each new last_extract()).
    [[nodiscard]] std::uint64_t extract_generation() const noexcept { return extract_generation_; }
    [[nodiscard]] const std::optional<engine::VerifyReport>& last_verify() const noexcept {
        return last_verify_;
    }
    // Writes the last extraction report as JSON.
    Status export_extract_report(const std::filesystem::path& file) const;

    // ---- jobs. Creation, extraction, verification, analysis,
    // and self-tests are queued and started up to settings().queue.
    // max_concurrent_jobs at a time; opening an archive starts at once.
    // Queued and running jobs in the order they run (running first).
    [[nodiscard]] std::vector<JobInfo> jobs() const;
    // Finished jobs, oldest first, at most kHistoryLimit.
    [[nodiscard]] const std::vector<JobInfo>& history() const noexcept { return history_; }
    static constexpr std::size_t kHistoryLimit = 200;
    [[nodiscard]] bool busy() const noexcept { return !jobs_.empty(); }
    // The first running job (of `kind`, unless none); kind none when idle.
    [[nodiscard]] JobStatus status(JobKind kind = JobKind::none) const;
    [[nodiscard]] JobStatus job_status(std::uint64_t id) const; // kind none unless running
    [[nodiscard]] Dashboard dashboard() const;
    // Notices of jobs that finished (done or failed, not cancelled) after
    // running at least settings().gui.notify_after_seconds, oldest first;
    // each is returned once.
    [[nodiscard]] std::vector<Notification> take_notifications() { return std::exchange(notifications_, {}); }
    int next_priority = 0;                             // given to jobs queued from now on
    bool set_priority(std::uint64_t id, int priority); // queued jobs only
    // A queued job is dropped; a running one stops at its next safe point
    // (partial output is removed by the engine).
    bool cancel_job(std::uint64_t id);
    void cancel();                     // every queued and running job
    bool retry_job(std::uint64_t id);  // queues a finished job of this session again
    bool resume_job(std::uint64_t id); // continues an interrupted extraction (ExistingPolicy::resume)
    // Paused: running jobs finish, queued ones wait. A failed job pauses the
    // queue when settings().queue.continue_on_error is off.
    void pause_queue(bool paused);
    [[nodiscard]] bool queue_paused() const noexcept { return paused_; }
    [[nodiscard]] Result<std::string> job_report(std::uint64_t id) const;
    Status export_report(std::uint64_t id, const std::filesystem::path& file) const;
    void clear_history();

    // ---- live monitor
    // Pauses or resumes a job at its next safe point (opening an archive has
    // none); a queued job holds at its first one once it starts. Cancel works
    // while paused.
    bool pause_job(std::uint64_t id, bool pause);
    // Adds a sample: throughput since the previous one, process use, and the
    // running jobs' memory, output, and temporary storage. Keeps the last
    // kMonitorSamples.
    void sample_monitor(double t, std::uint64_t resident_bytes, double cpu_percent);
    [[nodiscard]] const std::deque<MonitorSample>& monitor() const noexcept { return monitor_; }
    static constexpr std::size_t kMonitorSamples = 600;
    // Running job `id` (0: the first running job), else the job that
    // finished last; nothing before any job ran.
    [[nodiscard]] std::optional<JobStatistics> job_statistics(std::uint64_t id = 0) const;
    // Blocks until running jobs, the jobs they let start, and the input scan
    // finish (tests and shutdown only).
    void wait_idle();
    // Blocks until job `id` is parked at a safe pause point (tests only).
    bool wait_job_paused(std::uint64_t id, std::chrono::milliseconds timeout = std::chrono::seconds(20));

    // ---- messages. Every message is kept for the log viewer (the last
    // kMessageLimit); those at or above settings().logging.level are also
    // appended to the rotating diagnostic log in log_dir().
    [[nodiscard]] const std::deque<Message>& messages() const noexcept { return messages_; }
    static constexpr std::size_t kMessageLimit = 2000;
    // Queued and running jobs (opening an archive not counted); more are refused.
    static constexpr std::size_t kMaxJobs = 1000;
    void message(Level l, std::string text);
    void clear_messages() { messages_.clear(); }
    [[nodiscard]] std::filesystem::path log_dir() const { return log_.dir(); }
    [[nodiscard]] std::filesystem::path log_file() const { return log_.file(); }

private:
    using Work = std::function<JobOutcome(engine::Progress&, const std::stop_token&)>;
    using SecretRetry = std::function<void(Model&, const std::shared_ptr<const archive::SecretBytes>&)>;
    struct Job {
        JobInfo info;
        Work work;
        Work resume;              // extraction: the same job with the resume policy
        SecretRetry secret_retry; // encrypted job retry: asks for a fresh password, holds no secret
        std::filesystem::path secret_target;
        bool secret = false;          // drops work/resume closures immediately on finish so no secret lingers
        bool interactive = false;     // starts at once and is not kept in the history
        std::filesystem::path writes; // creation: the archive it writes
        std::unique_ptr<engine::Progress> progress = std::make_unique<engine::Progress>();
        StopThread worker;
    };
    std::uint64_t enqueue(JobKind kind, std::string title, std::string profile, Work work, Work resume = {},
                          bool interactive = false, std::filesystem::path writes = {}, bool secret = false,
                          SecretRetry secret_retry = {}, std::filesystem::path secret_target = {});
    void schedule();
    void launch(Job& j);
    [[nodiscard]] static JobStatus status_of(const Job& j);
    // The GUI's thread count (0: each profile's own) under the settings' ceiling.
    [[nodiscard]] unsigned job_threads() const;
    void finish(std::uint64_t id, JobOutcome outcome);
    void record(Job& j);
    bool defer_history_save_ = false; // set by cancel() while it records several jobs
    void load_history();
    void save_history();
    void rescan_inputs();

    std::filesystem::path config_dir_;
    std::function<void()> wake_;
    config::Settings settings_;
    std::vector<config::Profile> profiles_;
    std::string profile_name_;
    [[nodiscard]] const config::Profile* selected_profile() const;
    [[nodiscard]] std::map<std::string, CodecChoice> codecs_of(const config::Profile* p) const;
    [[nodiscard]] std::map<std::string, bool> transforms_of(const config::Profile* p) const;

    std::vector<InputItem> inputs_;
    InputTotals totals_;
    std::uint64_t scan_generation_ = 0;
    StopThread scan_thread_;

    std::optional<engine::CreateReport> last_create_;
    std::optional<engine::AnalysisReport> last_analysis_;
    std::string analysis_key_; // inputs and profiles the last analysis used
    [[nodiscard]] std::string analysis_key() const;
    std::optional<engine::SelftestReport> last_selftest_;
    std::optional<engine::BenchReport> last_bench_;
    std::vector<Notification> notifications_;
    std::filesystem::path archive_path_;
    std::shared_ptr<const archive::SecretBytes> archive_password_; // of the open archive, when encrypted
    std::filesystem::path password_wanted_;
    std::optional<engine::ArchiveSummary> summary_;
    std::vector<EntryRow> entries_;
    struct OpenedArchive; // the index and its content map
    std::shared_ptr<const OpenedArchive> opened_;
    std::vector<std::vector<std::size_t>> children_; // per parent
    std::uint64_t problem_entries_ = 0;
    std::uint64_t archive_generation_ = 0;
    void mark_problems(const engine::VerifyReport& r);
    std::optional<engine::ExtractReport> last_extract_;
    std::vector<std::string> extract_notes_;
    std::uint64_t extract_generation_ = 0;
    std::optional<engine::VerifyReport> last_verify_;
    std::optional<UpdatePreview> last_update_preview_;
    std::uint64_t update_preview_generation_ = 0;
    std::optional<engine::UpdateReport> last_update_;
    std::uint64_t update_generation_ = 0;
    struct PendingUpdate {
        std::filesystem::path archive;
        std::vector<std::filesystem::path> inputs;
        bool dry_run = false;
        bool check_content = false;
        bool keep_deleted = false;
        bool archive_profile = true;
    };
    std::optional<PendingUpdate> pending_update_;
    std::deque<Message> messages_;
    DiagnosticLog log_;
    bool log_failed_ = false; // a write failed; reported once

    std::mutex events_mutex_;
    std::vector<std::function<void(Model&)>> events_;

    std::vector<std::unique_ptr<Job>> jobs_; // queued and running, in queue order
    std::vector<JobInfo> history_;
    std::map<std::uint64_t, std::pair<Work, Work>> again_; // finished jobs of this session: retry, resume
    std::map<std::uint64_t, std::pair<std::filesystem::path, SecretRetry>> again_secret_;
    SecretRetry pending_password_action_;
    std::uint64_t next_id_ = 1;
    bool paused_ = false;
    // Applies settings_.queue.background_priority; called on the interface
    // thread, whose priority it keeps normal.
    void apply_priority();
    sysinfo::Priority priority_ = sysinfo::Priority::normal;

    std::deque<MonitorSample> monitor_;
    std::map<std::uint64_t, std::uint64_t> monitor_done_; // running job -> bytes at the previous sample
    double carry_compress_ = 0, carry_decompress_ = 0;    // bytes of jobs that finished since then
    std::optional<JobStatistics> last_stats_;
};

std::string format_bytes(std::uint64_t n);
std::string format_duration(double seconds);

} // namespace packer::gui
