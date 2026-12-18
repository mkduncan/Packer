#include "config/settings.hpp"

#include "core/unicode.hpp"
#include "filesystem/file.hpp"

#include <algorithm>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include <system_error>

namespace packer::config {

using nlohmann::json;

std::string settings_to_json(const Settings& s) {
    json j = json::object();
    j["schema_version"] = kSettingsSchemaVersion;
    j["default_profile"] = s.default_profile;
    j["temp_dir"] = s.temp_dir;
    j["resources"] = {{"max_memory_mib", s.resources.max_memory_mib},
                      {"max_threads", s.resources.max_threads},
                      {"max_temp_storage_mib", s.resources.max_temp_storage_mib}};
    j["queue"] = {{"max_concurrent_jobs", s.queue.max_concurrent_jobs},
                  {"continue_on_error", s.queue.continue_on_error},
                  {"background_priority", s.queue.background_priority}};
    j["extraction"] = {{"overwrite", s.extraction.overwrite},
                       {"restore_timestamps", s.extraction.restore_timestamps},
                       {"restore_attributes", s.extraction.restore_attributes},
                       {"restore_security", s.extraction.restore_security},
                       {"restore_alt_streams", s.extraction.restore_alt_streams},
                       {"restore_links", s.extraction.restore_links}};
    j["verification"] = {{"verify_after_extract", s.verification.verify_after_extract}};
    j["gui"] = {{"theme", s.gui.theme},
                {"font_scale", s.gui.font_scale},
                {"notifications", s.gui.notifications},
                {"notify_after_seconds", s.gui.notify_after_seconds}};
    j["logging"] = {{"level", s.logging.level},
                    {"max_file_kib", s.logging.max_file_kib},
                    {"max_files", s.logging.max_files}};
    j["reports"] = {{"include_file_names", s.reports.include_file_names}};
    return j.dump(2) + "\n";
}

namespace {

template <typename T>
void read(const json& o, const char* key, T& out, std::vector<std::string>& notices,
          const std::string& section) {
    const auto it = o.find(key);
    if (it == o.end())
        return;
    bool ok = false;
    if constexpr (std::is_same_v<T, bool>) {
        ok = it->is_boolean();
        if (ok)
            out = it->template get<bool>();
    } else if constexpr (std::is_same_v<T, std::string>) {
        ok = it->is_string();
        if (ok)
            out = it->template get<std::string>();
    } else if constexpr (std::is_same_v<T, double>) {
        ok = it->is_number();
        if (ok)
            out = it->template get<double>();
    } else {
        ok = it->is_number_unsigned() && it->template get<std::uint64_t>() <= std::numeric_limits<T>::max();
        if (ok)
            out = static_cast<T>(it->template get<std::uint64_t>());
    }
    if (!ok)
        notices.push_back("settings: " + section + "." + key + " has an invalid value; using the default");
}

} // namespace

LoadResult parse_settings(std::string_view text) {
    LoadResult r;
    json doc = json::parse(text.begin(), text.end(), nullptr, false, false);
    if (doc.is_discarded() || !doc.is_object()) {
        r.notices.push_back("settings file is not valid JSON; defaults are in use");
        return r;
    }
    const auto sv = doc.find("schema_version");
    if (sv == doc.end() || !sv->is_number_integer()) {
        r.notices.push_back("settings file has no schema_version; defaults are in use");
        return r;
    }
    if (sv->get<std::int64_t>() > kSettingsSchemaVersion) {
        r.notices.push_back("settings file was written by a newer version (schema " +
                            std::to_string(sv->get<std::int64_t>()) + "); defaults are in use");
        return r;
    }
    Settings& s = r.settings;
    auto section = [&](const char* name) -> const json* {
        auto it = doc.find(name);
        if (it == doc.end())
            return nullptr;
        if (!it->is_object()) {
            r.notices.push_back(std::string("settings: ") + name + " is not an object; using defaults");
            return nullptr;
        }
        return &*it;
    };
    read(doc, "default_profile", s.default_profile, r.notices, "settings");
    read(doc, "temp_dir", s.temp_dir, r.notices, "settings");
    if (const json* o = section("resources")) {
        read(*o, "max_memory_mib", s.resources.max_memory_mib, r.notices, "resources");
        read(*o, "max_threads", s.resources.max_threads, r.notices, "resources");
        read(*o, "max_temp_storage_mib", s.resources.max_temp_storage_mib, r.notices, "resources");
    }
    if (const json* o = section("queue")) {
        read(*o, "max_concurrent_jobs", s.queue.max_concurrent_jobs, r.notices, "queue");
        read(*o, "continue_on_error", s.queue.continue_on_error, r.notices, "queue");
        read(*o, "background_priority", s.queue.background_priority, r.notices, "queue");
    }
    if (const json* o = section("extraction")) {
        read(*o, "overwrite", s.extraction.overwrite, r.notices, "extraction");
        read(*o, "restore_timestamps", s.extraction.restore_timestamps, r.notices, "extraction");
        read(*o, "restore_attributes", s.extraction.restore_attributes, r.notices, "extraction");
        read(*o, "restore_security", s.extraction.restore_security, r.notices, "extraction");
        read(*o, "restore_alt_streams", s.extraction.restore_alt_streams, r.notices, "extraction");
        read(*o, "restore_links", s.extraction.restore_links, r.notices, "extraction");
    }
    if (const json* o = section("verification"))
        read(*o, "verify_after_extract", s.verification.verify_after_extract, r.notices, "verification");
    if (const json* o = section("gui")) {
        read(*o, "theme", s.gui.theme, r.notices, "gui");
        read(*o, "font_scale", s.gui.font_scale, r.notices, "gui");
        read(*o, "notifications", s.gui.notifications, r.notices, "gui");
        read(*o, "notify_after_seconds", s.gui.notify_after_seconds, r.notices, "gui");
    }
    if (const json* o = section("logging")) {
        read(*o, "level", s.logging.level, r.notices, "logging");
        read(*o, "max_file_kib", s.logging.max_file_kib, r.notices, "logging");
        read(*o, "max_files", s.logging.max_files, r.notices, "logging");
    }
    if (const json* o = section("reports"))
        read(*o, "include_file_names", s.reports.include_file_names, r.notices, "reports");
    // Invalid values are replaced individually by their defaults.
    const Settings d;
    for (const auto& issue : validate_settings(s)) {
        r.notices.push_back("settings: " + issue.path + ": " + issue.message + "; using the default");
        if (issue.path == "extraction.overwrite")
            s.extraction.overwrite = d.extraction.overwrite;
        if (issue.path == "temp_dir")
            s.temp_dir = d.temp_dir;
        if (issue.path == "gui.theme")
            s.gui.theme = d.gui.theme;
        if (issue.path == "gui.font_scale")
            s.gui.font_scale = d.gui.font_scale;
        if (issue.path == "gui.notify_after_seconds")
            s.gui.notify_after_seconds = d.gui.notify_after_seconds;
        if (issue.path == "queue.max_concurrent_jobs")
            s.queue.max_concurrent_jobs = d.queue.max_concurrent_jobs;
        if (issue.path == "resources.max_threads")
            s.resources.max_threads = d.resources.max_threads;
        if (issue.path == "resources.max_memory_mib")
            s.resources.max_memory_mib = d.resources.max_memory_mib;
        if (issue.path == "logging.level")
            s.logging.level = d.logging.level;
        if (issue.path == "logging.max_file_kib")
            s.logging.max_file_kib = d.logging.max_file_kib;
        if (issue.path == "logging.max_files")
            s.logging.max_files = d.logging.max_files;
    }
    return r;
}

void apply_resource_ceilings(Profile::Resources& r, const Profile::Resources& c,
                             unsigned logical_processors) {
    const unsigned all = std::max(1u, logical_processors);
    if (c.max_threads && (r.max_threads ? r.max_threads > c.max_threads : c.max_threads < all))
        r.max_threads = c.max_threads;
    if (c.max_memory_mib &&
        (r.max_memory_mib ? r.max_memory_mib > c.max_memory_mib : c.max_memory_mib < 2048))
        r.max_memory_mib = c.max_memory_mib;
    if (c.max_temp_storage_mib &&
        (r.max_temp_storage_mib == 0 || r.max_temp_storage_mib > c.max_temp_storage_mib))
        r.max_temp_storage_mib = c.max_temp_storage_mib;
}

std::vector<Issue> validate_settings(const Settings& s) {
    std::vector<Issue> v;
    const auto& o = s.extraction.overwrite;
    if (o != "ask" && o != "skip" && o != "overwrite" && o != "rename")
        v.push_back({Severity::error, "extraction.overwrite", "must be ask, skip, overwrite, or rename"});
    if (s.gui.theme != "dark" && s.gui.theme != "light" && s.gui.theme != "high_contrast")
        v.push_back({Severity::error, "gui.theme", "must be dark, light, or high_contrast"});
    if (!(s.gui.font_scale >= 0.5 && s.gui.font_scale <= 4.0))
        v.push_back({Severity::error, "gui.font_scale", "must be between 0.5 and 4"});
    if (s.gui.notify_after_seconds > 86400)
        v.push_back({Severity::error, "gui.notify_after_seconds", "must be at most 86400"});
    const auto& lv = s.logging.level;
    if (lv != "debug" && lv != "info" && lv != "warning" && lv != "error")
        v.push_back({Severity::error, "logging.level", "must be debug, info, warning, or error"});
    if (s.logging.max_file_kib < 16 || s.logging.max_file_kib > 65536)
        v.push_back({Severity::error, "logging.max_file_kib", "must be between 16 and 65536"});
    if (s.logging.max_files < 1 || s.logging.max_files > 50)
        v.push_back({Severity::error, "logging.max_files", "must be between 1 and 50"});
    if (s.queue.max_concurrent_jobs < 1 || s.queue.max_concurrent_jobs > 64)
        v.push_back({Severity::error, "queue.max_concurrent_jobs", "must be between 1 and 64"});
    if (s.resources.max_threads > 1024)
        v.push_back({Severity::error, "resources.max_threads", "must be at most 1024"});
    if (s.resources.max_memory_mib != 0 && s.resources.max_memory_mib < 64)
        v.push_back({Severity::error, "resources.max_memory_mib", "must be 0 (automatic) or at least 64"});
    if (!s.temp_dir.empty() &&
        (!unicode::is_valid_utf8(s.temp_dir) ||
         !std::filesystem::path(std::u8string(s.temp_dir.begin(), s.temp_dir.end())).is_absolute()))
        v.push_back(
            {Severity::error, "temp_dir", "must be empty (the system temporary folder) or an absolute path"});
    return v;
}

ConfigLocation config_location(const std::filesystem::path& exe_dir) {
    std::error_code ec;
    if (!exe_dir.empty() && (std::filesystem::exists(exe_dir / "portable.txt", ec) ||
                             std::filesystem::exists(exe_dir / "packer.portable", ec)))
        return {exe_dir / "config", true};
    auto env = [](const char* name) -> std::filesystem::path {
#if defined(_WIN32)
        wchar_t* v = nullptr;
        std::size_t n = 0;
        std::wstring wname(name, name + std::char_traits<char>::length(name));
        if (_wdupenv_s(&v, &n, wname.c_str()) != 0 || !v)
            return {};
        std::filesystem::path p(v);
        std::free(v);
        return p;
#else
        // NOLINTNEXTLINE(concurrency-mt-unsafe): startup lookup; no POSIX mt-safe getenv
        const char* v = std::getenv(name);
        return v && *v ? std::filesystem::path(v) : std::filesystem::path();
#endif
    };
#if defined(_WIN32)
    if (auto p = env("APPDATA"); !p.empty())
        return {p / "Packer", false};
#elif defined(__APPLE__)
    if (auto p = env("HOME"); !p.empty())
        return {p / "Library" / "Application Support" / "Packer", false};
#else
    if (auto p = env("XDG_CONFIG_HOME"); !p.empty())
        return {p / "packer", false};
    if (auto p = env("HOME"); !p.empty())
        return {p / ".config" / "packer", false};
#endif
    return {exe_dir / "config", true};
}

std::filesystem::path preserve_unreadable(const std::filesystem::path& file) {
    std::error_code ec;
    for (int i = 1; i < 1000; ++i) {
        auto target = file;
        target += ".unreadable-" + std::to_string(i);
        if (std::filesystem::exists(target, ec))
            continue;
        std::filesystem::rename(file, target, ec);
        return ec ? std::filesystem::path() : target;
    }
    return {};
}

LoadResult load_settings_file(const std::filesystem::path& file) {
    std::error_code ec;
    if (!std::filesystem::exists(file, ec))
        return {};
    Bytes data;
    if (auto s = fs::read_whole_file(file, data, 16u << 20); !s) {
        LoadResult r;
        r.notices.push_back("settings could not be read (" + s.error().message + "); defaults are in use");
        return r;
    }
    LoadResult r = parse_settings(as_string_view(data));
    // A file that could not be used at all is preserved so that nothing the
    // user wrote is silently lost.
    if (!r.notices.empty() && r.settings == Settings{}) {
        const auto kept = preserve_unreadable(file);
        if (!kept.empty())
            r.notices.push_back("the unreadable file was preserved as " + kept.filename().string());
    }
    return r;
}

Status save_settings_file(const std::filesystem::path& file, const Settings& s) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec)
        return make_error(ErrorCode::io,
                          "cannot create " + file.parent_path().string() + ": " + ec.message());
    const std::string text = settings_to_json(s);
    return fs::write_file_atomic(file, as_bytes(text), true);
}

