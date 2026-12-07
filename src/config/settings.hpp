// Global settings and configuration storage (Section 29). Files are written
// atomically. A missing, corrupt, or newer-versioned file falls back to safe
// defaults; an unreadable file is preserved beside the original and the
// caller receives a notice to show the user.
#pragma once

#include "config/profile.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace packer::config {

inline constexpr int kSettingsSchemaVersion = 1;

struct Settings {
    int schema_version = kSettingsSchemaVersion;
    std::string default_profile = "Balanced";
    Profile::Resources resources; // global resource ceilings (see apply_resource_ceilings)
    // Folder for work files that have no destination of their own (benchmark
    // archives and extractions), UTF-8; empty: the system temporary folder.
    // Archives and restored files are always written under temporary names
    // in their destination folder and renamed into place.
    std::string temp_dir;
    struct Queue {
        std::uint32_t max_concurrent_jobs = 1;
        bool continue_on_error = true;
        // Jobs' threads below normal priority while the interface keeps
        // normal priority (sysinfo::Priority::background_jobs).
        bool background_priority = false;
        friend bool operator==(const Queue&, const Queue&) = default;
    } queue;
    struct Extraction {
        std::string overwrite = "ask"; // ask | skip | overwrite | rename
        bool restore_timestamps = true;
        bool restore_attributes = true;
        bool restore_security = false; // ACLs/ownership need explicit opt-in
        bool restore_alt_streams = true;
        bool restore_links = false;
        friend bool operator==(const Extraction&, const Extraction&) = default;
    } extraction;
    struct Verification {
        // Retained for schema_version 1 compatibility; extraction always
        // verifies every restored file against its BLAKE3-256 digest.
        bool verify_after_extract = true;
        friend bool operator==(const Verification&, const Verification&) = default;
    } verification;
    struct Gui {
        std::string theme = "dark"; // dark | light | high_contrast
        double font_scale = 1.0;
        // Completion and failure notices (Section 15.14) for jobs that ran at
        // least notify_after_seconds.
        bool notifications = true;
        std::uint32_t notify_after_seconds = 10;
        friend bool operator==(const Gui&, const Gui&) = default;
    } gui;
    // Diagnostic log files (Section 15.14): "<config>/logs", rotated by size.
    struct Logging {
        std::string level = "info"; // debug | info | warning | error: the least severe level written
        std::uint32_t max_file_kib = 1024;
        std::uint32_t max_files = 5; // the current file and older ones
        friend bool operator==(const Logging&, const Logging&) = default;
    } logging;
    // Exported reports (Section 24.1): with include_file_names off, file and
    // folder names are replaced (engine::report_without_names).
    struct Reports {
        bool include_file_names = true;
        friend bool operator==(const Reports&, const Reports&) = default;
    } reports;
    friend bool operator==(const Settings&, const Settings&) = default;
};

struct LoadResult {
    Settings settings;
    std::vector<std::string> notices; // to be shown to the user
};

std::string settings_to_json(const Settings& s);

// Lowers a job profile's thread, memory, and temporary-storage limits to the
// global ceilings: a ceiling of 0 imposes nothing, and a profile's 0
// (all processors, automatic 2 GiB, unlimited) takes the ceiling only when
// the ceiling is lower than what 0 stands for.
void apply_resource_ceilings(Profile::Resources& r, const Profile::Resources& ceilings,
                             unsigned logical_processors);
// Never fails: problems become notices and defaults are used.
LoadResult parse_settings(std::string_view json_text);
std::vector<Issue> validate_settings(const Settings& s);

struct ConfigLocation {
    std::filesystem::path dir;
    bool portable = false;
};
// Portable mode: a file named "portable.txt" (or legacy "packer.portable")
// beside the executable keeps configuration in "<exe dir>/config". Otherwise
// the per-user location: %APPDATA%\Packer, $XDG_CONFIG_HOME/packer
// (~/.config/packer), ~/Library/Application Support/Packer.
ConfigLocation config_location(const std::filesystem::path& executable_dir);

LoadResult load_settings_file(const std::filesystem::path& file);
Status save_settings_file(const std::filesystem::path& file, const Settings& s);

// Profiles are stored as "<dir>/profiles/<file-safe name>.json".
std::filesystem::path profile_path(const std::filesystem::path& config_dir, std::string_view name);
Result<ProfileParse> load_profile_file(const std::filesystem::path& file);
// Validates and writes atomically; refuses a profile with errors.
Status save_profile_file(const std::filesystem::path& file, const Profile& p, bool overwrite);
std::vector<Profile> load_user_profiles(const std::filesystem::path& config_dir,
                                        std::vector<std::string>& notices);
// The file holding user profile `name` (a profile file may have any name).
std::optional<std::filesystem::path> find_user_profile_file(const std::filesystem::path& config_dir,
                                                            std::string_view name);
// Renames a user profile (its name and file); built-in names are refused.
Status rename_user_profile(const std::filesystem::path& config_dir, std::string_view from,
                           std::string_view to);
// Deletes a user profile's file.
Status delete_user_profile(const std::filesystem::path& config_dir, std::string_view name);

// Moves an unreadable file aside ("<file>.unreadable-N") and returns the new name.
std::filesystem::path preserve_unreadable(const std::filesystem::path& file);

} // namespace packer::config
