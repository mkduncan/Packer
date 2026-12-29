#include "gui/model.hpp"

#include "archive/format.hpp"
#include "archive/reader.hpp"
#include "core/build_info.hpp"
#include "core/notices.hpp"
#include "core/system_info.hpp"
#include "core/unicode.hpp"
#include "engine/policy.hpp"
#include "engine/repair.hpp"
#include "engine/report_json.hpp"
#include "filesystem/file.hpp"
#include "filesystem/scan.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <exception>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <string_view>
#include <unordered_map>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace packer::gui {
namespace {

// Codecs the algorithm manager lists: every registry codec except store,
// including ones this build cannot run (shown with the reason).
bool is_codec(const MethodEntry& e) {
    return e.info.kind == MethodKind::codec && e.info.key != "store";
}

bool is_transformation(const MethodEntry& e) {
    return e.info.kind == MethodKind::filter || e.info.kind == MethodKind::transform;
}

bool icontains(std::string_view hay, std::string_view needle) {
    auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
                       [&](char a, char b) { return lower(a) == lower(b); }) != hay.end();
}

std::string display_of(const std::filesystem::path& p) {
    return engine::path_text(p);
}

std::filesystem::path settings_file(const std::filesystem::path& dir) {
    return dir / "settings.json";
}
std::filesystem::path jobs_dir(const std::filesystem::path& dir) {
    return dir / "jobs";
}
std::filesystem::path report_file(const std::filesystem::path& dir, std::uint64_t id) {
    return jobs_dir(dir) / std::format("{}.json", id);
}

std::int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

JobState failed_or_cancelled(const Error& e) {
    return e.code == ErrorCode::cancelled ? JobState::cancelled : JobState::failed;
}

bool is_archive_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::array<char, archive::kHeaderMagic.size()> head{};
    if (!f.read(head.data(), static_cast<std::streamsize>(head.size())))
        return false;
    return std::equal(head.begin(), head.end(), archive::kHeaderMagic.begin(),
                      [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; });
}

// True when `p` lies inside folder `dir` (both absolute and normalized).
bool is_within(const std::filesystem::path& p, const std::filesystem::path& dir) {
    auto a = p.begin(), b = dir.begin();
    for (; b != dir.end() && !b->empty(); ++a, ++b) {
        if (a == p.end())
            return false;
#if defined(_WIN32)
        const auto& x = a->native();
        const auto& y = b->native();
        if (CompareStringOrdinal(x.data(), static_cast<int>(x.size()), y.data(), static_cast<int>(y.size()),
                                 TRUE) != CSTR_EQUAL)
            return false;
#else
        if (*a != *b)
            return false;
#endif
    }
    return a != p.end();
}

// Temporary files a killed earlier run left (crash recovery).
void leftover_messages(Model& m, const std::vector<fs::Leftover>& v) {
    for (const auto& l : v) {
        if (l.removed)
            m.message(Level::info,
                      "Removed the temporary file " + display_of(l.path) + " a killed earlier run left");
        else
            m.message(Level::warning, "Kept the temporary file " + display_of(l.path) +
                                          " a killed earlier run left: " + l.reason);
    }
}

} // namespace

const char* job_kind_name(JobKind k) noexcept {
    switch (k) {
    case JobKind::none:
        return "idle";
    case JobKind::create:
        return "create";
    case JobKind::extract:
        return "extract";
    case JobKind::verify:
        return "verify";
    case JobKind::open_archive:
        return "open";
    case JobKind::analyze:
        return "analyze";
    case JobKind::selftest:
        return "self-test";
    case JobKind::bench:
        return "benchmark";
    case JobKind::repair:
        return "repair";
    case JobKind::update:
        return "update";
    }
    return "?";
}

const char* job_state_name(JobState s) noexcept {
    switch (s) {
    case JobState::queued:
        return "queued";
    case JobState::running:
        return "running";
    case JobState::done:
        return "done";
    case JobState::failed:
        return "failed";
    case JobState::cancelled:
        return "cancelled";
    }
    return "?";
}

std::string format_bytes(std::uint64_t n) {
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
    double v = static_cast<double>(n);
    int u = 0;
    while (v >= 1024.0 && u < 5) {
        v /= 1024.0;
        ++u;
    }
    return u == 0 ? std::format("{} B", n) : std::format("{:.2f} {}", v, units[u]);
}

std::string format_duration(double s) {
    if (s < 0)
        return "-";
    const auto t = static_cast<std::uint64_t>(std::llround(s));
    if (t < 60)
        return std::format("{} s", t);
    if (t < 3600)
        return std::format("{}:{:02}", t / 60, t % 60);
    return std::format("{}:{:02}:{:02}", t / 3600, (t / 60) % 60, t % 60);
}

const char* level_name(Level l) noexcept {
    switch (l) {
    case Level::debug:
        return "debug";
    case Level::info:
        return "info";
    case Level::warning:
        return "warning";
    case Level::error:
        return "error";
    }
    return "info";
}

std::optional<Level> parse_level(std::string_view name) {
    for (const Level l : {Level::debug, Level::info, Level::warning, Level::error})
        if (name == level_name(l))
            return l;
    return std::nullopt;
}

AboutInfo about_info() {
    return {build_info::product_name, build_info::version, build_info::license, build_info::repository,
            notices::third_party_notices()};
}

Model::Model(std::filesystem::path config_dir, std::function<void()> wake)
    : config_dir_(std::move(config_dir)), wake_(std::move(wake)), log_(config_dir_ / "logs", 1u << 20, 5) {
    auto loaded = config::load_settings_file(settings_file(config_dir_));
    settings_ = std::move(loaded.settings);
    log_.set_limits(std::uint64_t{settings_.logging.max_file_kib} << 10, settings_.logging.max_files);
    apply_priority();
    message(Level::info, std::format("{} {} started; configuration in {}", build_info::product_name,
                                     build_info::version, display_of(config_dir_)));
    for (auto& n : loaded.notices)
        message(Level::warning, std::move(n));
    reload_profiles();
    std::string name = settings_.default_profile;
    if (std::none_of(profiles_.begin(), profiles_.end(), [&](const auto& p) { return p.name == name; }))
        name = "Balanced";
    select_profile(std::move(name));
    if (settings_.extraction.overwrite == "skip")
        extract_options.existing = engine::ExistingPolicy::skip;
    else if (settings_.extraction.overwrite == "overwrite")
        extract_options.existing = engine::ExistingPolicy::overwrite;
    else if (settings_.extraction.overwrite == "rename") {
        extract_options.existing = engine::ExistingPolicy::fail;
        extract_options.collisions = engine::CollisionPolicy::rename;
    } else {
        extract_options.existing = engine::ExistingPolicy::fail;
    }
    extract_options.links =
        settings_.extraction.restore_links ? engine::LinkPolicy::restore : engine::LinkPolicy::skip;
    extract_options.metadata.timestamps = settings_.extraction.restore_timestamps;
    extract_options.metadata.attributes = settings_.extraction.restore_attributes;
    extract_options.metadata.security = settings_.extraction.restore_security;
    extract_options.alt_streams = settings_.extraction.restore_alt_streams;
    load_history();
}

Model::~Model() {
    auto report = [&](std::string_view detail) noexcept {
        try {
            if (auto w = log_.write("error", std::chrono::system_clock::now(), detail); !w) {
                (void)std::fprintf(stderr, "packer-gui shutdown error: %.*s (log write failed: %s)\n",
                                   static_cast<int>(detail.size()), detail.data(), w.error().message.c_str());
                (void)std::fflush(stderr);
            }
        } catch (...) {
            (void)std::fprintf(stderr, "packer-gui shutdown error: %.*s (logging threw)\n",
                               static_cast<int>(detail.size()), detail.data());
            (void)std::fflush(stderr);
        }
    };
    try {
        cancel();
        wait_idle();
    } catch (const std::exception& e) {
        report(e.what());
    } catch (...) {
        report("unknown exception during GUI model shutdown");
    }
}

void Model::post(std::function<void(Model&)> event) {
    {
        std::lock_guard lock(events_mutex_);
        events_.push_back(std::move(event));
    }
    if (wake_)
        wake_();
}

bool Model::poll() {
    std::vector<std::function<void(Model&)>> ev;
    {
        std::lock_guard lock(events_mutex_);
        ev.swap(events_);
    }
    for (auto& e : ev)
        e(*this);
    return !ev.empty();
}

void Model::message(Level l, std::string text) {
    Message msg{l, std::move(text)};
    if (l >= parse_level(settings_.logging.level).value_or(Level::info)) {
        if (auto w = log_.write(level_name(l), msg.when, msg.text); !w && !log_failed_) {
            log_failed_ = true; // reported once, not written to the log
            messages_.push_back(
                {Level::warning, "The diagnostic log is not being written: " + w.error().message});
        }
    }
    messages_.push_back(std::move(msg));
    while (messages_.size() > kMessageLimit)
        messages_.pop_front();
}

void Model::update_settings(const config::Settings& s) {
    const auto issues = config::validate_settings(s);
    if (config::has_errors(issues)) {
        message(Level::error, "settings not saved: " + config::format_issues(issues));
        return;
    }
    settings_ = s;
    log_.set_limits(std::uint64_t{settings_.logging.max_file_kib} << 10, settings_.logging.max_files);
    apply_priority();
    if (auto r = config::save_settings_file(settings_file(config_dir_), settings_); !r)
        message(Level::error, "cannot save settings: " + r.error().message);
}

void Model::apply_priority() {
    const auto p =
        settings_.queue.background_priority ? sysinfo::Priority::background_jobs : sysinfo::Priority::normal;
    if (p == priority_)
        return;
    if (auto st = sysinfo::set_process_priority(p); !st) {
        message(Level::warning, "job priority not changed: " + st.error().message);
        return;
    }
    priority_ = p;
}

void Model::reload_profiles() {
    profiles_ = config::builtin_profiles();
    std::vector<std::string> notices;
    for (auto& p : config::load_user_profiles(config_dir_, notices))
        profiles_.push_back(std::move(p));
    for (auto& n : notices)
        message(Level::warning, std::move(n));
}

// ------------------------------------------------------------------ inputs

void Model::add_inputs(const std::vector<std::filesystem::path>& paths) {
    bool changed = false;
    for (const auto& raw : paths) {
        std::error_code ec;
        const auto abs = std::filesystem::absolute(raw, ec).lexically_normal();
        const auto st = std::filesystem::symlink_status(abs, ec);
        if (ec || !std::filesystem::exists(st)) {
            message(Level::error, "'" + display_of(raw) + "' does not exist; not added");
            continue;
        }
        if (std::any_of(inputs_.begin(), inputs_.end(), [&](const InputItem& i) { return i.path == abs; }))
            continue;
        inputs_.push_back({abs, display_of(abs), std::filesystem::is_directory(st)});
        changed = true;
    }
    if (!changed)
        return;
    if (output.empty() && !inputs_.empty()) {
        const auto& first = inputs_.front().path;
        auto stem = first.filename();
        if (stem.empty())
            stem = "archive";
        output = first.parent_path() /
                 std::filesystem::path(stem.native() + std::filesystem::path(".pkra").native());
    }
    rescan_inputs();
}

void Model::remove_input(std::size_t i) {
    if (i >= inputs_.size())
        return;
    inputs_.erase(inputs_.begin() + static_cast<std::ptrdiff_t>(i));
    rescan_inputs();
}

void Model::clear_inputs() {
    inputs_.clear();
    rescan_inputs();
}