std::filesystem::path profile_path(const std::filesystem::path& dir, std::string_view name) {
    std::string safe;
    for (unsigned char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_')
            safe += static_cast<char>(c);
        else if (c == ' ' || c == '.')
            safe += '_';
        else {
            static constexpr char hex[] = "0123456789abcdef";
            safe += '%';
            safe += hex[c >> 4];
            safe += hex[c & 15];
        }
    }
    if (safe.empty())
        safe = "_";
    return dir / "profiles" / (safe + ".json");
}

Result<ProfileParse> load_profile_file(const std::filesystem::path& file) {
    Bytes data;
    PACKER_TRY_STATUS(fs::read_whole_file(file, data, 16u << 20));
    return parse_profile(as_string_view(data));
}

Status save_profile_file(const std::filesystem::path& file, const Profile& p, bool overwrite) {
    const auto issues = validate_profile(p);
    if (has_errors(issues))
        return make_error(ErrorCode::invalid_argument, "profile is invalid:\n" + format_issues(issues));
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    if (ec)
        return make_error(ErrorCode::io,
                          "cannot create " + file.parent_path().string() + ": " + ec.message());
    const std::string text = profile_to_json(p);
    return fs::write_file_atomic(file, as_bytes(text), overwrite);
}

std::optional<std::filesystem::path> find_user_profile_file(const std::filesystem::path& dir,
                                                            std::string_view name) {
    std::error_code ec;
    const auto pdir = dir / "profiles";
    if (!std::filesystem::is_directory(pdir, ec))
        return std::nullopt;
    for (const auto& de : std::filesystem::directory_iterator(pdir, ec)) {
        if (de.path().extension() != ".json")
            continue;
        if (auto r = load_profile_file(de.path()); r && r->profile.name == name)
            return de.path();
    }
    return std::nullopt;
}

Status rename_user_profile(const std::filesystem::path& dir, std::string_view from, std::string_view to) {
    if (to.empty())
        return make_error(ErrorCode::invalid_argument, "the new name is empty");
    if (find_builtin(to))
        return make_error(ErrorCode::invalid_argument,
                          "'" + std::string(to) + "' is a built-in profile name");
    if (find_user_profile_file(dir, to))
        return make_error(ErrorCode::already_exists, "a profile named '" + std::string(to) + "' exists");
    const auto file = find_user_profile_file(dir, from);
    if (!file)
        return make_error(ErrorCode::not_found, "no user profile named '" + std::string(from) + "'");
    PACKER_TRY_ASSIGN(ProfileParse parsed, load_profile_file(*file));
    parsed.profile.name = std::string(to);
    PACKER_TRY_STATUS(save_profile_file(profile_path(dir, to), parsed.profile, false));
    std::error_code ec;
    if (!std::filesystem::remove(*file, ec) || ec)
        return make_error(ErrorCode::io, "renamed, but the old file could not be removed: " + ec.message());
    return {};
}

Status delete_user_profile(const std::filesystem::path& dir, std::string_view name) {
    const auto file = find_user_profile_file(dir, name);
    if (!file)
        return make_error(ErrorCode::not_found, "no user profile named '" + std::string(name) + "'");
    std::error_code ec;
    if (!std::filesystem::remove(*file, ec) || ec)
        return make_error(ErrorCode::io, "cannot delete the profile file: " + ec.message());
    return {};
}