void Model::rescan_inputs() {
    const std::uint64_t gen = ++scan_generation_;
    totals_ = {};
    if (inputs_.empty()) {
        totals_.ready = true;
        return;
    }
    std::vector<std::filesystem::path> roots;
    roots.reserve(inputs_.size());
    for (const auto& i : inputs_)
        roots.push_back(i.path);
    // A newer selection supersedes a running scan: stop it and start over.
    if (scan_thread_.joinable()) {
        scan_thread_.request_stop();
        scan_thread_.join();
    }
    scan_thread_ = start_stop_thread([this, gen, roots = std::move(roots)](const std::stop_token& st) {
        fs::ScanOptions so;
        so.capture_security = so.capture_ownership = so.capture_xattrs = false;
        auto r = fs::scan(roots, so, st, {});
        InputTotals t;
        t.ready = true;
        std::string error;
        if (r) {
            t.bytes = r->total_bytes;
            t.files = r->files;
            t.directories = r->directories;
            t.links = r->links;
            t.issues = r->issues.size();
            std::map<std::string, std::uint64_t> by_ext;
            for (const auto& e : r->entries) {
                if (e.entry.type != archive::EntryType::file)
                    continue;
                const auto dot = e.entry.name.rfind('.');
                std::string ext =
                    dot == std::string::npos || dot == 0 ? "(none)" : e.entry.name.substr(dot + 1);
                std::transform(ext.begin(), ext.end(), ext.begin(),
                               [](char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
                by_ext[ext] += e.entry.size;
            }
            t.types.assign(by_ext.begin(), by_ext.end());
            std::sort(t.types.begin(), t.types.end(),
                      [](const auto& a, const auto& b) { return a.second > b.second; });
        } else if (r.error().code != ErrorCode::cancelled) {
            error = r.error().message;
        } else {
            return;
        }
        post([gen, t = std::move(t), error](Model& m) {
            if (gen != m.scan_generation_)
                return; // superseded
            m.totals_ = t;
            if (!error.empty())
                m.message(Level::error, "cannot read inputs: " + error);
        });
    });
}

// ---------------------------------------------------------------- codecs

const char* codec_group_name(CodecGroup g) noexcept {
    switch (g) {
    case CodecGroup::all:
        return "All codecs";
    case CodecGroup::core:
        return "Core tier";
    case CodecGroup::extended:
        return "Extended tier";
    case CodecGroup::experimental:
        return "Experimental tier";
    case CodecGroup::stable_format:
        return "Stable public formats";
    }
    return "";
}

bool in_group(const MethodEntry& e, CodecGroup g) {
    switch (g) {
    case CodecGroup::all:
        return true;
    case CodecGroup::core:
        return e.info.tier == Tier::core;
    case CodecGroup::extended:
        return e.info.tier == Tier::extended;
    case CodecGroup::experimental:
        return e.info.tier == Tier::experimental;
    case CodecGroup::stable_format:
        return e.info.stable_public_format;
    }
    return false;
}

bool codec_matches(const MethodEntry& e, std::string_view query) {
    if (query.empty())
        return true;
    for (std::string_view f : {e.info.key, e.info.display_name, e.info.family, e.info.library, e.info.license,
                               e.info.suitable_for})
        if (icontains(f, query))
            return true;
    return false;
}

std::vector<std::string> codec_keys(std::string_view query, CodecGroup group) {
    std::vector<std::string> keys;
    for (const auto& e : Registry::instance().methods())
        if (is_codec(e) && in_group(e, group) && codec_matches(e, query))
            keys.emplace_back(e.info.key);
    return keys;
}

std::string level_range(const MethodInfo& info) {
    for (std::string_view k : {"level", "quality", "preset"})
        if (const auto i = param_index(info, k))
            return std::format("{} to {}", info.params[*i].min, info.params[*i].max);
    return "-";
}

// ---------------------------------------------------------------- creation

void Model::select_codec(std::string key) {
    codec = std::move(key);
}

const config::Profile* Model::selected_profile() const {
    auto it = std::find_if(profiles_.begin(), profiles_.end(),
                           [&](const auto& p) { return p.name == profile_name_; });
    return it == profiles_.end() ? nullptr : &*it;
}

std::vector<std::string> transform_keys() {
    std::vector<std::string> keys;
    for (const MethodKind kind : {MethodKind::filter, MethodKind::transform})
        for (const auto& e : Registry::instance().methods())
            if (e.info.kind == kind)
                keys.emplace_back(e.info.key);
    return keys;
}

const std::vector<TransformCategory>& transform_categories() {
    static const std::vector<TransformCategory> c = {
        {"Compressed-stream rebuilders",
         {"deflate-rebuild", "bzip2-rebuild", "zstd-rebuild", "lz4-rebuild", "xz-rebuild", "brotli-rebuild",
          "snappy-rebuild", "lzma-rebuild", "webp-rebuild", "jxl-rebuild"},
         ""},
        {"Preflate reconstruction",
         {"preflate"},
         "not integrated (D-0030); deflate-rebuild covers zlib, libdeflate, and Zopfli streams"},
        {"JPEG XL JPEG transcoding", {"jpeg-jxl"}, ""},
        {"Brunsli repacking", {"jpeg-brunsli"}, ""},
        {"MP3 repacking", {"packmp3"}, "packMP3 is LGPL-3.0 (L-005); MP3 uses generic compression"},
        {"Byte shuffling", {"byte-shuffle", "endian-swap"}, ""},
        {"Bit shuffling", {"bit-shuffle"}, ""},
        {"Delta encoding", {"delta", "delta-of-delta", "int-delta", "xor-delta"}, ""},
        {"Predictive coding",
         {"delta", "delta-of-delta", "int-delta", "png-unfilter", "image-filter", "wav-flac", "wav-takx"},
         ""},
        {"Executable BCJ filters",
         {"bcj-x86", "bcj2-x86", "bcj-arm", "bcj-armthumb", "bcj-arm64", "bcj-riscv", "bcj-ppc", "bcj-sparc",
          "bcj-ia64"},
         ""},
        {"Binary delta compression",
         {},
         "deduplication.similarity_detection (D-0036): similar files are coded "
         "against an earlier one with Zstandard or Brotli; Resources panel"},
        {"Structural decomposition", {"container-split"}, ""},
        {"Nested archive processing",
         {"container-split", "deflate-rebuild", "bzip2-rebuild", "zstd-rebuild", "lz4-rebuild", "xz-rebuild",
          "brotli-rebuild", "snappy-rebuild", "lzma-rebuild", "webp-rebuild", "jxl-rebuild"},
         ""},
        {"Format-aware text processing",
         {},
         "not implemented; text is routed to text-suited codecs (ppmd, brotli, lzma2)"},
        {"Image-specific processing",
         {"deflate-rebuild", "png-unfilter", "image-filter", "webp-rebuild", "jxl-rebuild", "jpeg-brunsli",
          "jpeg-jxl", "delta"},
         ""},
        {"Numerical-data preprocessing",
         {"delta", "delta-of-delta", "int-delta", "xor-delta", "byte-shuffle", "bit-shuffle", "endian-swap"},
         ""},
    };
    return c;
}

std::map<std::string, bool> Model::transforms_of(const config::Profile* p) const {
    std::map<std::string, bool> out;
    for (const auto& k : transform_keys())
        out.emplace(k, p && config::method_enabled(*p, k));
    return out;
}

std::map<std::string, CodecChoice> Model::codecs_of(const config::Profile* p) const {
    std::map<std::string, CodecChoice> out;
    for (const auto& e : Registry::instance().methods()) {
        if (!is_codec(e))
            continue;
        const std::string key(e.info.key);
        CodecChoice c;
        if (p) {
            c.enabled = config::method_enabled(*p, key);
            c.params = config::effective_params(*p, key);
        } else {
            c.params = default_params(e.info);
        }
        out.emplace(key, std::move(c));
    }
    return out;
}

void Model::select_profile(std::string name) {
    profile_name_ = std::move(name);
    reset_codecs();
    reset_transforms();
    reset_tuning();
}

namespace {
Tuning tuning_of(const config::Profile* p) {
    if (!p)
        return {};
    return {p->optimization,
            p->resources,
            p->solid,
            p->deduplication,
            p->dictionaries,
            p->format_rules,
            p->format_rules_from,
            p->verification.redundant_index};
}
} // namespace

void Model::reset_tuning() {
    tuning = tuning_of(selected_profile());
}

bool Model::tuning_modified() const {
    return tuning != tuning_of(selected_profile());
}

const char* resource_preset_name(ResourcePreset p) noexcept {
    switch (p) {
    case ResourcePreset::automatic:
        return "Automatic";
    case ResourcePreset::low_memory:
        return "Low memory";
    case ResourcePreset::workstation:
        return "Workstation";
    case ResourcePreset::server:
        return "Server";
    }
    return "?";
}

void Model::apply_preset(ResourcePreset p) {
    auto& r = tuning.resources;
    auto& o = tuning.optimization;
    switch (p) {
    case ResourcePreset::automatic:
        r = {};
        o.max_concurrent_candidates = 1;
        threads = 0;
        break;
    case ResourcePreset::low_memory: // small blocks, few tasks, bounded decoders
        r.max_memory_mib = 512;
        r.max_task_memory_mib = 0;
        r.max_decode_memory_mib = 256;
        r.max_dictionary_mib = 16;
        r.max_expanded_mib = 256;
        tuning.solid.block_mib = std::min<std::uint32_t>(tuning.solid.block_mib, 16);
        o.max_concurrent_candidates = 1;
        threads = 2;
        break;
    case ResourcePreset::workstation:
        r.max_memory_mib = 8192;
        r.max_task_memory_mib = 0;
        r.max_decode_memory_mib = 1024;
        r.max_dictionary_mib = 0;
        o.max_concurrent_candidates = 2;
        threads = 0;
        break;
    case ResourcePreset::server:
        r.max_memory_mib = 32768;
        r.max_task_memory_mib = 0;
        r.max_decode_memory_mib = 0;
        r.max_dictionary_mib = 0;
        o.max_concurrent_candidates = 4;
        threads = 0;
        break;
    }
}

std::vector<config::Issue> Model::tuning_issues() const {
    std::vector<config::Issue> issues, out;
    if (!effective_profile(&issues))
        return out;
    for (auto& i : issues)
        if (i.path.starts_with("resources") || i.path.starts_with("optimization") ||
            i.path.starts_with("solid") || i.path.starts_with("format_rules"))
            out.push_back(std::move(i));
    return out;
}

const config::Profile* Model::find_profile(const std::string& name) const {
    auto it = std::find_if(profiles_.begin(), profiles_.end(), [&](const auto& p) { return p.name == name; });
    return it == profiles_.end() ? nullptr : &*it;
}

void Model::reset_working() {
    codec.clear();
    reset_codecs();
    reset_transforms();
    reset_tuning();
}

Status Model::save_profile_as(const std::string& name, const std::string& description, bool overwrite) {
    if (name.empty())
        return make_error(ErrorCode::invalid_argument, "enter a profile name");
    if (config::find_builtin(name))
        return make_error(ErrorCode::invalid_argument, "'" + name + "' is a built-in profile name");
    PACKER_TRY_ASSIGN(config::Profile p, effective_profile());
    p.name = name;
    p.description = description;
    p.builtin = false;
    p.resources.max_threads = threads;
    std::filesystem::path file = config::profile_path(config_dir_, name);
    if (auto existing = config::find_user_profile_file(config_dir_, name)) {
        if (!overwrite)
            return make_error(ErrorCode::already_exists, "a profile named '" + name + "' exists");
        file = *existing;
    }
    PACKER_TRY_STATUS(config::save_profile_file(file, p, overwrite));
    reload_profiles();
    select_profile(name);
    message(Level::info, "Saved profile '" + name + "'");
    return {};
}

Status Model::duplicate_profile(const std::string& source, const std::string& name) {
    const config::Profile* src = find_profile(source);
    if (!src)
        return make_error(ErrorCode::not_found, "profile '" + source + "' not found");
    if (name.empty())
        return make_error(ErrorCode::invalid_argument, "enter a profile name");
    if (config::find_builtin(name) || find_profile(name))
        return make_error(ErrorCode::already_exists, "a profile named '" + name + "' exists");
    config::Profile p = *src;
    p.name = name;
    p.builtin = false;
    if (!src->description.empty())
        p.description = "Copy of " + source + ": " + src->description;
    PACKER_TRY_STATUS(config::save_profile_file(config::profile_path(config_dir_, name), p, false));
    reload_profiles();
    message(Level::info, "Duplicated '" + source + "' as '" + name + "'");
    return {};
}

Status Model::rename_profile(const std::string& from, const std::string& to) {
    PACKER_TRY_STATUS(config::rename_user_profile(config_dir_, from, to));
    const bool was_selected = profile_name_ == from;
    reload_profiles();
    if (was_selected)
        profile_name_ = to; // keep the working settings
    message(Level::info, "Renamed '" + from + "' to '" + to + "'");
    return {};
}

Status Model::delete_profile(const std::string& name) {
    if (config::find_builtin(name))
        return make_error(ErrorCode::invalid_argument, "built-in profiles cannot be deleted");
    PACKER_TRY_STATUS(config::delete_user_profile(config_dir_, name));
    reload_profiles();
    if (profile_name_ == name)
        select_profile("Balanced");
    message(Level::info, "Deleted profile '" + name + "'");
    return {};
}

Status Model::import_profile(const std::filesystem::path& file) {
    PACKER_TRY_ASSIGN(config::ProfileParse parsed, config::load_profile_file(file));
    if (config::find_builtin(parsed.profile.name))
        return make_error(ErrorCode::invalid_argument,
                          "'" + parsed.profile.name + "' is the name of a built-in profile; rename it first");
    if (find_profile(parsed.profile.name))
        return make_error(ErrorCode::already_exists, "a profile named '" + parsed.profile.name + "' exists");
    for (const auto& i : parsed.issues)
        message(Level::warning, "import: " + i.path + ": " + i.message);
    PACKER_TRY_STATUS(config::save_profile_file(config::profile_path(config_dir_, parsed.profile.name),
                                                parsed.profile, false));
    reload_profiles();
    message(Level::info, "Imported profile '" + parsed.profile.name + "'");
    return {};
}

Status Model::export_profile(const std::string& name, const std::filesystem::path& file) const {
    const config::Profile* p = find_profile(name);
    if (!p)
        return make_error(ErrorCode::not_found, "profile '" + name + "' not found");
    return config::save_profile_file(file, *p, true);
}

void Model::reset_codecs() {
    codecs = codecs_of(selected_profile());
}

bool Model::codecs_modified() const {
    return codecs != codecs_of(selected_profile());
}

void Model::set_codecs_enabled(const std::vector<std::string>& keys, bool on) {
    const auto& reg = Registry::instance();
    for (const auto& k : keys) {
        const auto* e = reg.find(k);
        auto it = codecs.find(k);
        // A codec this build cannot run is never enabled.
        if (e && it != codecs.end() && (!on || e->availability == Availability::available))
            it->second.enabled = on;
    }
}

void Model::reset_transforms() {
    transforms = transforms_of(selected_profile());
}

bool Model::transforms_modified() const {
    return transforms != transforms_of(selected_profile());
}

void Model::set_transforms_enabled(const std::vector<std::string>& keys, bool on) {
    for (const auto& k : keys)
        if (auto it = transforms.find(k); it != transforms.end() && (!on || transform_blocker(k).empty()))
            it->second = on;
}

std::string Model::transform_blocker(const std::string& key) const {
    const auto* e = Registry::instance().find(key);
    if (!e || !is_transformation(*e))
        return "not a transformation in this build";
    if (e->availability != Availability::available)
        return "unavailable: " + std::string(e->unavailable_reason);
    const config::Profile* p = selected_profile();
    if (p && p->preservation && !e->info.stable_public_format)
        return "not a stable public format; the preservation profile '" + p->name + "' allows only those";
    if (p && e->info.tier == Tier::experimental && !p->experimental)
        return "experimental; enable it in a profile marked experimental";
    return {};
}

std::string Model::transform_inactive(const std::string& key) const {
    const auto* e = Registry::instance().find(key);
    if (!e || e->info.kind != MethodKind::filter)
        return {};
    if (!codec.empty())
        return "the Create panel forces the single codec '" + codec + "', which runs without filters";
    if (key == "rle") {
        for (const char* c : {"bzip2", "bsc", "ppmd"})
            if (auto it = codecs.find(c); it != codecs.end() && it->second.enabled)
                return {};
        return "RLE is tried only before bzip2, bsc, or ppmd, and none of them is enabled";
    }
    return {};
}

Result<config::Profile> Model::effective_profile(std::vector<config::Issue>* issues) const {
    const config::Profile* sel = selected_profile();
    if (!sel)
        return make_error(ErrorCode::not_found, "profile '" + profile_name_ + "' not found");
    config::Profile p = *sel;
    const auto& reg = Registry::instance();
    for (const auto& [key, c] : codecs) {
        const auto* e = reg.find(key);
        if (!e)
            continue;
        auto& ms = p.codecs[key];
        ms.enabled = c.enabled;
        for (std::size_t i = 0; i < e->info.params.size() && i < c.params.size(); ++i)
            ms.params[std::string(e->info.params[i].key)] = c.params[i];
    }
    for (const auto& [key, on] : transforms) {
        const auto* e = reg.find(key);
        if (!e || e->availability != Availability::available)
            continue;
        if (e->info.kind == MethodKind::filter)
            p.codecs[key].enabled = on;
        else
            p.transforms[key] = on;
    }
    p.optimization = tuning.optimization;
    p.resources = tuning.resources;
    p.solid = tuning.solid;
    p.deduplication = tuning.deduplication;
    p.dictionaries = tuning.dictionaries;
    p.format_rules = tuning.format_rules;
    p.format_rules_from = tuning.format_rules_from;
    p.verification.redundant_index = tuning.redundant_index;
    if (!codec.empty())
        PACKER_TRY_STATUS(config::select_single_codec(p, codec));
    if (threads)
        p.resources.max_threads = threads;
    p.verification.post_write_archive_verification = post_write_verify;
    if (issues)
        *issues = config::validate_profile(p);
    return p;
}

unsigned Model::job_threads() const {
    config::Profile::Resources r;
    r.max_threads = threads;
    config::apply_resource_ceilings(r, settings_.resources, std::thread::hardware_concurrency());
    return r.max_threads;
}

Status Model::inherit_rules(config::Profile& p) const {
    return config::inherit_format_rules(p, [this](std::string_view name) -> std::optional<config::Profile> {
        if (const config::Profile* q = find_profile(std::string(name)))
            return *q;
        return std::nullopt;
    });
}

Result<config::Profile> Model::job_profile(std::vector<config::Issue>* issues) const {
    PACKER_TRY_ASSIGN(config::Profile p, effective_profile(issues));
    PACKER_TRY_STATUS(inherit_rules(p));
    config::apply_resource_ceilings(p.resources, settings_.resources, std::thread::hardware_concurrency());
    return p;
}

CreateReadiness Model::create_readiness() const {
    CreateReadiness r;
    if (inputs_.empty())
        r.problems.push_back("Add at least one file or folder to archive.");
    if (output.empty())
        r.problems.push_back("Choose where to save the archive.");
    std::vector<config::Issue> issues;
    auto p = job_profile(&issues);
    if (!p)
        r.problems.push_back(p.error().message);
    for (const auto& i : issues)
        if (i.severity == config::Severity::error)
            r.problems.push_back(i.path + ": " + i.message);
    if (encrypt) {
        if (deterministic)
            r.problems.push_back(
                "Deterministic output cannot be encrypted: an encrypted archive's key and salt are random.");
        if (password.view().empty())
            r.problems.push_back("Type the password to encrypt the archive with.");
        else if (password.view() != password_again.view())
            r.problems.push_back("The two passwords differ.");
    }
    if (!output.empty()) {
        std::error_code ec;
        r.output_exists = std::filesystem::exists(output, ec);
        if (std::filesystem::is_directory(output, ec)) {
            r.problems.push_back("The output path is a folder; choose a file name.");
        } else if (r.output_exists && !is_archive_file(output)) {
            // Replacing an existing archive is allowed (it is left out of the
            // inputs); replacing a file that is being archived is not.
            const auto out = std::filesystem::absolute(output, ec).lexically_normal();
            for (const auto& in : inputs_)
                if (in.path == out || (in.directory && is_within(out, in.path))) {
                    r.problems.push_back(
                        "The output would replace a file that is being archived; choose another name.");
                    break;
                }
        }
    }
    if (!output.empty()) {
        std::error_code ec;
        const auto out = std::filesystem::absolute(output, ec).lexically_normal();
        for (const auto& j : jobs_)
            if (!j->writes.empty() && j->writes == out) {
                r.problems.push_back("A queued or running job already writes this archive.");
                break;
            }
    }
    return r;
}

bool Model::start_create(bool overwrite_confirmed) {
    const auto ready = create_readiness();
    if (!ready.ready()) {
        for (const auto& p : ready.problems)
            message(Level::error, p);
        return false;
    }
    if (ready.output_exists && !overwrite_confirmed) {
        message(Level::error, "'" + display_of(output) + "' exists; confirm to replace it.");
        return false;
    }
    engine::CreateOptions o;
    for (const auto& i : inputs_)
        o.inputs.push_back(i.path);
    o.output = output;
    o.profile = *job_profile();
    o.overwrite = ready.output_exists && overwrite_confirmed;
    o.deterministic = deterministic;
    o.recovery_percent = recovery_percent;
    std::shared_ptr<const archive::SecretBytes> pw;
    if (encrypt) {
        auto copy = archive::SecretBytes::copy(password.view());
        if (!copy) {
            message(Level::error, copy.error().message);
            return false;
        }
        pw = std::make_shared<const archive::SecretBytes>(std::move(*copy));
        o.encryption = archive::EncryptOptions{pw->view()};
        password.clear();
        password_again.clear();
    }
    std::error_code ec;
    auto writes = std::filesystem::absolute(output, ec).lexically_normal();
    std::string profile = o.profile.name + (codec.empty() ? "" : " (codec " + codec + ")");
    const std::string title = "Create " + display_of(output);
    auto make_create_work = [](engine::CreateOptions opts,
                               std::shared_ptr<const archive::SecretBytes> secret_pw) -> Work {
        // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
        return [o = std::move(opts), pw = std::move(secret_pw)](engine::Progress& pr,
                                                                const std::stop_token& st) {
            auto r = engine::create_archive(o, pr, st);
            JobOutcome out;
            if (!r) {
                out.state = failed_or_cancelled(r.error());
                out.summary = "Archive not created: " + r.error().message;
                return out;
            }
            const double ratio = r->input_bytes ? 100.0 * static_cast<double>(r->archive_bytes) /
                                                      static_cast<double>(r->input_bytes)
                                                : 0.0;
            out.summary = std::format("Created {} ({} -> {}, {:.2f}%){}", display_of(r->archive),
                                      format_bytes(r->input_bytes), format_bytes(r->archive_bytes), ratio,
                                      r->post_write_verified ? ", verified" : "");
            out.report = engine::create_report_json(*r, o.profile.name);
            out.apply = [r = std::move(*r), summary = out.summary](Model& m) {
                leftover_messages(m, r.leftovers);
                for (const auto& i : r.issues)
                    m.message(Level::warning, i.path + ": " + i.message);
                m.message(Level::info, summary);
                m.last_create_ = r;
            };
            return out;
        };
    };
    SecretRetry retry_factory;
    std::filesystem::path retry_target;
    if (pw) {
        engine::CreateOptions retry_opts = o;
        retry_opts.encryption.reset(); // never retain any pointer to SecretBytes across runs
        retry_target = o.output;
        // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
        retry_factory = [retry_opts = std::move(retry_opts), title, profile, writes, make_create_work](
                            Model& m, const std::shared_ptr<const archive::SecretBytes>& fresh_pw) {
            engine::CreateOptions run_opts = retry_opts;
            run_opts.encryption = archive::EncryptOptions{fresh_pw->view()};
            m.enqueue(JobKind::create, title, profile, make_create_work(std::move(run_opts), fresh_pw), {},
                      false, writes, true, {}, retry_opts.output);
        };
    }
    const bool is_secret = static_cast<bool>(pw);
    enqueue(JobKind::create, title, std::move(profile), make_create_work(std::move(o), std::move(pw)), {},
            false, std::move(writes), is_secret, std::move(retry_factory), std::move(retry_target));
    return true;
}

// ---------------------------------------------------------- strategy planner

std::string Model::analysis_key() const {
    std::string k;
    for (const auto& i : inputs_)
        k += display_of(i.path) + "\n";
    if (auto p = effective_profile())
        k += config::profile_to_json(*p);
    for (const auto& c : compare_profiles)
        k += "\n" + c;
    return k + std::format("\n{}", sample_mib);
}

bool Model::analysis_stale() const {
    return last_analysis_ && analysis_key() != analysis_key_;
}

bool Model::start_analyze() {
    if (inputs_.empty()) {
        message(Level::error, "Add at least one file or folder to analyze.");
        return false;
    }
    std::vector<config::Issue> issues;
    auto p = job_profile(&issues);
    if (!p || config::has_errors(issues)) {
        message(Level::error,
                p ? "The working profile is invalid:\n" + config::format_issues(issues) : p.error().message);
        return false;
    }
    engine::AnalyzeOptions o;
    for (const auto& i : inputs_)
        o.inputs.push_back(i.path);
    p->name = profile_name_ + (codecs_modified() || tuning_modified() || !codec.empty() ? " (working)" : "");
    o.profiles.push_back(std::move(*p));
    for (const auto& name : compare_profiles)
        if (const config::Profile* c = find_profile(name); c && name != profile_name_) {
            config::Profile q = *c;
            config::apply_resource_ceilings(q.resources, settings_.resources,
                                            std::thread::hardware_concurrency());
            if (auto st = inherit_rules(q); !st) {
                message(Level::error, "Profile '" + name + "': " + st.error().message);
                return false;
            }
            o.profiles.push_back(std::move(q));
        }
    o.sample_budget = std::uint64_t{sample_mib} << 20;
    o.threads = job_threads();
    analysis_key_ = analysis_key();
    std::string title = std::format("Analyze {} input(s)", inputs_.size());
    std::string profiles;
    for (const auto& p2 : o.profiles)
        profiles += (profiles.empty() ? "" : ", ") + p2.name;
    enqueue(JobKind::analyze, std::move(title), std::move(profiles),
            [o = std::move(o)](engine::Progress& pr, const std::stop_token& st) {
                auto r = engine::analyze_inputs(o, pr, st);
                JobOutcome out;
                if (!r) {
                    out.state = failed_or_cancelled(r.error());
                    out.summary = "Analysis failed: " + r.error().message;
                    return out;
                }
                out.summary = std::format("Analysis finished: {} files, {} in {:.2f} s", r->files,
                                          format_bytes(r->bytes), r->seconds);
                out.report = engine::analysis_report_json(*r, false);
                out.apply = [r = std::move(*r), summary = out.summary](Model& m) {
                    for (const auto& i : r.issues)
                        m.message(Level::warning, i);
                    m.message(Level::info, summary);
                    m.last_analysis_ = r;
                };
                return out;
            });
    return true;
}

void Model::override_format(const std::string& format, const std::string& action) {
    const std::string pattern = "type:" + format;
    auto& rules = tuning.format_rules;
    rules.erase(
        std::remove_if(rules.begin(), rules.end(), [&](const auto& r) { return r.pattern == pattern; }),
        rules.end());
    if (action != "auto")
        rules.insert(rules.begin(), config::FormatRule{pattern, action, config::kMaxRulePriority});
}

std::vector<std::string> Model::explain_rules(std::string_view path, bool directory,
                                              const analysis::Classification* c) const {
    auto p = job_profile();
    if (!p)
        return {p.error().message};
    const engine::PolicySubject s{path, c, directory};
    return engine::explain_policy(*p, s, engine::resolve_policy(*p, s));
}

std::string Model::format_override(const std::string& format) const {
    for (const auto& r : tuning.format_rules)
        if (r.pattern == "type:" + format)
            return r.action;
    return "auto";
}

double bench_value(const engine::BenchResult& x, BenchColumn c) {
    switch (c) {
    case BenchColumn::archive:
        return x.archive_bytes.mean;
    case BenchColumn::ratio:
        return x.ratio;
    case BenchColumn::overhead:
        return static_cast<double>(x.overhead_bytes);
    case BenchColumn::compress:
        return x.compress_seconds.mean;
    case BenchColumn::compress_speed:
        return x.compress_mib_s;
    case BenchColumn::extract:
        return x.extract_seconds.mean;
    case BenchColumn::extract_speed:
        return x.extract_mib_s;
    case BenchColumn::memory:
        return std::max(x.compress_memory.max, x.extract_memory.max);
    case BenchColumn::cpu:
        return x.cpu_percent.mean;
    case BenchColumn::candidate:
    case BenchColumn::kind:
        break;
    }
    return 0;
}

std::vector<std::size_t> bench_rows(const engine::BenchReport& r, std::string_view filter, unsigned kinds,
                                    BenchColumn column, bool ascending) {
    auto lower = [](std::string_view s) {
        std::string o(s);
        std::transform(o.begin(), o.end(), o.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        return o;
    };
    const std::string f = lower(filter);
    std::vector<std::size_t> rows;
    for (std::size_t i = 0; i < r.results.size(); ++i) {
        const auto& x = r.results[i];
        if (!(kinds & (1u << static_cast<unsigned>(x.kind))))
            continue;
        if (!f.empty() && lower(x.label).find(f) == std::string::npos)
            continue;
        rows.push_back(i);
    }
    std::stable_sort(rows.begin(), rows.end(), [&](std::size_t a, std::size_t b) {
        const auto& x = r.results[a];
        const auto& y = r.results[b];
        if (x.error.empty() != y.error.empty())
            return x.error.empty();
        int cmp = 0;
        if (column == BenchColumn::candidate)
            cmp = x.label.compare(y.label);
        else if (column == BenchColumn::kind)
            cmp = static_cast<int>(x.kind) - static_cast<int>(y.kind);
        else {
            const double u = bench_value(x, column), v = bench_value(y, column);
            cmp = u < v ? -1 : u > v ? 1 : 0;
        }
        return ascending ? cmp < 0 : cmp > 0;
    });
    return rows;
}

Result<std::vector<engine::BenchCandidate>> Model::bench_candidates(std::vector<std::string>* notes) const {
    std::vector<config::Issue> issues;
    auto base = job_profile(&issues);
    if (!base)
        return std::unexpected(base.error());
    if (config::has_errors(issues))
        return make_error(ErrorCode::invalid_argument,
                          "The working profile is invalid:\n" + config::format_issues(issues));
    base->name =
        profile_name_ + (codecs_modified() || tuning_modified() || !codec.empty() ? " (working)" : "");
    std::vector<engine::BenchCandidate> v;
    for (const auto& spec : bench.codecs) {
        PACKER_TRY_ASSIGN(engine::BenchCandidate c, engine::codec_candidate(*base, spec));
        v.push_back(std::move(c));
    }
    for (const auto& name : bench.profiles) {
        const config::Profile* p = find_profile(name);
        if (!p)
            return make_error(ErrorCode::not_found, "There is no profile named '" + name + "'.");
        config::Profile q = *p;
        PACKER_TRY_STATUS(inherit_rules(q));
        config::apply_resource_ceilings(q.resources, settings_.resources,
                                        std::thread::hardware_concurrency());
        v.push_back(engine::profile_candidate(q));
    }
    if (!bench.ablate.empty()) {
        std::vector<std::string> skipped;
        PACKER_TRY_ASSIGN(auto ab, engine::ablation_candidates(*base, bench.ablate, skipped));
        for (auto& c : ab)
            v.push_back(std::move(c));
        if (notes)
            notes->insert(notes->end(), skipped.begin(), skipped.end());
    }
    for (std::size_t i = 0; i < v.size(); ++i)
        for (std::size_t k = 0; k < i; ++k)
            if (v[i].label == v[k].label)
                return make_error(ErrorCode::invalid_argument,
                                  "The candidate '" + v[i].label + "' is listed twice.");
    return v;
}

bool Model::start_bench() {
    std::vector<std::string> notes;
    auto cands = bench_candidates(&notes);
    if (!cands) {
        message(Level::error, cands.error().message);
        return false;
    }
    engine::BenchOptions o;
    o.inputs = bench.inputs;
    if (o.inputs.empty())
        for (const auto& i : inputs_)
            o.inputs.push_back(i.path);
    if (o.inputs.empty()) {
        message(Level::error, "Add at least one file or folder to benchmark.");
        return false;
    }
    if (cands->empty()) {
        message(Level::error, "Choose at least one codec, profile, or feature to compare.");
        return false;
    }
    o.candidates = std::move(*cands);
    o.repetitions = bench.repetitions;
    o.deterministic = bench.deterministic;
    o.threads = job_threads();
    if (!settings_.temp_dir.empty()) {
        o.work_dir =
            std::filesystem::path(std::u8string(settings_.temp_dir.begin(), settings_.temp_dir.end()));
        std::error_code ec;
        if (!std::filesystem::is_directory(o.work_dir, ec)) {
            message(Level::error,
                    std::format("The temporary-storage folder {} does not exist; choose another in Settings.",
                                display_of(o.work_dir)));
            return false;
        }
    }
    std::string title =
        std::format("Benchmark {} candidate(s), {} run(s) each", o.candidates.size(), o.repetitions);
    enqueue(JobKind::bench, std::move(title), profile_name_,
            [o = std::move(o), notes = std::move(notes)](engine::Progress& pr, const std::stop_token& st) {
                auto r = engine::run_benchmark(o, pr, st);
                JobOutcome out;
                if (!r) {
                    out.state = failed_or_cancelled(r.error());
                    out.summary = "Benchmark failed: " + r.error().message;
                    return out;
                }
                r->notes.insert(r->notes.begin(), notes.begin(), notes.end());
                std::size_t verified = 0, not_run = 0, failed = 0;
                for (const auto& x : r->results) {
                    if (!x.error.empty())
                        ++not_run;
                    else if (x.round_trip_ok)
                        ++verified;
                    else
                        ++failed;
                }
                out.state = failed ? JobState::failed : JobState::done;
                out.summary =
                    std::format("Benchmark finished: {} candidates, {} verified, {} round trips failed, "
                                "{} not run, in {:.1f} s",
                                r->results.size(), verified, failed, not_run, r->seconds);
                out.report = engine::bench_report_json(*r, true);
                out.apply = [r = std::move(*r), summary = out.summary, failed](Model& m) {
                    for (const auto& n : r.notes)
                        m.message(Level::info, "Benchmark: " + n);
                    for (const auto& x : r.results) {
                        if (!x.error.empty())
                            m.message(Level::warning, x.label + " was not run: " + x.error);
                        else if (!x.round_trip_ok)
                            m.message(Level::error, x.label + ": round trip failed: " + x.round_trip_note);
                    }
                    m.message(failed ? Level::error : Level::info, summary);
                    m.last_bench_ = r;
                };
                return out;
            });
    return true;
}

Status Model::export_bench(const std::filesystem::path& file) const {
    if (!last_bench_)
        return make_error(ErrorCode::not_found, "There are no benchmark results to export.");
    std::string ext = file.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    const bool names = settings_.reports.include_file_names;
    std::string text;
    if (ext == ".csv") {
        engine::BenchReport r = *last_bench_;
        if (!names)
            for (auto& x : r.results) {
                x.error = engine::message_without_names(x.error);
                x.round_trip_note = engine::message_without_names(x.round_trip_note);
            }
        text = engine::bench_report_csv(r);
    } else {
        text = engine::bench_report_json(*last_bench_, true);
        if (!names)
            text = engine::report_without_names(text).value();
    }
    return fs::write_file_atomic(file, as_bytes(text), true);
}

bool Model::start_selftest() {
    enqueue(JobKind::selftest, "Self-test", {}, [](engine::Progress& pr, const std::stop_token& st) {
        auto r = engine::run_selftest(pr, st);
        JobOutcome out;
        out.state = st.stop_requested() ? JobState::cancelled : r.ok() ? JobState::done : JobState::failed;
        out.summary =
            std::format("Self-test: {} passed, {} failed, {} skipped", r.passed, r.failed, r.skipped);
        out.report = engine::selftest_report_json(r);
        out.apply = [r = std::move(r), summary = out.summary](Model& m) {
            m.message(r.ok() ? Level::info : Level::error, summary);
            m.last_selftest_ = r;
        };
        return out;
    });
    return true;
}

// ---------------------------------------------------------------- archives

struct Model::OpenedArchive {
    archive::Index index;
    std::optional<engine::ContentMap> map; // refers to `index`
};

PasswordField::PasswordField() : buf_(archive::SecretBytes::allocate(archive::kMaxPassword + 1).value()) {
    clear();
}

std::string_view PasswordField::view() const noexcept {
    const std::string_view all(reinterpret_cast<const char*>(buf_.data()), buf_.size());
    return all.substr(0, all.find('\0'));
}

void PasswordField::clear() noexcept {
    std::fill_n(buf_.data(), buf_.size(), std::uint8_t{0});
}

namespace {

archive::PasswordSource password_source(const std::shared_ptr<const archive::SecretBytes>& p) {
    if (!p)
        return {};
    return [p] { return archive::SecretBytes::copy(p->view()); };
}

// Directories first, then by name ignoring ASCII case, then index order.
bool explorer_order(const EntryRow& a, std::size_t ia, const EntryRow& b, std::size_t ib) {
    const bool da = a.type == archive::EntryType::directory, db = b.type == archive::EntryType::directory;
    if (da != db)
        return da;
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    const auto c =
        std::lexicographical_compare_three_way(a.name.begin(), a.name.end(), b.name.begin(), b.name.end(),
                                               [&](char x, char y) { return lower(x) <=> lower(y); });
    return c != 0 ? c < 0 : ia < ib;
}

} // namespace

const std::vector<std::size_t>& Model::children(std::uint64_t parent) const {
    static const std::vector<std::size_t> none;
    return parent < children_.size() ? children_[static_cast<std::size_t>(parent)] : none;
}

std::optional<engine::EntryDetails> Model::entry_details(std::size_t entry) const {
    if (!opened_ || entry >= entries_.size())
        return std::nullopt;
    const auto& map = opened_->map;
    if (!map)
        return std::nullopt;
    return map->details(entry);
}

std::uint64_t Model::unattributed_bytes() const {
    if (!opened_)
        return 0;
    const auto& map = opened_->map;
    return map ? map->unattributed() : 0;
}

void Model::mark_problems(const engine::VerifyReport& r) {
    for (auto& e : entries_) {
        e.problem.clear();
        e.problems = 0;
    }
    problem_entries_ = 0;
    if (r.problems.empty())
        return;
    std::unordered_map<std::string_view, std::size_t> at;
    at.reserve(entries_.size());
    for (std::size_t i = 0; i < entries_.size(); ++i)
        at.emplace(entries_[i].path, i);
    for (const auto& p : r.problems) {
        // An entry's path, or its path and ":stream" for an alternate stream;
        // block and method lines name no entry.
        auto it = at.find(p.path);
        if (it == at.end())
            if (const auto colon = p.path.rfind(':'); colon != std::string::npos)
                it = at.find(std::string_view(p.path).substr(0, colon));
        if (it == at.end())
            continue;
        auto& e = entries_[it->second];
        if (!e.problem.empty())
            e.problem += "; ";
        e.problem += p.path == e.path ? p.message : p.path.substr(e.path.size()) + ": " + p.message;
    }
    // Parents come before their entries, so one backward pass totals them.
    for (std::size_t i = entries_.size(); i-- > 0;) {
        auto& e = entries_[i];
        if (!e.problem.empty()) {
            ++e.problems;
            ++problem_entries_;
        }
        if (e.parent != 0)
            entries_[static_cast<std::size_t>(e.parent - 1)].problems += e.problems;
    }
}

void Model::submit_archive_password() {
    auto pw = archive::SecretBytes::copy(archive_password_input.view());
    archive_password_input.clear();
    const auto path = std::exchange(password_wanted_, {});
    auto action = std::exchange(pending_password_action_, {});
    if (!pw) {
        message(Level::error, pw.error().message);
        return;
    }
    auto secret = std::make_shared<const archive::SecretBytes>(std::move(*pw));
    if (action) {
        action(*this, secret);
        return;
    }
    open_archive(path, secret);
}

void Model::cancel_archive_password() {
    archive_password_input.clear();
    password_wanted_.clear();
    pending_password_action_ = {};
}

void Model::open_archive(const std::filesystem::path& path,
                         const std::shared_ptr<const archive::SecretBytes>& secret) {
    const auto limits = extract_options.limits;
    enqueue(
        JobKind::open_archive, "Open " + display_of(path), {},
        // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
        [path, limits, secret](engine::Progress&, const std::stop_token&) {
            JobOutcome out;
            auto r = archive::ArchiveReader::open(path, limits, password_source(secret));
            if (!r) {
                out.state = JobState::failed;
                out.summary = "Cannot open '" + display_of(path) + "': " + r.error().message;
                if (r.error().code == ErrorCode::authentication_failed)
                    // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
                    out.apply = [path, summary = out.summary](Model& m) {
                        m.message(Level::error, summary);
                        m.password_wanted_ = path;
                    };
                return out;
            }
            auto summary = engine::summarize(*r, true);
            auto opened = std::make_shared<OpenedArchive>();
            opened->index = r->index();
            opened->map.emplace(opened->index);
            const auto& x = opened->index;
            const auto& map = *opened->map;
            std::vector<EntryRow> rows(x.entries.size());
            for (std::size_t i = 0; i < x.entries.size(); ++i) {
                const auto& e = x.entries[i];
                auto& row = rows[i];
                row.name = unicode::to_display_utf8(e.name);
                row.parent = e.parent; // an earlier directory (the reader checks)
                row.path = e.parent == 0 ? row.name
                                         : rows[static_cast<std::size_t>(e.parent - 1)].path + '/' + row.name;
                row.type = e.type;
                row.size = e.type == archive::EntryType::file ? e.size : 0;
                row.stored = map.attributed(i);
                row.codecs = map.codecs(i);
                row.mtime_ns = e.meta.mtime_ns;
            }
            std::vector<std::vector<std::size_t>> children(rows.size() + 1);
            for (std::size_t i = rows.size(); i-- > 0;) {
                const auto p = static_cast<std::size_t>(rows[i].parent);
                children[p].push_back(i);
                if (p == 0)
                    continue;
                auto& d = rows[p - 1];
                d.size += rows[i].size;
                d.stored += rows[i].stored;
                d.below += 1 + rows[i].below;
            }
            for (auto& c : children)
                std::sort(c.begin(), c.end(), [&](std::size_t a, std::size_t b) {
                    return explorer_order(rows[a], a, rows[b], b);
                });
            // NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
            out.apply = [path, secret, summary = std::move(summary), rows = std::move(rows),
                         children = std::move(children), opened = std::move(opened)](Model& m) mutable {
                m.archive_path_ = path;
                m.archive_password_ = secret;
                m.summary_ = std::move(summary);
                m.entries_ = std::move(rows);
                m.children_ = std::move(children);
                m.opened_ = std::move(opened);
                m.problem_entries_ = 0;
                ++m.archive_generation_;
                m.selected.assign(m.entries_.size(), false);
                m.last_extract_.reset();
                m.extract_notes_.clear();
                m.last_verify_.reset();
                if (m.extract_options.destination.empty())
                    m.extract_options.destination = path.parent_path() / path.stem();
                m.message(
                    m.summary_->decodable ? Level::info : Level::warning,
                    "Opened '" + display_of(path) + "'" +
                        (m.summary_->decodable ? "" : ": this build cannot decode every method it uses"));
                if (!m.summary_->index_warning.empty())
                    m.message(Level::warning, m.summary_->index_warning);
            };
            return out;
        },
        {}, true);
}

bool Model::start_extract(bool selection_only) {
    if (archive_path_.empty() || !summary_) {
        message(Level::error, "Open an archive first.");
        return false;
    }
    if (extract_options.destination.empty()) {
        message(Level::error, "Choose a destination folder.");
        return false;
    }
    engine::ExtractOptions o = extract_options;
    o.archive = archive_path_;
    o.password = password_source(archive_password_);
    o.threads = job_threads();
    if (settings_.resources.max_memory_mib)
        o.decode_ahead_bytes =
            std::min(o.decode_ahead_bytes, std::uint64_t{settings_.resources.max_memory_mib} << 20);
    o.select.clear();
    o.select_entries.clear();
    if (selection_only) {
        for (std::size_t i = 0; i < entries_.size() && i < selected.size(); ++i)
            if (selected[i])
                o.select_entries.push_back(i);
        if (o.select_entries.empty()) {
            message(Level::error, "Select entries to extract, or extract everything.");
            return false;
        }
    }
    auto make = [](engine::ExtractOptions opts) {
        return [o = std::move(opts)](engine::Progress& pr, const std::stop_token& st) {
            auto r = engine::extract_archive(o, pr, st);
            JobOutcome out;
            if (!r) {
                out.state = failed_or_cancelled(r.error());
                out.summary = "Extraction stopped: " + r.error().message;
                return out;
            }
            out.state = st.stop_requested() ? JobState::cancelled
                        : r->ok()           ? JobState::done
                                            : JobState::failed;
            out.summary =
                std::format("{}: {} files{}, {} restored bytes, {} skipped, {} failed",
                            r->dry_run ? "Dry run finished" : "Extraction finished", r->files,
                            r->resumed ? std::format(" ({} kept from an earlier run)", r->resumed) : "",
                            format_bytes(r->bytes_written), r->skipped, r->failures.size());
            out.report = engine::extract_report_json(*r, o.archive);
            out.apply = [r = std::move(*r), summary = out.summary](Model& m) {
                leftover_messages(m, r.leftovers);
                m.message(r.ok() ? Level::info : Level::error, summary);
                m.extract_notes_.clear();
                for (const auto& n : engine::item_notes(r)) {
                    std::string joined;
                    for (const auto& s : n)
                        joined += (joined.empty() ? "" : "; ") + s;
                    m.extract_notes_.push_back(std::move(joined));
                }
                m.last_extract_ = r;
                ++m.extract_generation_;
            };
            return out;
        };
    };
    std::string title = std::format("{} {} to {}", o.dry_run ? "Check extraction of" : "Extract",
                                    display_of(o.archive), display_of(o.destination));
    if (selection_only)
        title += std::format(" ({} entries)", o.select_entries.size());
    engine::ExtractOptions again = o;
    again.existing = engine::ExistingPolicy::resume;
    Work resume = o.dry_run ? Work{} : Work(make(std::move(again)));
    enqueue(JobKind::extract, std::move(title), {}, make(std::move(o)), std::move(resume));
    return true;
}

bool Model::start_verify(bool structure_only) {
    if (archive_path_.empty()) {
        message(Level::error, "Open an archive first.");
        return false;
    }
    engine::VerifyOptions o;
    o.structure_only = structure_only;
    o.limits = extract_options.limits;
    o.password = password_source(archive_password_);
    o.threads = job_threads();
    if (settings_.resources.max_memory_mib)
        o.decode_ahead_bytes =
            std::min(o.decode_ahead_bytes, std::uint64_t{settings_.resources.max_memory_mib} << 20);
    enqueue(JobKind::verify, (structure_only ? "Check structure of " : "Verify ") + display_of(archive_path_),
            {}, [path = archive_path_, o](engine::Progress& pr, const std::stop_token& st) {
                auto r = engine::verify_archive(path, o, pr, st);
                JobOutcome out;
                if (!r) {
                    out.state = failed_or_cancelled(r.error());
                    out.summary = "Verification stopped: " + r.error().message;
                    return out;
                }
                out.state = r->ok() ? JobState::done : JobState::failed;
                out.summary =
                    std::format("{} verification of {} {}: {} entries, {} blocks",
                                o.structure_only ? "Structure" : "Full", display_of(path),
                                r->ok() ? "passed" : "FAILED", r->entries_checked, r->blocks_checked);
                out.report = engine::verify_report_json(*r, o.structure_only);
                out.apply = [r = std::move(*r), summary = out.summary, path](Model& m) {
                    if (!r.index_warning.empty())
                        m.message(Level::warning, r.index_warning);
                    if (!r.recovery_warning.empty())
                        m.message(Level::warning, r.recovery_warning);
                    m.message(r.ok() ? Level::info : Level::error, summary);
                    if (m.archive_path_ != path)
                        return; // another archive was opened meanwhile
                    m.mark_problems(r);
                    m.last_verify_ = r;
                };
                return out;
            });
    return true;
}

bool Model::start_repair(const std::filesystem::path& archive) {
    engine::RepairOptions o;
    o.archive = archive;
    o.threads = job_threads();
    return enqueue(JobKind::repair, "Repair " + display_of(archive), {},
                   [o](engine::Progress& pr, const std::stop_token& st) {
                       const auto r = engine::repair_archive(o, pr, st);
                       JobOutcome out;
                       if (!r) {
                           out.state = failed_or_cancelled(r.error());
                           out.summary = "Archive not repaired: " + r.error().message;
                           return out;
                       }
                       if (!r->unrepairable.empty()) {
                           out.state = JobState::failed;
                           out.summary = std::format("{} cannot be repaired: {}", display_of(o.archive),
                                                     r->unrepairable);
                       } else if (r->written) {
                           out.summary = std::format("Repaired {}: the whole archive is {}",
                                                     display_of(o.archive), display_of(r->output));
                       } else {
                           out.summary = display_of(o.archive) + " is not damaged; nothing was written";
                       }
                       out.report = engine::repair_report_json(*r, false);
                       const Level level = out.state == JobState::failed ? Level::error : Level::info;
                       out.apply = [level, summary = out.summary](Model& m) { m.message(level, summary); };
                       return out;
                   }) != 0;
}

std::string Model::update_profile_key(bool archive_profile) const {
    if (archive_profile)
        return "the archive's";
    std::vector<config::Issue> issues;
    auto prof = job_profile(&issues);
    if (!prof || config::has_errors(issues))
        return {};
    return config::profile_to_json(*prof);
}

bool Model::start_update(const std::filesystem::path& archive,
                         const std::vector<std::filesystem::path>& inputs, bool dry_run, bool check_content,
                         bool keep_deleted, bool archive_profile,
                         const std::shared_ptr<const archive::SecretBytes>& secret) {
    if (archive.empty()) {
        message(Level::error, "Choose an archive to update.");
        return false;
    }
    if (inputs.empty()) {
        message(Level::error, "Choose at least one folder or file to update from.");
        return false;
    }
    auto op = std::make_shared<engine::UpdateOptions>();
    if (archive_profile) {
        op->archive_profile =
            [ceilings = settings_.resources](const std::string& builtin) -> Result<config::Profile> {
            auto p = config::find_builtin(builtin);
            if (!p)
                return make_error(ErrorCode::internal, "no built-in profile '" + builtin + "'");
            config::apply_resource_ceilings(p->resources, ceilings, std::thread::hardware_concurrency());
            return std::move(*p);
        };
    } else {
        std::vector<config::Issue> issues;
        auto prof = job_profile(&issues);
        if (!prof) {
            message(Level::error, prof.error().message);
            return false;
        }
        if (config::has_errors(issues)) {
            message(Level::error, "The working profile is invalid:\n" + config::format_issues(issues));
            return false;
        }
        op->profile = std::move(*prof);
    }
    std::error_code ec;
    const auto norm_archive = std::filesystem::absolute(archive, ec).lexically_normal();
    if (!dry_run) {
        for (const auto& j : jobs_) {
            if (!j->writes.empty() && j->writes == norm_archive) {
                message(Level::error, "A queued or running job already writes this archive.");
                return false;
            }
        }
    }
    op->archive = archive;
    op->inputs = inputs;
    op->limits = extract_options.limits;
    op->check_content = check_content;
    op->keep_deleted = keep_deleted;
    op->dry_run = dry_run;
    op->threads = job_threads();
    std::shared_ptr<const archive::SecretBytes> pw = secret;
    if (!pw && archive == archive_path_ && archive_password_)
        pw = archive_password_;
    const bool is_secret = static_cast<bool>(pw);
    if (pw)
        op->password = password_source(pw);
    std::string key = update_profile_key(archive_profile);
    const std::string profile =
        archive_profile ? key : op->profile.name + (codec.empty() ? "" : " (codec " + codec + ")");
    const std::string title = (dry_run ? "Preview update of " : "Update ") + display_of(archive);
    std::filesystem::path writes = dry_run ? std::filesystem::path{} : norm_archive;
    SecretRetry retry_factory;
    std::filesystem::path retry_target;
    if (is_secret) {
        retry_target = archive;
        auto pending = std::make_shared<const PendingUpdate>(
            PendingUpdate{archive, inputs, dry_run, check_content, keep_deleted, archive_profile});
        retry_factory = [pending = std::move(pending)](
                            Model& m, const std::shared_ptr<const archive::SecretBytes>& fresh_pw) {
            m.start_update(pending->archive, pending->inputs, pending->dry_run, pending->check_content,
                           pending->keep_deleted, pending->archive_profile, fresh_pw);
        };
    }
    return enqueue(
               JobKind::update, title, profile,
               [op = std::move(op), key = std::move(key)](engine::Progress& pr, const std::stop_token& st) {
                   const engine::UpdateOptions& o = *op;
                   auto r = engine::update_archive(o, pr, st);
                   JobOutcome out;
                   if (!r) {
                       out.state = failed_or_cancelled(r.error());
                       out.summary = (o.dry_run ? "Update preview failed: " : "Archive not updated: ") +
                                     r.error().message;
                       if (r.error().code == ErrorCode::authentication_failed) {
                           auto pending = std::make_shared<const PendingUpdate>(
                               PendingUpdate{o.archive, o.inputs, o.dry_run, o.check_content, o.keep_deleted,
                                             static_cast<bool>(o.archive_profile)});
                           out.apply = [pending = std::move(pending), summary = out.summary](Model& m) {
                               m.message(Level::error, summary);
                               m.pending_update_ = *pending;
                               m.password_wanted_ = pending->archive;
                               m.pending_password_action_ =
                                   [](Model& mm,
                                      const std::shared_ptr<const archive::SecretBytes>& fresh_pw) {
                                       if (auto p = std::exchange(mm.pending_update_, std::nullopt))
                                           mm.start_update(p->archive, p->inputs, p->dry_run,
                                                           p->check_content, p->keep_deleted,
                                                           p->archive_profile, fresh_pw);
                                   };
                           };
                       }
                       return out;
                   }
                   if (o.dry_run) {
                       out.summary = std::format(
                           "Update preview of {}: {} added, {} changed, {} moved, {} deleted, {} unchanged",
                           display_of(o.archive), r->added, r->changed, r->moved, r->deleted, r->unchanged);
                   } else {
                       out.summary = std::format(
                           "Updated {} ({} -> {}, {} added, {} changed, {} moved, {} deleted, {} "
                           "unchanged){}",
                           display_of(o.archive), format_bytes(r->old_archive_bytes),
                           format_bytes(r->archive_bytes), r->added, r->changed, r->moved, r->deleted,
                           r->unchanged,
                           r->issues.empty() ? "" : std::format(" ({} warnings)", r->issues.size()));
                   }
                   out.report = engine::update_report_json(*r);
                   if (o.dry_run) {
                       auto prev_ptr = std::make_shared<UpdatePreview>(UpdatePreview{
                           o.archive, o.inputs, o.check_content, o.keep_deleted, key, std::move(*r)});
                       out.apply = [prev_ptr = std::move(prev_ptr), summary = out.summary](Model& m) mutable {
                           leftover_messages(m, prev_ptr->report.leftovers);
                           for (const auto& i : prev_ptr->report.issues)
                               m.message(Level::warning, i.path + ": " + i.message);
                           m.message(prev_ptr->report.issues.empty() ? Level::info : Level::warning, summary);
                           m.last_update_preview_ = std::move(*prev_ptr);
                           ++m.update_preview_generation_;
                       };
                   } else {
                       auto rep_ptr = std::make_shared<engine::UpdateReport>(std::move(*r));
                       out.apply = [rep_ptr = std::move(rep_ptr), archive = o.archive,
                                    summary = out.summary](Model& m) mutable {
                           engine::UpdateReport rep = std::move(*rep_ptr);
                           leftover_messages(m, rep.leftovers);
                           for (const auto& i : rep.issues)
                               m.message(Level::warning, i.path + ": " + i.message);
                           m.message(rep.issues.empty() ? Level::info : Level::warning, summary);
                           m.last_update_ = std::move(rep);
                           ++m.update_generation_;
                           m.last_update_preview_.reset();
                           if (m.archive_path_ == archive)
                               m.open_archive(archive, m.archive_password_);
                       };
                   }
                   return out;
               },
               {}, false, std::move(writes), is_secret, std::move(retry_factory),
               std::move(retry_target)) != 0;
}

Status Model::export_extract_report(const std::filesystem::path& file) const {
    if (!last_extract_)
        return make_error(ErrorCode::not_found, "no extraction report");
    std::string text = engine::extract_report_json(*last_extract_, archive_path_, true);
    if (!settings_.reports.include_file_names)
        text = engine::report_without_names(text).value();
    return fs::write_file_atomic(file, as_bytes(text), true);
}

// -------------------------------------------------------------------- jobs

std::uint64_t Model::enqueue(JobKind kind, std::string title, std::string profile, Work work, Work resume,
                             bool interactive, std::filesystem::path writes, bool secret,
                             SecretRetry secret_retry, std::filesystem::path secret_target) {
    if (!interactive && static_cast<std::size_t>(std::count_if(jobs_.begin(), jobs_.end(), [](const auto& x) {
                            return !x->interactive;
                        })) >= kMaxJobs) {
        message(Level::error,
                std::format("Not queued: {} (the queue already holds {} jobs)", title, kMaxJobs));
        return 0;
    }
    auto j = std::make_unique<Job>();
    j->info.id = next_id_++;
    j->info.kind = kind;
    j->info.title = std::move(title);
    j->info.profile = std::move(profile);
    j->info.priority = next_priority;
    j->info.queued_at = unix_now();
    j->work = std::move(work);
    j->resume = std::move(resume);
    j->secret = secret;
    j->secret_retry = std::move(secret_retry);
    j->secret_target = std::move(secret_target);
    j->interactive = interactive;
    j->writes = std::move(writes);
    Job& job = *j;
    jobs_.push_back(std::move(j));
    schedule();
    if (job.info.state == JobState::queued)
        message(Level::info,
                std::format("Queued: {}{}", job.info.title, paused_ ? " (the queue is paused)" : ""));
    return job.info.id;
}

void Model::schedule() {
    const std::size_t limit = std::max<std::uint32_t>(1, settings_.queue.max_concurrent_jobs);
    for (;;) {
        std::size_t running = 0;
        Job* next = nullptr;
        for (auto& j : jobs_) {
            if (j->info.state == JobState::running) {
                running += j->interactive ? 0 : 1;
            } else if (j->interactive) {
                next = j.get(); // opening an archive never waits
                break;
            } else if (!next || j->info.priority > next->info.priority) {
                next = j.get();
            }
        }
        if (!next || (!next->interactive && (paused_ || running >= limit)))
            return;
        launch(*next);
    }
}

void Model::launch(Job& j) {
    j.info.state = JobState::running;
    j.info.started_at = unix_now();
    j.progress->reset(engine::JobPhase::idle);
    if (!j.interactive)
        message(Level::info, "Started: " + j.info.title +
                                 (j.info.profile.empty() ? "" : " (profile " + j.info.profile + ")"));
    message(Level::debug,
            std::format("Job {} ({}) started: priority {}, {} running", j.info.id, job_kind_name(j.info.kind),
                        j.info.priority, std::count_if(jobs_.begin(), jobs_.end(), [](const auto& q) {
                            return q->info.state == JobState::running;
                        })));
    j.worker = start_stop_thread(
        [this, id = j.info.id, work = j.work, &pr = *j.progress](const std::stop_token& st) {
            JobOutcome out;
            try {
                out = work(pr, st);
            } catch (const std::exception& e) {
                out = {JobState::failed, std::string("internal error: ") + e.what(), {}, {}};
            }
            post([id, out = std::move(out)](Model& m) mutable { m.finish(id, std::move(out)); });
        });
}

void Model::finish(std::uint64_t id, JobOutcome outcome) {
    const auto it = std::find_if(jobs_.begin(), jobs_.end(), [&](const auto& j) { return j->info.id == id; });
    if (it == jobs_.end())
        return;
    std::unique_ptr<Job> j = std::move(*it);
    jobs_.erase(it);
    if (j->worker.joinable())
        j->worker.join();
    if (!j->interactive) {
        const std::uint64_t done = j->progress->done_bytes.load();
        last_stats_ = JobStatistics{id, j->info.kind, j->info.title, false, done, j->progress->stats()};
        std::string stages;
        for (const auto& [stage, sec] : last_stats_->stats.stage_seconds)
            stages += std::format("{}{} {:.3f} s", stages.empty() ? "" : ", ", stage, sec);
        message(Level::debug, std::format("Job {} ended ({}) after {:.3f} s, {} bytes processed; stages: {}",
                                          id, job_state_name(outcome.state), j->progress->elapsed_seconds(),
                                          done, stages.empty() ? "-" : stages));
        // Bytes since the last sample count toward the next one.
        if (!monitor_.empty()) {
            const auto prev = monitor_done_.find(id);
            const std::uint64_t before = prev == monitor_done_.end() ? 0 : prev->second;
            const double delta = done > before ? static_cast<double>(done - before) : 0.0;
            if (j->info.kind == JobKind::create)
                carry_compress_ += delta;
            if (j->info.kind == JobKind::extract || j->info.kind == JobKind::verify)
                carry_decompress_ += delta;
        }
        monitor_done_.erase(id);
    }
    if (outcome.apply)
        outcome.apply(*this);
    else
        message(outcome.state == JobState::cancelled ? Level::warning : Level::error, outcome.summary);
    if (!j->interactive) {
        j->info.state = outcome.state;
        j->info.finished_at = unix_now();
        j->info.seconds = j->progress->elapsed_seconds();
        j->info.summary = std::move(outcome.summary);
        if (!outcome.report.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(jobs_dir(config_dir_), ec);
            const auto s =
                fs::write_file_atomic(report_file(config_dir_, id), as_bytes(outcome.report), true);
            j->info.has_report = static_cast<bool>(s);
            if (!s)
                message(Level::warning, "The job report was not saved: " + s.error().message);
        }
        const auto& g = settings_.gui;
        if (g.notifications && (outcome.state == JobState::done || outcome.state == JobState::failed) &&
            j->info.seconds >= g.notify_after_seconds)
            notifications_.push_back(
                {id, j->info.kind, outcome.state, j->info.title, j->info.summary, j->info.seconds});
        record(*j);
    }
    schedule();
}

void Model::record(Job& j) {
    if (j.secret) {
        // Release the password-holding closures immediately so no SecretBytes
        // copy remains reachable after the job ends; Retry prompts again.
        j.work = {};
        j.resume = {};
        j.info.retryable = static_cast<bool>(j.secret_retry);
        j.info.resumable = false;
        if (j.secret_retry)
            again_secret_[j.info.id] = {std::move(j.secret_target), std::move(j.secret_retry)};
    } else {
        j.info.retryable = static_cast<bool>(j.work);
        j.info.resumable = j.resume && j.info.started_at != 0 &&
                           (j.info.state == JobState::cancelled || j.info.state == JobState::failed);
        again_[j.info.id] = {std::move(j.work), std::move(j.resume)};
    }
    history_.push_back(j.info);
    while (history_.size() > kHistoryLimit) {
        std::error_code ec;
        std::filesystem::remove(report_file(config_dir_, history_.front().id), ec);
        again_.erase(history_.front().id);
        again_secret_.erase(history_.front().id);
        history_.erase(history_.begin());
    }
    if (!defer_history_save_)
        save_history();
    const bool waiting = std::any_of(jobs_.begin(), jobs_.end(),
                                     [](const auto& q) { return q->info.state == JobState::queued; });
    if (j.info.state == JobState::failed && !settings_.queue.continue_on_error && waiting && !paused_) {
        paused_ = true;
        message(Level::warning, "The queue is paused because a job failed (queue.continue_on_error is off); "
                                "resume it in the Jobs panel.");
    }
}

std::vector<JobInfo> Model::jobs() const {
    std::vector<JobInfo> v;
    v.reserve(jobs_.size());
    for (const auto& j : jobs_)
        v.push_back(j->info);
    std::stable_sort(v.begin(), v.end(), [](const JobInfo& a, const JobInfo& b) {
        if ((a.state == JobState::running) != (b.state == JobState::running))
            return a.state == JobState::running;
        return a.state != JobState::running && a.priority > b.priority;
    });
    return v;
}

JobStatus Model::status(JobKind kind) const {
    const auto it = std::find_if(jobs_.begin(), jobs_.end(), [&](const auto& j) {
        return j->info.state == JobState::running && (kind == JobKind::none || j->info.kind == kind);
    });
    return it == jobs_.end() ? JobStatus{} : status_of(**it);
}

JobStatus Model::job_status(std::uint64_t id) const {
    const auto it = std::find_if(jobs_.begin(), jobs_.end(), [&](const auto& j) {
        return j->info.id == id && j->info.state == JobState::running;
    });
    return it == jobs_.end() ? JobStatus{} : status_of(**it);
}

Dashboard Model::dashboard() const {
    Dashboard d;
    d.inputs = inputs_.size();
    d.totals = totals_;
    if (last_analysis_) {
        for (const auto& f : last_analysis_->formats)
            d.formats.emplace_back(f.format, f.bytes);
        std::stable_sort(d.formats.begin(), d.formats.end(),
                         [](const auto& a, const auto& b) { return a.second > b.second; });
        if (!last_analysis_->estimates.empty()) {
            const auto& e = last_analysis_->estimates.front();
            d.estimated = true;
            d.estimate_stale = analysis_stale();
            d.estimate_input = e.input_bytes;
            d.estimate_low = e.size_low;
            d.estimate_expected = e.size_expected;
            d.estimate_high = e.size_high;
            d.estimate_confidence = e.confidence;
        }
    }
    d.profile = profile_name_;
    if (auto p = job_profile()) {
        d.objective = std::string(config::objective_name(p->optimization.objective));
        const auto& r = p->resources;
        const auto limit = [](std::uint64_t mib, const char* zero) {
            return mib ? format_bytes(mib << 20) : std::string(zero);
        };
        d.budgets.emplace_back("Threads", std::format("{}{}", engine::effective_threads(*p, 0),
                                                      r.max_threads ? "" : " (all logical processors)"));
        d.budgets.emplace_back("Memory", limit(r.max_memory_mib, "automatic (2 GiB)"));
        d.budgets.emplace_back("Temporary storage", limit(r.max_temp_storage_mib, "unlimited"));
        d.budgets.emplace_back("Decoder memory per block", limit(r.max_decode_memory_mib, "unlimited"));
        const auto& o = p->optimization;
        d.budgets.emplace_back("Time budget",
                               o.time_budget_seconds
                                   ? std::format("{} ({})", format_duration(o.time_budget_seconds),
                                                 o.hard_time_limit ? "hard limit" : "soft")
                                   : std::string("unlimited"));
        if (o.target_archive_ratio)
            d.budgets.emplace_back("Target archive size",
                                   std::format("{:.1f}% of the input ({})", *o.target_archive_ratio * 100,
                                               o.target_is_best_effort ? "best effort" : "required"));
    } else {
        d.profile_problem = p.error().message;
    }
    d.output = output;
    std::uint64_t done = 0, total = 0;
    bool unknown = false;
    for (const auto& j : jobs_) {
        if (j->info.state == JobState::queued) {
            ++d.queued;
            continue;
        }
        if (j->info.state != JobState::running || j->interactive)
            continue;
        const JobStatus s = status_of(*j);
        if (++d.running == 1)
            d.status = s;
        if (s.total_bytes == 0)
            unknown = true;
        done += std::min(s.done_bytes, s.total_bytes);
        total += s.total_bytes;
        if (s.kind == JobKind::create && !d.live) {
            d.live = d.have_sizes = true;
            d.input_bytes = s.done_bytes;
            d.output_bytes = s.output_bytes;
        }
    }
    if (d.running && !unknown && total)
        d.overall = static_cast<double>(done) / static_cast<double>(total);
    if (!d.live && last_create_) {
        d.have_sizes = true;
        d.input_bytes = last_create_->input_bytes;
        d.output_bytes = last_create_->archive_bytes;
    }
    if (d.have_sizes && d.input_bytes)
        d.ratio = static_cast<double>(d.output_bytes) / static_cast<double>(d.input_bytes);
    d.savings = static_cast<std::int64_t>(d.input_bytes) - static_cast<std::int64_t>(d.output_bytes);
    if (!monitor_.empty()) {
        d.resident_bytes = monitor_.back().resident_bytes;
        d.engine_bytes = monitor_.back().engine_bytes;
        d.cpu_percent = monitor_.back().cpu_percent;
    }
    return d;
}

JobStatus Model::status_of(const Job& j) {
    JobStatus s;
    const auto& p = *j.progress;
    s.id = j.info.id;
    s.kind = j.info.kind;
    s.phase = p.phase.load();
    s.done_bytes = p.done_bytes.load();
    s.total_bytes = p.total_bytes.load();
    s.output_bytes = p.output_bytes.load();
    s.done_items = p.done_items.load();
    s.total_items = p.total_items.load();
    s.warnings = p.warnings.load();
    s.errors = p.errors.load();
    s.elapsed = p.elapsed_seconds();
    s.item = p.item();
    s.pause_requested = p.pause_requested.load();
    s.paused = p.paused();
    s.memory_in_use = p.memory_in_use.load();
    s.temp_bytes = p.temp_bytes.load();
    s.temp_limit = p.temp_limit.load();
    s.fraction = s.total_bytes
                     ? std::min(1.0, static_cast<double>(s.done_bytes) / static_cast<double>(s.total_bytes))
                     : -1.0;
    s.throughput = s.elapsed > 0.2 ? static_cast<double>(s.done_bytes) / s.elapsed : 0.0;
    if (s.throughput > 0 && s.total_bytes > s.done_bytes && s.elapsed > 2.0)
        s.eta_seconds = static_cast<double>(s.total_bytes - s.done_bytes) / s.throughput;
    return s;
}

bool Model::set_priority(std::uint64_t id, int priority) {
    for (auto& j : jobs_)
        if (j->info.id == id && j->info.state == JobState::queued) {
            j->info.priority = std::clamp(priority, -99, 99);
            return true;
        }
    return false;
}

bool Model::cancel_job(std::uint64_t id) {
    const auto it = std::find_if(jobs_.begin(), jobs_.end(), [&](const auto& j) { return j->info.id == id; });
    if (it == jobs_.end())
        return false;
    if ((*it)->info.state == JobState::running) {
        (*it)->worker.request_stop();
        return true;
    }
    std::unique_ptr<Job> j = std::move(*it);
    jobs_.erase(it);
    j->info.state = JobState::cancelled;
    j->info.finished_at = unix_now();
    j->info.summary = "Cancelled before it started";
    message(Level::warning, "Cancelled: " + j->info.title);
    record(*j);
    return true;
}

bool Model::pause_job(std::uint64_t id, bool pause) {
    for (auto& j : jobs_)
        if (j->info.id == id && j->info.kind != JobKind::open_archive) {
            const bool was = j->progress->pause_requested.load();
            j->progress->request_pause(pause);
            if (was != pause)
                message(Level::info,
                        (pause ? "Pausing at the next safe point: " : "Resumed: ") + j->info.title);
            return true;
        }
    return false;
}

void Model::sample_monitor(double t, std::uint64_t resident_bytes, double cpu_percent) {
    MonitorSample m;
    m.t = t;
    m.cpu_percent = cpu_percent;
    m.resident_bytes = resident_bytes;
    double compress = carry_compress_, decompress = carry_decompress_;
    std::map<std::uint64_t, std::uint64_t> done_now;
    for (const auto& j : jobs_) {
        if (j->info.state != JobState::running)
            continue;
        const engine::Progress& p = *j->progress;
        const std::uint64_t done = p.done_bytes.load();
        done_now[j->info.id] = done;
        const auto prev = monitor_done_.find(j->info.id);
        const std::uint64_t before = prev == monitor_done_.end() ? 0 : prev->second;
        const double delta = done > before ? static_cast<double>(done - before) : 0.0;
        if (j->info.kind == JobKind::create) {
            compress += delta;
            m.output_bytes += p.output_bytes.load();
        }
        if (j->info.kind == JobKind::extract || j->info.kind == JobKind::verify)
            decompress += delta;
        m.engine_bytes += p.memory_in_use.load();
        m.temp_bytes += p.temp_bytes.load();
        m.temp_limit += p.temp_limit.load();
    }
    // The first sample is the baseline: jobs may have run before it.
    if (!monitor_.empty() && t > monitor_.back().t) {
        const double dt = t - monitor_.back().t;
        m.compress_bps = compress / dt;
        m.decompress_bps = decompress / dt;
    }
    carry_compress_ = carry_decompress_ = 0;
    monitor_done_ = std::move(done_now);
    monitor_.push_back(m);
    while (monitor_.size() > kMonitorSamples)
        monitor_.pop_front();
}

std::optional<JobStatistics> Model::job_statistics(std::uint64_t id) const {
    for (const auto& j : jobs_) {
        if (j->info.state != JobState::running || j->interactive || (id && j->info.id != id))
            continue;
        return JobStatistics{
            j->info.id,          j->info.kind, j->info.title, true, j->progress->done_bytes.load(),
            j->progress->stats()};
    }
    return last_stats_;
}

void Model::cancel() {
    std::vector<std::uint64_t> ids;
    bool queued = false;
    for (const auto& j : jobs_) {
        ids.push_back(j->info.id);
        queued |= j->info.state != JobState::running;
    }
    // The history is written once for all the jobs cancelled before they
    // started, not once (with a flush to the disk) per job.
    defer_history_save_ = true;
    for (const auto id : ids)
        cancel_job(id);
    defer_history_save_ = false;
    if (queued)
        save_history();
}

bool Model::retry_job(std::uint64_t id) {
    const auto h =
        std::find_if(history_.begin(), history_.end(), [&](const JobInfo& i) { return i.id == id; });
    if (h == history_.end())
        return false;
    if (const auto sit = again_secret_.find(id); sit != again_secret_.end() && sit->second.second) {
        password_wanted_ = sit->second.first;
        pending_password_action_ = sit->second.second;
        return true;
    }
    const auto it = again_.find(id);
    if (it == again_.end() || !it->second.first)
        return false;
    const auto [work, resume] = it->second;
    enqueue(h->kind, h->title, h->profile, work, resume);
    return true;
}

bool Model::resume_job(std::uint64_t id) {
    const auto it = again_.find(id);
    const auto h =
        std::find_if(history_.begin(), history_.end(), [&](const JobInfo& i) { return i.id == id; });
    if (it == again_.end() || !it->second.second || h == history_.end() || !h->resumable)
        return false;
    const Work resume = it->second.second;
    enqueue(h->kind, h->title.ends_with(" (resumed)") ? h->title : h->title + " (resumed)", h->profile,
            resume, resume);
    return true;
}

void Model::pause_queue(bool paused) {
    paused_ = paused;
    if (!paused_)
        schedule();
}

Result<std::string> Model::job_report(std::uint64_t id) const {
    const auto h =
        std::find_if(history_.begin(), history_.end(), [&](const JobInfo& i) { return i.id == id; });
    if (h == history_.end() || !h->has_report)
        return make_error(ErrorCode::not_found, "this job has no saved report");
    std::ifstream f(report_file(config_dir_, id), std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (!f.good() && !f.eof())
        return make_error(ErrorCode::io, "cannot read the saved report");
    if (text.empty())
        return make_error(ErrorCode::not_found, "the saved report is missing");
    return text;
}

Status Model::export_report(std::uint64_t id, const std::filesystem::path& file) const {
    PACKER_TRY_ASSIGN(std::string text, job_report(id));
    if (!settings_.reports.include_file_names) {
        PACKER_TRY_ASSIGN(text, engine::report_without_names(text));
    }
    return fs::write_file_atomic(file, as_bytes(text), true);
}

void Model::clear_history() {
    std::error_code ec;
    for (const auto& h : history_)
        std::filesystem::remove(report_file(config_dir_, h.id), ec);
    history_.clear();
    again_.clear();
    again_secret_.clear();
    save_history();
}

void Model::load_history() {
    const auto file = jobs_dir(config_dir_) / "history.json";
    std::error_code ec;
    if (!std::filesystem::exists(file, ec))
        return;
    Bytes raw;
    constexpr std::uint64_t kMaxHistoryBytes = 16u << 20;
    if (auto s = fs::read_whole_file(file, raw, kMaxHistoryBytes); !s) {
        std::filesystem::rename(file, jobs_dir(config_dir_) / "history.json.bad", ec);
        message(Level::warning, "The job history could not be read (" + s.error().message +
                                    "); it was set aside as jobs/history.json.bad.");
        return;
    }
    const auto j = nlohmann::json::parse(raw.begin(), raw.end(), nullptr, false);
    const int schema =
        j.is_object() && j.contains("schema_version") && j["schema_version"].is_number_integer()
            ? j["schema_version"].get<int>()
            : 0;
    if (j.is_discarded() || !j.is_object() || schema != 1 || !j.contains("jobs") || !j["jobs"].is_array()) {
        std::filesystem::rename(file, jobs_dir(config_dir_) / "history.json.bad", ec);
        message(Level::warning,
                "The job history could not be read or uses an unsupported schema; it was set aside as "
                "jobs/history.json.bad.");
        return;
    }
    constexpr JobKind kinds[] = {JobKind::create,   JobKind::extract, JobKind::verify, JobKind::analyze,
                                 JobKind::selftest, JobKind::bench,   JobKind::repair, JobKind::update};
    constexpr JobState states[] = {JobState::done, JobState::failed, JobState::cancelled};
    constexpr std::uint64_t kMaxJobId = 1'000'000'000'000ull;
    auto cap = [](std::string s, std::size_t max_len) {
        if (s.size() > max_len)
            s.resize(max_len);
        return s;
    };
    std::set<std::uint64_t> seen_ids;
    for (const auto& r : j["jobs"]) {
        try {
            if (!r.is_object())
                continue;
            JobInfo i;
            i.id = r.at("id").get<std::uint64_t>();
            if (i.id == 0 || i.id > kMaxJobId || !seen_ids.insert(i.id).second)
                continue;
            const auto kind = r.at("kind").get<std::string>();
            const auto state = r.at("state").get<std::string>();
            const auto k = std::find_if(std::begin(kinds), std::end(kinds),
                                        [&](JobKind x) { return kind == job_kind_name(x); });
            const auto st = std::find_if(std::begin(states), std::end(states),
                                         [&](JobState x) { return state == job_state_name(x); });
            if (k == std::end(kinds) || st == std::end(states))
                continue;
            i.kind = *k;
            i.state = *st;
            i.title = cap(r.at("title").get<std::string>(), 1024);
            i.profile = cap(r.value("profile", std::string()), 256);
            i.priority = std::clamp(r.value("priority", 0), -99, 99);
            i.queued_at = r.value("queued_at", std::int64_t{0});
            i.started_at = r.value("started_at", std::int64_t{0});
            i.finished_at = r.value("finished_at", std::int64_t{0});
            const double sec = r.value("seconds", 0.0);
            i.seconds = std::isfinite(sec) && sec >= 0.0 ? sec : 0.0;
            i.summary = cap(r.value("summary", std::string()), 4096);
            i.has_report = r.value("report", false);
            next_id_ = std::max(next_id_, i.id + 1);
            history_.push_back(std::move(i));
        } catch (const nlohmann::json::exception&) {
            // A damaged record is left out; the others are kept.
            continue;
        }
    }
    while (history_.size() > kHistoryLimit)
        history_.erase(history_.begin());
}

void Model::save_history() {
    nlohmann::json jobs = nlohmann::json::array();
    for (const auto& h : history_)
        jobs.push_back({{"id", h.id},
                        {"kind", job_kind_name(h.kind)},
                        {"title", h.title},
                        {"profile", h.profile},
                        {"priority", h.priority},
                        {"state", job_state_name(h.state)},
                        {"queued_at", h.queued_at},
                        {"started_at", h.started_at},
                        {"finished_at", h.finished_at},
                        {"seconds", h.seconds},
                        {"summary", h.summary},
                        {"report", h.has_report}});
    const std::string text = nlohmann::json{{"schema_version", 1}, {"jobs", std::move(jobs)}}.dump(1) + "\n";
    std::error_code ec;
    std::filesystem::create_directories(jobs_dir(config_dir_), ec);
    if (auto s = fs::write_file_atomic(jobs_dir(config_dir_) / "history.json", as_bytes(text), true); !s)
        message(Level::error, "Cannot save the job history: " + s.error().message);
}

void Model::wait_idle() {
    if (scan_thread_.joinable())
        scan_thread_.join();
    for (;;) {
        for (auto& j : jobs_)
            if (j->worker.joinable())
                j->worker.join();
        poll();
        if (std::none_of(jobs_.begin(), jobs_.end(),
                         [](const auto& j) { return j->info.state == JobState::running; }))
            break;
    }
}

bool Model::wait_job_paused(std::uint64_t id, std::chrono::milliseconds timeout) {
    for (auto& j : jobs_)
        if (j->info.id == id) {
            const bool ok = j->progress->wait_paused(timeout);
            poll();
            return ok;
        }
    return false;
}

ProcessUsage sample_process_usage() {
    ProcessUsage u;
    u.resident_bytes = sysinfo::process_resident_bytes();
    static std::mutex mu;
    static bool initialized = false;
    static double last_cpu = 0.0;
    static auto last_wall = std::chrono::steady_clock::now();
    const double cpu = sysinfo::process_cpu_seconds();
    const auto now = std::chrono::steady_clock::now();
    const unsigned cpus = std::max(1u, std::thread::hardware_concurrency());
    std::lock_guard lock(mu);
    if (initialized) {
        const double wall = std::chrono::duration<double>(now - last_wall).count();
        if (wall > 0.0 && cpu >= last_cpu)
            u.cpu_percent = 100.0 * (cpu - last_cpu) / wall / static_cast<double>(cpus);
    }
    initialized = true;
    last_cpu = cpu;
    last_wall = now;
    return u;
}

float compute_display_scale(float reported_scale) noexcept {
    if (!std::isfinite(reported_scale) || reported_scale < 1.0f)
        return 1.0f;
    return std::min(reported_scale, 4.0f);
}

ThemePalette theme_palette(std::string_view theme) noexcept {
    if (theme == "light") {
        // ImGui::StyleColorsLight() ImGuiCol_WindowBg = (0.94, 0.94, 0.94)
        return {{0.94f, 0.94f, 0.94f, 1.0f}, {0.05f, 0.42f, 0.08f, 1.0f}, {0.55f, 0.31f, 0.00f, 1.0f},
                {0.72f, 0.08f, 0.08f, 1.0f}, {0.06f, 0.30f, 0.68f, 1.0f}, {0.34f, 0.34f, 0.34f, 1.0f}};
    }
    if (theme == "high_contrast") {
        // High-contrast ImGuiCol_WindowBg = (0, 0, 0)
        return {{0.00f, 0.00f, 0.00f, 1.0f}, {0.45f, 1.00f, 0.45f, 1.0f}, {1.00f, 0.90f, 0.20f, 1.0f},
                {1.00f, 0.50f, 0.50f, 1.0f}, {0.55f, 0.85f, 1.00f, 1.0f}, {0.80f, 0.80f, 0.80f, 1.0f}};
    }
    // ImGui::StyleColorsDark() ImGuiCol_WindowBg = (0.06, 0.06, 0.06)
    return {{0.06f, 0.06f, 0.06f, 1.0f}, {0.38f, 0.90f, 0.42f, 1.0f}, {1.00f, 0.80f, 0.25f, 1.0f},
            {1.00f, 0.48f, 0.46f, 1.0f}, {0.52f, 0.78f, 1.00f, 1.0f}, {0.68f, 0.68f, 0.68f, 1.0f}};
}

double wcag_contrast(ColorRgba a, ColorRgba b) noexcept {
    auto lin = [](float c) {
        const double v = std::clamp(static_cast<double>(c), 0.0, 1.0);
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    auto lum = [&](ColorRgba x) { return 0.2126 * lin(x.r) + 0.7152 * lin(x.g) + 0.0722 * lin(x.b); };
    const double l1 = lum(a), l2 = lum(b);
    return (std::max(l1, l2) + 0.05) / (std::min(l1, l2) + 0.05);
}

SystemFontPaths platform_font_candidates(std::string_view os_tag,
                                         const std::filesystem::path& win_fonts_dir) {
    SystemFontPaths out;
    if (os_tag == "windows") {
        if (!win_fonts_dir.empty()) {
            out.base = {win_fonts_dir / "segoeui.ttf"};
            out.cjk = {win_fonts_dir / "msyh.ttc", win_fonts_dir / "YuGothM.ttc",
                       win_fonts_dir / "malgun.ttf"};
        }
        return out;
    }
    if (os_tag == "macos") {
        out.base = {"/System/Library/Fonts/SFNS.ttf", "/System/Library/Fonts/Helvetica.ttc",
                    "/System/Library/Fonts/Supplemental/Arial.ttf"};
        out.cjk = {"/System/Library/Fonts/PingFang.ttc", "/System/Library/Fonts/Hiragino Sans GB.ttc"};
        return out;
    }
    out.base = {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                "/usr/share/fonts/TTF/DejaVuSans.ttf",
                "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
                "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                "/usr/share/fonts/opentype/noto/NotoSans-Regular.ttf",
                "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"};
    out.cjk = {"/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
               "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
               "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc"};
    return out;
}

std::optional<std::filesystem::path> first_existing_font(const std::vector<std::filesystem::path>& paths) {
    std::error_code ec;
    for (const auto& p : paths)
        if (std::filesystem::exists(p, ec))
            return p;
    return std::nullopt;
}

} // namespace packer::gui