std::vector<Profile> load_user_profiles(const std::filesystem::path& dir, std::vector<std::string>& notices) {
    std::vector<Profile> out;
    std::error_code ec;
    const auto pdir = dir / "profiles";
    if (!std::filesystem::is_directory(pdir, ec))
        return out;
    std::vector<std::filesystem::path> files;
    for (const auto& de : std::filesystem::directory_iterator(pdir, ec))
        if (de.path().extension() == ".json")
            files.push_back(de.path());
    std::sort(files.begin(), files.end());
    auto norm = [](std::string s) {
        for (auto& ch : s)
            ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
        std::replace(s.begin(), s.end(), ' ', '-');
        return s;
    };
    std::vector<std::pair<std::string, std::string>> seen; // (normalized name, filename)
    for (const auto& file : files) {
        auto r = load_profile_file(file);
        if (!r) {
            notices.push_back("profile " + file.filename().string() + " ignored: " + r.error().message);
            continue;
        }
        for (const auto& i : r->issues)
            notices.push_back("profile " + file.filename().string() + ": " + i.path + ": " + i.message);
        const std::string key = norm(r->profile.name);
        if (find_builtin(r->profile.name)) {
            notices.push_back("profile " + file.filename().string() + " ignored: name '" + r->profile.name +
                              "' shadows a built-in profile");
            continue;
        }
        bool duplicate = false;
        for (const auto& [prev_key, prev_file] : seen)
            if (prev_key == key) {
                notices.push_back("profile " + file.filename().string() +
                                  " ignored: duplicate profile name '" + r->profile.name + "' (also in " +
                                  prev_file + ")");
                duplicate = true;
                break;
            }
        if (duplicate)
            continue;
        seen.emplace_back(key, file.filename().string());
        r->profile.builtin = false;
        out.push_back(std::move(r->profile));
    }
    return out;
}

} // namespace packer::config
