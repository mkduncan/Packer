#include "cli/cli.hpp"

#include "analysis/identify.hpp"
#include "analysis/signatures.hpp"
#include "archive/reader.hpp"
#include "cli/password.hpp"
#include "config/profile.hpp"
#include "config/settings.hpp"
#include "core/async.hpp"
#include "core/build_info.hpp"
#include "core/notices.hpp"
#include "core/system_info.hpp"
#include "core/unicode.hpp"
#include "core/version.hpp"
#include "engine/analyze.hpp"
#include "engine/bench.hpp"
#include "engine/content_map.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "engine/inspect.hpp"
#include "engine/optimizer.hpp"
#include "engine/policy.hpp"
#include "engine/repair.hpp"
#include "engine/report_json.hpp"
#include "engine/salvage.hpp"
#include "engine/selection.hpp"
#include "engine/selftest.hpp"
#include "engine/update.hpp"
#include "engine/verify.hpp"
#include "filesystem/os.hpp"
#include "registry/registry.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <stop_token>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#define PACKER_ISATTY(f) _isatty(_fileno(f))
#else
#include <atomic>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#define PACKER_ISATTY(f) isatty(fileno(f))
#endif

namespace packer::cli {
namespace {

using nlohmann::json;
namespace stdfs = std::filesystem;

void out(std::string_view s) {
    (void)std::fwrite(s.data(), 1, s.size(), stdout);
}
void err(std::string_view s) {
    (void)std::fwrite(s.data(), 1, s.size(), stderr);
}

// Ctrl+C, Ctrl+Break, closing the console, and SIGINT/SIGTERM request the
// engine's cancellation: the job stops at its next safe point, removes its
// temporary files, and the command exits 5, instead of the process ending
// in the middle of a write.
std::stop_source& interrupt_source() {
    static std::stop_source s;
    return s;
}

#if defined(_WIN32)
std::mutex g_finished_mutex;
std::condition_variable g_finished_cv;
bool g_finished = false;

BOOL WINAPI on_console_event(DWORD type) {
    interrupt_source().request_stop();
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT)
        return TRUE;
    // Closing the console, logoff, shutdown: the process ends when this
    // returns, and the system waits about 5 s, so give the job that long to
    // clean up.
    std::unique_lock lock(g_finished_mutex);
    g_finished_cv.wait_for(lock, std::chrono::milliseconds(4500), [] { return g_finished; });
    return TRUE;
}

class InterruptGuard {
public:
    InterruptGuard() { SetConsoleCtrlHandler(on_console_event, TRUE); }
    ~InterruptGuard() {
        {
            std::lock_guard lock(g_finished_mutex);
            g_finished = true;
        }
        g_finished_cv.notify_all();
        SetConsoleCtrlHandler(on_console_event, FALSE);
    }
    InterruptGuard(const InterruptGuard&) = delete;
    InterruptGuard& operator=(const InterruptGuard&) = delete;
};
#else
std::atomic<bool> g_signalled{false};
volatile sig_atomic_t g_sig_pipe_write = -1;
extern "C" void on_signal(int) {
    const int saved_errno = errno;
    g_signalled.store(true, std::memory_order_relaxed);
    const int fd = static_cast<int>(g_sig_pipe_write);
    if (fd >= 0) {
        const char b = 1;
        const auto ignored = ::write(fd, &b, 1);
        (void)ignored;
    }
    errno = saved_errno;
}

// A signal handler may only set the flag and write to a non-blocking pipe;
// a dedicated watcher thread wakes immediately via poll() and requests stop.
class InterruptGuard {
public:
    InterruptGuard() {
        g_signalled.store(false, std::memory_order_relaxed);
        auto make_pipe = [](int fds[2]) -> bool {
            if (::pipe(fds) != 0) {
                fds[0] = -1;
                fds[1] = -1;
                return false;
            }
            for (int i = 0; i < 2; ++i) {
                const int fl = ::fcntl(fds[i], F_GETFD);
                if (fl >= 0)
                    (void)::fcntl(fds[i], F_SETFD, fl | FD_CLOEXEC);
                const int st = ::fcntl(fds[i], F_GETFL);
                if (st >= 0)
                    (void)::fcntl(fds[i], F_SETFL, st | O_NONBLOCK);
            }
            return true;
        };
        use_pipes_ = make_pipe(sig_pipe_) && make_pipe(wake_pipe_);
        if (use_pipes_) {
            g_sig_pipe_write = sig_pipe_[1];
        } else {
            close_pipes();
        }
        struct sigaction sa{};
        sa.sa_handler = on_signal;
        (void)sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        (void)::sigaction(SIGINT, &sa, nullptr);
        (void)::sigaction(SIGTERM, &sa, nullptr);
        if (use_pipes_) {
            const int sig_rd = sig_pipe_[0];
            const int wake_rd = wake_pipe_[0];
            watch_ = start_stop_thread([sig_rd, wake_rd]() {
                struct pollfd fds[2]{};
                fds[0].fd = sig_rd;
                fds[0].events = POLLIN;
                fds[1].fd = wake_rd;
                fds[1].events = POLLIN;
                for (;;) {
                    const int rc = ::poll(fds, 2, -1);
                    if (rc < 0) {
                        if (errno == EINTR)
                            continue;
                        return;
                    }
                    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                        interrupt_source().request_stop();
                        return;
                    }
                    if (fds[1].revents & (POLLIN | POLLHUP | POLLERR))
                        return;
                }
            });
        } else {
            watch_ = start_stop_thread([](const std::stop_token& st) {
                while (!st.stop_requested()) {
                    if (g_signalled.load(std::memory_order_relaxed)) {
                        interrupt_source().request_stop();
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            });
        }
    }
    ~InterruptGuard() {
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        (void)sigemptyset(&dfl.sa_mask);
        (void)::sigaction(SIGINT, &dfl, nullptr);
        (void)::sigaction(SIGTERM, &dfl, nullptr);
        g_sig_pipe_write = -1;
        if (use_pipes_ && wake_pipe_[1] >= 0) {
            const char b = 1;
            const auto ignored = ::write(wake_pipe_[1], &b, 1);
            (void)ignored;
        } else {
            watch_.request_stop();
        }
        if (watch_.joinable())
            watch_.join();
        close_pipes();
    }
    InterruptGuard(const InterruptGuard&) = delete;
    InterruptGuard& operator=(const InterruptGuard&) = delete;

private:
    void close_pipes() noexcept {
        for (int* p : {&sig_pipe_[0], &sig_pipe_[1], &wake_pipe_[0], &wake_pipe_[1]}) {
            if (*p >= 0) {
                (void)::close(*p);
                *p = -1;
            }
        }
    }

    int sig_pipe_[2]{-1, -1};
    int wake_pipe_[2]{-1, -1};
    bool use_pipes_ = false;
    StopThread watch_;
};
#endif

stdfs::path to_path(const std::string& arg) {
#if defined(_WIN32)
    return stdfs::path(unicode::wtf8_to_wide(arg));
#else
    return stdfs::path(arg);
#endif
}

using engine::path_text;

int exit_for(ErrorCode c) {
    switch (c) {
    case ErrorCode::ok:
        return exit_success;
    case ErrorCode::invalid_argument:
        return exit_usage;
    case ErrorCode::verification_failed:
        return exit_verification;
    case ErrorCode::limit_exceeded:
    case ErrorCode::cancelled:
    case ErrorCode::out_of_memory:
        return exit_resource;
    case ErrorCode::internal:
        return exit_internal;
    default:
        return exit_input;
    }
}

int fail(const Error& e) {
    err(std::format("error ({}): {}\n", error_code_name(e.code), e.message));
    return exit_for(e.code);
}

// Configuration problems (unknown, invalid, or newer-versioned profiles) are
// usage errors; failing to read the file is an input error.
int fail_config(const Error& e) {
    err(std::format("error ({}): {}\n", error_code_name(e.code), e.message));
    return e.code == ErrorCode::io || e.code == ErrorCode::access_denied ? exit_input : exit_usage;
}

int usage_error(std::string_view msg) {
    err(std::format("error: {}\nRun '{} help' for usage.\n", msg, build_info::cli_name));
    return exit_usage;
}

// Minimal option parser: --name [value] options declared per command.
// NOLINTNEXTLINE(bugprone-exception-escape): MSVC STL _Throw_bad_array_new_length
struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::vector<std::string>> values; // repeatable options keep every value
    std::set<std::string> flags;
    bool has(const std::string& f) const { return flags.contains(f); }
    std::optional<std::string> value(const std::string& k) const {
        auto it = values.find(k);
        return it == values.end() ? std::nullopt : std::optional(it->second.back());
    }
    std::vector<std::string> all(const std::string& k) const {
        auto it = values.find(k);
        return it == values.end() ? std::vector<std::string>{} : it->second;
    }
};

// A JSON report, without file and folder names under --no-names.
std::string report(const Args& a, const std::string& text) {
    return a.has("no-names") ? engine::report_without_names(text).value() : text;
}

std::optional<Args> parse(const std::vector<std::string>& a, std::size_t first,
                          const std::set<std::string>& flag_names, const std::set<std::string>& value_names,
                          std::string& error) {
    Args r;
    for (std::size_t i = first; i < a.size(); ++i) {
        const std::string& s = a[i];
        if (s == "--") {
            for (++i; i < a.size(); ++i)
                r.positional.push_back(a[i]);
            break;
        }
        if (s.starts_with("--")) {
            std::string name = s.substr(2), val;
            const auto eq = name.find('=');
            const bool inline_value = eq != std::string::npos;
            if (inline_value) {
                val = name.substr(eq + 1);
                name = name.substr(0, eq);
            }
            if (flag_names.contains(name) && !inline_value) {
                r.flags.insert(name);
            } else if (value_names.contains(name)) {
                if (!inline_value) {
                    if (i + 1 >= a.size()) {
                        error = "option --" + name + " needs a value";
                        return std::nullopt;
                    }
                    val = a[++i];
                }
                r.values[name].push_back(val);
            } else {
                error = "unknown option --" + name;
                return std::nullopt;
            }
        } else {
            r.positional.push_back(s);
        }
    }
    return r;
}

// The password of an encrypted archive: from standard input with
// --password-stdin, otherwise typed on the console (twice for a new archive).
Result<archive::SecretBytes> read_password(const Args& a, bool twice) {
    const bool piped = a.has("password-stdin");
    PACKER_TRY_ASSIGN(archive::SecretBytes p,
                      piped ? read_stdin_password() : read_console_password("Password: "));
    if (p.size() == 0)
        return make_error(ErrorCode::invalid_argument, "the password is empty");
    if (twice && !piped) {
        PACKER_TRY_ASSIGN(const archive::SecretBytes again, read_console_password("Repeat the password: "));
        if (again.view() != p.view())
            return make_error(ErrorCode::invalid_argument, "the two passwords differ");
    }
    return p;
}

archive::PasswordSource password_source(const Args& a) {
    return [&a] { return read_password(a, false); };
}

// ------------------------------------------------------------------ commands

int cmd_version(const Args& a) {
    if (a.has("json")) {
        json j = {
            {"product", build_info::product_name},      {"version", build_info::version},
            {"license", build_info::license},           {"repository", build_info::repository},
            {"compiler", build_info::compiler_id},      {"compiler_version", build_info::compiler_version},
            {"cxx_standard", build_info::cxx_standard}, {"distribution", build_info::distribution},
            {"system", build_info::system_name},        {"processor", build_info::system_processor}};
        out(j.dump(2) + "\n");
    } else {
        out(build_description() + "\n");
    }
    return exit_success;
}

int cmd_notices() {
    out(notices::third_party_notices());
    return exit_success;
}

json method_json(const MethodEntry& e) {
    const MethodInfo& i = e.info;
    json params = json::array();
    for (const auto& p : i.params) {
        json pj = {{"key", p.key}, {"label", p.label}, {"min", p.min},
                   {"max", p.max}, {"default", p.def}, {"stored", p.stored}};
        if (!p.help.empty())
            pj["help"] = p.help;
        if (!p.choices.empty()) {
            json c = json::array();
            for (auto ch : p.choices)
                c.push_back(ch);
            pj["choices"] = std::move(c);
        }
        params.push_back(std::move(pj));
    }
    json j = {{"id", i.id},
              {"version", i.version},
              {"key", i.key},
              {"name", i.display_name},
              {"kind", method_kind_name(i.kind)},
              {"availability", availability_name(e.availability)},
              {"tier", tier_name(i.tier)},
              {"family", i.family},
              {"library", i.library},
              {"library_version", i.library_version},
              {"license", i.license},
              {"encoder", i.has_encoder},
              {"decoder", i.has_decoder},
              {"stable_public_format", i.stable_public_format},
              {"pinned_encoder", i.pinned_encoder},
              {"safe_for_untrusted", i.safe_for_untrusted},
              {"max_input", i.max_input},
              {"speed", i.speed_note},
              {"memory", i.memory_note},
              {"suitable_for", i.suitable_for},
              {"parameters", std::move(params)}};
    if (e.availability != Availability::available)
        j["reason"] = e.unavailable_reason;
    return j;
}

int cmd_methods(const Args& a, bool transforms) {
    const auto& reg = Registry::instance();
    json arr = json::array();
    std::string text;
    for (const auto& e : reg.methods()) {
        if ((e.info.kind == MethodKind::transform) != transforms)
            continue;
        arr.push_back(method_json(e));
        text += std::format("{:<14} {:<8} {:<12} {:<13} {}\n", e.info.key, method_kind_name(e.info.kind),
                            tier_name(e.info.tier), availability_name(e.availability),
                            e.availability == Availability::available ? std::string(e.info.display_name)
                                                                      : std::string(e.unavailable_reason));
        // Codec and filter parameters are profile keys (create --set codecs.<key>.<param>=<value>).
        const std::string prefix = e.info.kind == MethodKind::transform ? "" : "codecs.";
        if (e.availability == Availability::available)
            for (const auto& p : e.info.params)
                text += std::format("    {}{}.{} {}..{} (default {}){}\n", prefix, e.info.key, p.key, p.min,
                                    p.max, p.def, p.help.empty() ? "" : "  " + std::string(p.help));
    }
    if (!transforms)
        text += "\nSet parameters with: packer create ... --set codecs.<codec>.<parameter>=<value>\n";
    if (a.has("json"))
        out(arr.dump(2) + "\n");
    else
        out(text);
    return exit_success;
}

int cmd_formats(const Args& a) {
    json arr = json::array();
    std::string text;
    for (const auto& f : analysis::known_formats()) {
        arr.push_back({{"key", f.key},
                       {"description", f.description},
                       {"category", analysis::category_name(f.category)},
                       {"basis", f.basis},
                       {"extensions", f.extensions}});
        text += std::format("{:<22} {:<16} {:<18} {}{}\n", f.key, analysis::category_name(f.category),
                            f.basis, f.description, f.extensions.empty() ? "" : " (" + f.extensions + ")");
    }
    text += std::format("\n{} formats\n", arr.size());
    if (a.has("json"))
        out(arr.dump(2) + "\n");
    else
        out(text);
    return exit_success;
}

int cmd_capabilities(const Args& a) {
    const auto& reg = Registry::instance();
    json caps = json::array();
    for (const auto& c : reg.capabilities())
        caps.push_back({{"kind", capability_kind_name(c.kind)},
                        {"name", c.name},
                        {"version", c.version},
                        {"detail", c.detail},
                        {"available", c.available}});
    json methods = json::array();
    for (const auto& e : reg.methods())
        methods.push_back(method_json(e));
    const auto sys = sysinfo::system_info();
    json j = {{"product", build_info::product_name},
              {"version", build_info::version},
              {"distribution", build_info::distribution},
              {"archive_format", std::format("{}.{}", archive::kFormatMajor, archive::kFormatMinor)},
              {"archive_formats_read", json::array({"1.0", "1.1", "1.2"})},
              {"processor", {{"name", sys.processor}, {"features", sys.cpu_features}}},
              {"capabilities", std::move(caps)},
              {"methods", std::move(methods)}};
    (void)a; // machine-readable output is the default and only form
    out(j.dump(2) + "\n");
    return exit_success;
}

stdfs::path config_dir(const Args& a) {
    if (auto d = a.value("config-dir"))
        return to_path(*d);
    return config::config_location(fs::os::executable_dir()).dir;
}

// Resolves a profile by built-in name, user profile name, or file path.
Result<config::Profile> resolve_profile(const std::string& ref, const stdfs::path& cfg,
                                        std::vector<config::Issue>& issues) {
    if (auto b = config::find_builtin(ref))
        return *b;
    stdfs::path file = to_path(ref);
    std::error_code ec;
    if (!stdfs::exists(file, ec))
        file = config::profile_path(cfg, ref);
    if (!stdfs::exists(file, ec))
        return make_error(ErrorCode::not_found,
                          "no built-in profile, user profile, or file named '" + ref + "'");
    PACKER_TRY_ASSIGN(config::ProfileParse p, config::load_profile_file(file));
    issues = std::move(p.issues);
    return std::move(p.profile);
}

// Format rule inheritance (format_rules_from): bases are built-in or user profiles.
Status inherit_rules(config::Profile& p, const stdfs::path& cfg) {
    return config::inherit_format_rules(p, [&](std::string_view name) -> std::optional<config::Profile> {
        if (auto b = config::find_builtin(name))
            return b;
        if (auto f = config::find_user_profile_file(cfg, name))
            if (auto r = config::load_profile_file(*f))
                return std::move(r->profile);
        return std::nullopt;
    });
}

int cmd_profiles(const Args& a) {
    const std::string sub = a.positional.empty() ? "list" : a.positional[0];
    const stdfs::path cfg = config_dir(a);
    if (sub == "list") {
        std::vector<std::string> notices;
        auto user = config::load_user_profiles(cfg, notices);
        for (const auto& n : notices)
            err("warning: " + n + "\n");
        json arr = json::array();
        std::string text;
        for (const auto& p : config::builtin_profiles()) {
            arr.push_back({{"name", p.name}, {"builtin", true}, {"description", p.description}});
            text += std::format("{:<22} built-in  {}\n", p.name, p.description);
        }
        for (const auto& p : user) {
            arr.push_back({{"name", p.name}, {"builtin", false}, {"description", p.description}});
            text += std::format("{:<22} user      {}\n", p.name, p.description);
        }
        if (a.has("json"))
            out(arr.dump(2) + "\n");
        else
            out(text);
        return notices.empty() ? exit_success : exit_warnings;
    }
    if (sub == "show" || sub == "validate") {
        if (a.positional.size() != 2)
            return usage_error("profiles " + sub + " needs a profile name or file");
        std::vector<config::Issue> issues;
        auto p = resolve_profile(a.positional[1], cfg, issues);
        if (!p)
            return fail_config(p.error());
        auto v = config::validate_profile(*p);
        issues.insert(issues.end(), v.begin(), v.end());
        if (sub == "show")
            out(config::profile_to_json(*p));
        if (a.has("json") && sub == "validate") {
            json arr = json::array();
            for (const auto& i : issues)
                arr.push_back({{"severity", i.severity == config::Severity::error ? "error" : "warning"},
                               {"path", i.path},
                               {"message", i.message}});
            out(json({{"valid", !config::has_errors(issues)}, {"issues", arr}}).dump(2) + "\n");
        } else {
            err(config::format_issues(issues));
            if (sub == "validate" && issues.empty())
                out("profile is valid\n");
        }
        if (config::has_errors(issues))
            return exit_usage;
        return issues.empty() ? exit_success : exit_warnings;
    }
    if (sub == "export") {
        if (a.positional.size() != 3)
            return usage_error("profiles export <name> <file>");
        std::vector<config::Issue> issues;
        auto p = resolve_profile(a.positional[1], cfg, issues);
        if (!p)
            return fail_config(p.error());
        if (auto s = config::save_profile_file(to_path(a.positional[2]), *p, a.has("overwrite")); !s)
            return fail(s.error());
        out("exported to " + a.positional[2] + "\n");
        return exit_success;
    }
    if (sub == "import") {
        if (a.positional.size() != 2)
            return usage_error("profiles import <file>");
        auto parsed = config::load_profile_file(to_path(a.positional[1]));
        if (!parsed)
            return fail_config(parsed.error());
        err(config::format_issues(parsed->issues));
        if (config::find_builtin(parsed->profile.name))
            return usage_error("'" + parsed->profile.name +
                               "' is the name of a built-in profile; rename it first");
        const auto dest = config::profile_path(cfg, parsed->profile.name);
        if (auto s = config::save_profile_file(dest, parsed->profile, a.has("overwrite")); !s)
            return fail(s.error());
        out("imported '" + parsed->profile.name + "' to " + path_text(dest) + "\n");
        return parsed->issues.empty() ? exit_success : exit_warnings;
    }
    if (sub == "diff") {
        if (a.positional.size() != 3)
            return usage_error("profiles diff <a> <b>");
        std::vector<config::Issue> issues;
        auto pa = resolve_profile(a.positional[1], cfg, issues);
        if (!pa)
            return fail_config(pa.error());
        auto pb = resolve_profile(a.positional[2], cfg, issues);
        if (!pb)
            return fail_config(pb.error());
        const auto d = config::diff_profiles(*pa, *pb);
        if (a.has("json")) {
            json arr = json::array();
            for (const auto& x : d)
                arr.push_back({{"path", x.path}, {"a", x.a}, {"b", x.b}});
            out(arr.dump(2) + "\n");
        } else {
            for (const auto& x : d)
                out(std::format("{:<44} {:<24} {}\n", x.path, x.a, x.b));
            out(std::format("{} differences\n", d.size()));
        }
        return exit_success;
    }
    if (sub == "rename") {
        if (a.positional.size() != 3)
            return usage_error("profiles rename <name> <new name>");
        if (auto s = config::rename_user_profile(cfg, a.positional[1], a.positional[2]); !s)
            return fail(s.error());
        out("renamed '" + a.positional[1] + "' to '" + a.positional[2] + "'\n");
        return exit_success;
    }
    if (sub == "delete") {
        if (a.positional.size() != 2)
            return usage_error("profiles delete <name>");
        if (config::find_builtin(a.positional[1]))
            return usage_error("built-in profiles cannot be deleted");
        if (auto s = config::delete_user_profile(cfg, a.positional[1]); !s)
            return fail(s.error());
        out("deleted '" + a.positional[1] + "'\n");
        return exit_success;
    }
    return usage_error("unknown profiles subcommand '" + sub +
                       "' (list, show, validate, export, import, diff, rename, delete)");
}

template <class T>
bool parse_number(const std::string& s, T& v) {
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    return ec == std::errc() && ptr == s.data() + s.size();
}

bool parse_read_limits(const Args& a, archive::ReadLimits& lim, std::string& error) {
    if (auto m = a.value("index-limit")) {
        std::uint64_t mib = 0;
        if (!parse_number(*m, mib) || mib == 0 || mib > 4096) {
            error = "--index-limit needs a size in MiB (1..4096)";
            return false;
        }
        lim.max_index_raw = mib << 20;
    }
    if (auto m = a.value("chunk-ref-limit")) {
        std::uint64_t n = 0;
        if (!parse_number(*m, n) || n == 0) {
            error = "--chunk-ref-limit needs a positive integer";
            return false;
        }
        lim.max_chunk_references = n;
    }
    if (auto m = a.value("kdf-memory-limit")) {
        std::uint64_t mib = 0;
        if (!parse_number(*m, mib) || mib == 0 || mib > (1ull << 24)) {
            error = "--kdf-memory-limit needs a size in MiB";
            return false;
        }
        lim.max_kdf_memory = mib << 20;
    }
    return true;
}

int cmd_inspect(const Args& a) {
    if (a.positional.size() != 1)
        return usage_error("inspect needs exactly one archive");
    archive::ReadLimits limits;
    std::string error;
    if (!parse_read_limits(a, limits, error))
        return usage_error(error);
    auto r = archive::ArchiveReader::open(to_path(a.positional[0]), limits, password_source(a));
    if (!r)
        return fail(r.error());
    if (const auto want = a.value("entry")) {
        const auto& x = r->index();
        for (std::uint64_t i = 0; i < x.entries.size(); ++i)
            if (engine::entry_display_path(x, i) == *want) {
                const engine::ContentMap map(x);
                const auto d = map.details(i);
                out(a.has("json") ? engine::entry_details_to_json(d) + "\n"
                                  : engine::entry_details_to_text(d));
                return exit_success;
            }
        return fail(Error{ErrorCode::not_found, "no entry '" + *want + "' in the archive"});
    }
    const auto s = engine::summarize(*r, a.has("tree"));
    out(a.has("json") ? engine::summary_to_json(s) + "\n" : engine::summary_to_text(s));
    if (!s.decodable)
        return exit_warnings;
    return s.index_warning.empty() ? exit_success : exit_warnings;
}

// ------------------------------------------------------------ archive jobs

// "1:05", or "2:01:05" from an hour on.
std::string clock_text(double seconds) {
    const auto s = static_cast<std::uint64_t>(std::max(0.0, seconds));
    return s < 3600 ? std::format("{}:{:02}", s / 60, s % 60)
                    : std::format("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60);
}

// Progress on stderr: a refreshing line on a terminal, plain lines once per
// second with --progress when stderr is not a terminal, nothing otherwise.
class ProgressPrinter {
public:
    ProgressPrinter(const Args& a, const engine::Progress& p) : p_(p) {
        const bool tty = PACKER_ISATTY(stderr) != 0;
        if (a.has("quiet") || (!tty && !a.has("progress")))
            return;
        tty_ = tty;
        thread_ = start_stop_thread([this](const std::stop_token& st) { loop(st); });
    }
    ~ProgressPrinter() {
        if (!thread_.joinable())
            return;
        thread_.request_stop();
        thread_.join();
        if (tty_)
            err("\r\x1b[K");
    }

private:
    void loop(const std::stop_token& st) {
        const auto period = tty_ ? std::chrono::milliseconds(250) : std::chrono::milliseconds(1000);
        while (!st.stop_requested()) {
            std::this_thread::sleep_for(period);
            if (st.stop_requested())
                break;
            const double total = static_cast<double>(p_.total_bytes.load());
            const double done = static_cast<double>(p_.done_bytes.load());
            const double pct = total > 0 ? 100.0 * done / total : 0.0;
            std::string item = p_.item();
            if (tty_) {
                err("\r\x1b[K" + line_for_terminal(pct, done, total, std::move(item)));
                continue;
            }
            if (item.size() > 48)
                item = "..." + item.substr(item.size() - 45);
            err(std::format("{:<11} {:5.1f}%  {:.1f}/{:.1f} MiB  {}\n",
                            engine::job_phase_name(p_.phase.load()), pct, done / 1048576.0,
                            total / 1048576.0, item));
        }
    }
    // The per cent of the time where the time left is known, else of the bytes; and the time gone, which moves
    // in every part of a job.
    std::string line_for_terminal(double pct, double done, double total, std::string item) {
        const double gone = p_.elapsed_seconds();
        const std::optional<double> left = p_.remaining_seconds();
        if (left)
            pct = gone + *left > 0 ? 100.0 * gone / (gone + *left) : 0.0;
        most_ = std::max(most_, std::min(pct, 100.0));
        std::string line = std::format("{:<11} {:3.0f}%  {:.1f}/{:.1f} MiB  {}{}  ",
                                       engine::job_phase_name(p_.phase.load()), most_, done / 1048576.0,
                                       total / 1048576.0, clock_text(gone),
                                       left ? ", about " + clock_text(*left + 0.5) + " left" : "");
        // One line of a terminal of 80 columns: the end of a longer name, from the start of a character on.
        constexpr std::size_t kColumns = 79;
        if (const std::size_t room = kColumns - std::min(kColumns, line.size()); item.size() > room) {
            std::size_t from = item.size() - (room > 3 ? room - 3 : 0);
            while (from < item.size() && (static_cast<unsigned char>(item[from]) & 0xC0) == 0x80)
                ++from;
            item = room > 3 ? "..." + item.substr(from) : std::string();
        }
        return line + item;
    }
    const engine::Progress& p_;
    double most_ = 0;
    bool tty_ = false;
    StopThread thread_;
};

using engine::method_list;

// Command-line profile overrides. "--set a.b.c=value" goes through the
// profile's JSON form so every key is validated exactly as in a profile file.
Result<config::Profile> apply_overrides(const config::Profile& base, const Args& a) {
    config::Profile p = base;
    if (auto c = a.value("codec")) {
        std::vector<std::int64_t> params;
        if (auto l = a.value("level")) {
            const auto* e = Registry::instance().find(*c);
            if (!e || e->info.params.empty())
                return make_error(ErrorCode::invalid_argument, "codec '" + *c + "' has no level parameter");
            std::int64_t v = 0;
            if (!parse_number(*l, v))
                return make_error(ErrorCode::invalid_argument, "--level needs an integer");
            // The level is the first parameter; the others keep their profile values.
            params = config::effective_params(p, *c);
            if (params.empty())
                params.push_back(v);
            else
                params[0] = v;
        }
        PACKER_TRY_STATUS(config::select_single_codec(p, *c, params));
    } else if (a.value("level")) {
        return make_error(ErrorCode::invalid_argument, "--level requires --codec");
    }
    if (auto t = a.value("threads")) {
        std::uint32_t v = 0;
        if (!parse_number(*t, v))
            return make_error(ErrorCode::invalid_argument, "--threads needs a number");
        p.resources.max_threads = v;
    }
    const auto sets = a.all("set");
    if (sets.empty())
        return p;
    json j = json::parse(config::profile_to_json(p));
    for (const auto& kv : sets) {
        if (!unicode::is_valid_utf8(kv))
            return make_error(ErrorCode::invalid_argument,
                              "--set expects UTF-8 text, got '" + unicode::to_display_utf8(kv) + "'");
        const auto eq = kv.find('=');
        if (eq == std::string::npos || eq == 0)
            return make_error(ErrorCode::invalid_argument, "--set expects key=value, got '" + kv + "'");
        json* node = &j;
        const std::string_view key(kv.data(), eq);
        for (std::size_t pos = 0;;) {
            const auto dot = key.find('.', pos);
            const std::string part(
                key.substr(pos, dot == std::string_view::npos ? std::string_view::npos : dot - pos));
            if (dot == std::string_view::npos) {
                const std::string text = kv.substr(eq + 1);
                json v = json::parse(text, nullptr, false);
                (*node)[part] = v.is_discarded() ? json(text) : v;
                break;
            }
            node = &(*node)[part];
            if (!node->is_object() && !node->is_null())
                return make_error(ErrorCode::invalid_argument, "--set: '" + part + "' is not an object");
            pos = dot + 1;
        }
    }
    PACKER_TRY_ASSIGN(config::ProfileParse parsed, config::parse_profile(j.dump()));
    for (const auto& i : parsed.issues)
        if (i.severity == config::Severity::error)
            return make_error(ErrorCode::invalid_argument, "--set: " + i.path + ": " + i.message);
    // A key the profile parser ignored must not pass silently: every --set key
    // has to be present in the resulting profile.
    const json result = json::parse(config::profile_to_json(parsed.profile));
    for (const auto& kv : sets) {
        const std::string key = kv.substr(0, kv.find('='));
        const json* node = &result;
        for (std::size_t pos = 0; node && pos <= key.size();) {
            const auto dot = key.find('.', pos);
            const std::string part =
                key.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
            node = node->is_object() && node->contains(part) ? &(*node)[part] : nullptr;
            if (dot == std::string::npos)
                break;
            pos = dot + 1;
        }
        if (!node)
            return make_error(ErrorCode::invalid_argument, "--set: '" + key + "' is not a profile setting");
    }
    parsed.profile.builtin = false;
    return std::move(parsed.profile);
}

std::string decision_text(const engine::BlockDecision& d) {
    std::string s =
        std::format("  block {}: {} bytes, lane {}, {}; entropy {:.2f}\n    chosen {} -> {} bytes: {}\n",
                    d.block, d.raw_size, d.lane, d.content.empty() ? "no data" : d.content, d.entropy,
                    d.chosen, d.stored_cost, d.reason);
    for (const auto& c : d.candidates) {
        s += std::format("      {:<10} {}", c.stage, c.method);
        if (c.sample_in)
            s += std::format("  sample {} -> {}", c.sample_in, c.sample_out);
        if (c.stored_cost)
            s += std::format("  {} {}", c.measured ? "stored" : "est.", c.stored_cost);
        if (!c.note.empty())
            s += "  (" + c.note + ")";
        s += "\n";
    }
    return s;
}

// Temporary files a killed earlier run left (crash recovery).
void leftovers_text(const std::vector<fs::Leftover>& v) {
    for (const auto& l : v) {
        if (l.removed)
            err("note: removed the temporary file '" + path_text(l.path) + "' a killed earlier run left\n");
        else
            err("warning: kept the temporary file '" + path_text(l.path) +
                "' a killed earlier run left: " + l.reason + "\n");
    }
}

bool kept_any(const std::vector<fs::Leftover>& v) {
    return std::ranges::any_of(v, [](const fs::Leftover& l) { return !l.removed; });
}

// Every item exclusion rules left out.
std::string excluded_text(const std::vector<fs::ScanExclusion>& v) {
    if (v.empty())
        return {};
    std::string t = std::format("  excluded {} item{}:\n", v.size(), v.size() == 1 ? "" : "s");
    for (const auto& x : v)
        t +=
            std::format("    {}{}  ({})\n", x.path, x.directory ? "/ and everything below it" : "", x.reason);
    return t;
}

int cmd_create(const Args& a) {
    if (a.positional.size() < 2)
        return usage_error("create <archive> <input>...");
    const stdfs::path cfg = config_dir(a);
    std::vector<config::Issue> issues;
    auto base = resolve_profile(a.value("profile").value_or("Balanced"), cfg, issues);
    if (!base)
        return fail_config(base.error());
    if (auto s = inherit_rules(*base, cfg); !s)
        return fail_config(s.error());
    auto prof = apply_overrides(*base, a);
    if (!prof)
        return fail_config(prof.error());
    auto v = config::validate_profile(*prof);
    issues.insert(issues.end(), v.begin(), v.end());
    if (!issues.empty())
        err(config::format_issues(issues));
    if (config::has_errors(issues))
        return exit_usage;

    engine::CreateOptions o;
    o.output = to_path(a.positional[0]);
    for (std::size_t i = 1; i < a.positional.size(); ++i)
        o.inputs.push_back(to_path(a.positional[i]));
    o.profile = std::move(*prof);
    o.overwrite = a.has("overwrite");
    o.deterministic = a.has("deterministic");
    if (a.has("no-verify"))
        o.profile.verification.post_write_archive_verification = false;
    if (auto u = a.value("on-unreadable")) {
        if (*u == "skip")
            o.unreadable = engine::UnreadablePolicy::skip;
        else if (*u == "abort")
            o.unreadable = engine::UnreadablePolicy::abort;
        else
            return usage_error("--on-unreadable must be skip or abort");
    }
    o.scan.capture_security = !a.has("no-security");
    o.scan.capture_ownership = !a.has("no-security");
    o.scan.capture_xattrs = !a.has("no-security");
    o.scan.capture_alt_streams = !a.has("no-alt-streams");
    o.scan.capture_atime = a.has("atime");
    o.scan.exclude = a.all("exclude");
    if (a.has("password-stdin") && !a.has("encrypt"))
        return usage_error("--password-stdin needs --encrypt");
    std::optional<archive::SecretBytes> password;
    if (a.has("encrypt")) {
        if (o.deterministic)
            return usage_error(
                "--encrypt and --deterministic exclude each other: an encrypted archive's key and "
                "salt are random");
        auto p = read_password(a, true);
        if (!p)
            return fail(p.error());
        password = std::move(*p);
        o.encryption = archive::EncryptOptions{password->view()};
    }
    if (auto p = a.value("recovery")) {
        std::string number = *p;
        if (number.ends_with('%'))
            number.pop_back();
        if (!parse_number(number, o.recovery_percent) || o.recovery_percent < archive::kMinRecoveryPercent ||
            o.recovery_percent > archive::kMaxRecoveryPercent)
            return usage_error(std::format("--recovery needs a whole percentage from {} to {}, such as 3%",
                                           archive::kMinRecoveryPercent, archive::kMaxRecoveryPercent));
    }

    engine::Progress progress;
    Result<engine::CreateReport> r = [&] {
        ProgressPrinter pp(a, progress);
        return engine::create_archive(o, progress, interrupt_source().get_token());
    }();
    if (!r)
        return fail(r.error());
    const auto& rep = *r;
    const double ratio =
        rep.input_bytes ? static_cast<double>(rep.archive_bytes) / static_cast<double>(rep.input_bytes) : 0.0;
    if (a.has("json")) {
        out(report(a, engine::create_report_json(rep, o.profile.name)));
    } else {
        leftovers_text(rep.leftovers);
        for (const auto& i : rep.issues)
            err(std::format("warning: {}: {}{}\n", i.path, i.message, i.skipped ? " (skipped)" : ""));
        std::string methods;
        for (const auto& m : rep.methods)
            methods += (methods.empty() ? "" : ", ") + m;
        out(std::format("created {}\n  {} files, {} directories, {} links, {} hard links\n"
                        "  {} bytes -> {} bytes ({:.2f}%) in {:.2f} s\n  {} blocks ({} stored raw): {}\n"
                        "  post-write verification: {}\n",
                        path_text(rep.archive), rep.files, rep.directories, rep.links, rep.hardlinks,
                        rep.input_bytes, rep.archive_bytes, ratio * 100.0, rep.seconds, rep.blocks,
                        rep.stored_blocks, methods, rep.post_write_verified ? "passed" : "not run"));
        if (rep.encryption_overhead_bytes)
            out(std::format(
                "  encrypted: {} bytes of key record and authentication tags, included in the size\n",
                rep.encryption_overhead_bytes));
        if (rep.recovery_bytes)
            out(std::format("  recovery record: {} bytes, included in the size\n", rep.recovery_bytes));
        if (rep.reencoded_files)
            out(std::format("  re-encoded: {} files (content fidelity)\n", rep.reencoded_files));
        out("  objective: " + rep.objective + "\n");
        out(excluded_text(rep.excluded));
        if (!rep.dedup.strategy.empty())
            out(std::format(
                "  deduplication ({}): {} repeated chunks ({} bytes), {} shared streams ({} bytes)\n",
                rep.dedup.strategy, rep.dedup.duplicate_chunks, rep.dedup.duplicate_chunk_bytes,
                rep.dedup.shared_streams, rep.dedup.shared_stream_bytes));
        if (rep.dictionaries.trained || !rep.dictionaries.notes.empty()) {
            if (rep.dictionaries.trained)
                out(std::format("  dictionaries: {} trained, {} stored ({} bytes), read by {} blocks\n",
                                rep.dictionaries.trained, rep.dictionaries.stored,
                                rep.dictionaries.stored_bytes, rep.dictionaries.blocks_using));
            for (const auto& n : rep.dictionaries.notes)
                out("    " + n + "\n");
        }
        if (!rep.deltas.notes.empty()) {
            out(std::format("  deltas: {} similar streams, {} delta-coded ({} bytes), {} read their base\n",
                            rep.deltas.similar, rep.deltas.stored, rep.deltas.stored_bytes,
                            rep.deltas.blocks_using));
            for (const auto& n : rep.deltas.notes)
                out("    " + n + "\n");
        }
        if (!rep.transforms.empty()) {
            std::map<std::string, std::pair<std::size_t, std::size_t>> by; // method -> applied, tried
            for (const auto& t : rep.transforms) {
                auto& [applied, tried] = by[t.method];
                applied += t.applied ? 1 : 0;
                ++tried;
            }
            for (const auto& [m, n] : by)
                out(std::format("  transforms: {} applied to {} of {} streams\n", m, n.first, n.second));
        }
        if (rep.target_ratio)
            out(std::format("  target ratio {:.3f}: {} (achieved {:.3f}; {})\n", *rep.target_ratio,
                            rep.target_met ? "met" : "not met", ratio,
                            o.profile.optimization.target_is_best_effort ? "best effort" : "required"));
        for (const auto& n : rep.notes)
            out("  note: " + n + "\n");
        if (a.has("explain")) {
            for (const auto& t : rep.transforms)
                out(std::format("transform {} on {}{} (depth {}): {}\n", t.method, t.item,
                                t.part.empty() ? "" : " part " + t.part, t.depth, t.note));
            if (!rep.skipped_candidates.empty()) {
                out("skipped candidates:\n");
                if (rep.skipped_candidates.size() > 20) {
                    struct SkipSummary {
                        std::string kind;
                        std::string key;
                        std::string where;
                        std::string reason;
                        std::size_t count = 0;
                    };
                    std::map<std::pair<std::string, std::string>, std::size_t> seen;
                    std::vector<SkipSummary> summaries;
                    for (const auto& s : rep.skipped_candidates) {
                        const std::string key(engine::skipped_method_key(s));
                        auto [it, inserted] = seen.emplace(std::make_pair(s.kind, key), summaries.size());
                        if (inserted) {
                            std::string where;
                            if (s.block)
                                where += std::format(" (block {})", *s.block);
                            if (!s.item.empty())
                                where += " on " + s.item;
                            summaries.push_back({s.kind, key, std::move(where), s.reason, 1});
                        } else {
                            ++summaries[it->second].count;
                        }
                    }
                    for (const auto& sm : summaries) {
                        out(std::format("  {} {}{}: {}{}\n", sm.kind, sm.key, sm.where, sm.reason,
                                        sm.count > 1 ? std::format(" ({} times)", sm.count) : ""));
                    }
                } else {
                    for (const auto& s : rep.skipped_candidates) {
                        std::string where;
                        if (s.block)
                            where += std::format(" (block {})", *s.block);
                        if (!s.item.empty())
                            where += " on " + s.item;
                        out(std::format("  {} {}{}: {}\n", s.kind, s.candidate, where, s.reason));
                    }
                }
            }
            out("decisions:\n");
            for (const auto& d : rep.decisions)
                out(decision_text(d));
        }
    }
    if (!rep.target_met)
        err("warning: the target archive ratio was not met\n");
    return issues.empty() && rep.issues.empty() && rep.skipped_candidates.empty() && rep.target_met &&
                   !kept_any(rep.leftovers)
               ? exit_success
               : exit_warnings;
}

// `packer update`, and `packer delete` when `remove`: an update that takes entries out and looks at no files.
int cmd_update(const Args& a, bool remove) {
    if (a.positional.size() < 2)
        return usage_error(remove ? "delete <archive> <entry>..." : "update <archive> <input>...");
    const stdfs::path cfg = config_dir(a);
    std::vector<config::Issue> issues;
    auto prof = [&]() -> Result<config::Profile> {
        PACKER_TRY_ASSIGN(config::Profile base,
                          resolve_profile(a.value("profile").value_or("Balanced"), cfg, issues));
        PACKER_TRY_STATUS(inherit_rules(base, cfg));
        return apply_overrides(base, a);
    }();
    if (!prof)
        return fail_config(prof.error());
    engine::UpdateOptions o;
    if (a.value("profile")) {
        auto v = config::validate_profile(*prof);
        issues.insert(issues.end(), v.begin(), v.end());
        if (!issues.empty())
            err(config::format_issues(issues));
        if (config::has_errors(issues))
            return exit_usage;
    } else {
        // Only the archive says which profile the options must fit.
        o.archive_profile = [&a](const std::string& builtin) -> Result<config::Profile> {
            PACKER_TRY_ASSIGN(config::Profile own, apply_overrides(*config::find_builtin(builtin), a));
            const auto v = config::validate_profile(own);
            if (!v.empty() && !config::has_errors(v)) // update_archive reports errors
                err(config::format_issues(v));
            return own;
        };
    }
    o.archive = to_path(a.positional[0]);
    if (remove) {
        o.remove = engine::Selection{
            {a.positional.begin() + 1, a.positional.end()}, a.all("exclude"), a.has("literal")};
    } else {
        for (std::size_t i = 1; i < a.positional.size(); ++i)
            o.inputs.push_back(to_path(a.positional[i]));
        o.scan.exclude = a.all("exclude");
    }
    o.profile = std::move(*prof);
    o.check_content = a.has("check-content");
    o.keep_deleted = a.has("keep-deleted");
    o.purge_deleted = a.has("purge-deleted");
    o.dry_run = a.has("dry-run");
    if (auto u = a.value("on-unreadable")) {
        if (*u == "skip")
            o.unreadable = engine::UnreadablePolicy::skip;
        else if (*u == "abort")
            o.unreadable = engine::UnreadablePolicy::abort;
        else
            return usage_error("--on-unreadable must be skip or abort");
    }
    o.scan.capture_security = !a.has("no-security");
    o.scan.capture_ownership = !a.has("no-security");
    o.scan.capture_xattrs = !a.has("no-security");
    o.scan.capture_alt_streams = !a.has("no-alt-streams");
    o.scan.capture_atime = a.has("atime");
    if (auto m = a.value("memory-limit")) {
        std::uint64_t mib = 0;
        if (!parse_number(*m, mib) || mib == 0 || mib > (1ull << 24))
            return usage_error("--memory-limit needs a size in MiB");
        o.limits.max_block_memory = mib << 20;
    }
    std::string lim_err;
    if (!parse_read_limits(a, o.limits, lim_err))
        return usage_error(lim_err);

    std::optional<archive::SecretBytes> password;
    if (a.has("encrypt")) {
        auto p = read_password(a, true);
        if (!p)
            return fail(p.error());
        password = std::move(*p);
        o.encryption = archive::EncryptOptions{password->view()};
        o.password = [&password] { return archive::SecretBytes::copy(password->view()); };
    } else {
        o.password = password_source(a);
    }

    if (auto p = a.value("recovery")) {
        std::string number = *p;
        if (number.ends_with('%'))
            number.pop_back();
        unsigned pct = 0;
        if (!parse_number(number, pct) ||
            (pct != 0 && (pct < archive::kMinRecoveryPercent || pct > archive::kMaxRecoveryPercent)))
            return usage_error(
                std::format("--recovery needs 0 or a whole percentage from {} to {}, such as 3%",
                            archive::kMinRecoveryPercent, archive::kMaxRecoveryPercent));
        o.recovery_percent = pct;
    }

    engine::Progress progress;
    Result<engine::UpdateReport> r = [&] {
        ProgressPrinter pp(a, progress);
        return engine::update_archive(o, progress, interrupt_source().get_token());
    }();
    if (!r)
        return fail(r.error());
    const auto& rep = *r;
    const double ratio =
        rep.input_bytes ? static_cast<double>(rep.archive_bytes) / static_cast<double>(rep.input_bytes) : 0.0;
    if (a.has("json")) {
        out(report(a, engine::update_report_json(rep)));
    } else {
        const std::string profile = rep.profile + (rep.profile_from_archive ? ", the archive's" : "");
        leftovers_text(rep.leftovers);
        for (const auto& i : rep.issues)
            err(std::format("warning: {}: {}{}\n", i.path, i.message, i.skipped ? " (skipped)" : ""));
        std::string counts = remove
                                 ? std::format("  deleted: {}", rep.deleted)
                                 : std::format("  new: {}, changed: {}, moved: {}, deleted: {}, "
                                               "unchanged: {}",
                                               rep.added, rep.changed, rep.moved, rep.deleted, rep.unchanged);
        if (rep.kept_deleted)
            counts += std::format(", kept deleted: {}", rep.kept_deleted);
        if (rep.untouched_files)
            counts += std::format(", untouched: {}", rep.untouched_files);
        if (rep.dry_run) {
            out(std::format("dry run for {} (profile: {})\n{}\n", path_text(rep.archive), profile, counts));
            for (const auto& c : rep.changes) {
                if (c.action == engine::UpdateAction::moved)
                    out(std::format("  moved     {} -> {}\n", c.from_path, c.path));
                else
                    out(std::format("  {:<9} {}\n", engine::update_action_name(c.action), c.path));
            }
            out(std::format("  blocks: {} copied, {} to re-encode{}\n", rep.blocks_copied,
                            rep.blocks_reencoded, rep.rebuilt_fresh ? " (would rebuild from scratch)" : ""));
            if (rep.recovery_percent)
                out(std::format("  recovery record: {}%\n", rep.recovery_percent));
            out(excluded_text(rep.excluded));
            for (const auto& n : rep.notes)
                out("  note: " + n + "\n");
        } else {
            std::string methods;
            for (const auto& m : rep.methods)
                methods += (methods.empty() ? "" : ", ") + m;
            out(std::format("updated {} (profile: {})\n{}\n", path_text(rep.archive), profile, counts));
            out(std::format("  {} files, {} directories, {} links, {} hard links\n"
                            "  {} bytes -> {} bytes ({:.2f}%) in {:.2f} s\n"
                            "  {} blocks ({} copied, {} encoded, {} stored raw): {}\n"
                            "  post-write verification: {}\n",
                            rep.files, rep.directories, rep.links, rep.hardlinks, rep.input_bytes,
                            rep.archive_bytes, ratio * 100.0, rep.seconds, rep.blocks, rep.blocks_copied,
                            rep.blocks_encoded, rep.stored_blocks, methods,
                            rep.post_write_verified ? "passed" : "not run"));
            if (rep.encryption_overhead_bytes)
                out(std::format(
                    "  encrypted: {} bytes of key record and authentication tags, included in the size\n",
                    rep.encryption_overhead_bytes));
            if (rep.recovery_bytes)
                out(std::format("  recovery record ({}%): {} bytes, included in the size\n",
                                rep.recovery_percent, rep.recovery_bytes));
            if (rep.reencoded_files)
                out(std::format("  re-encoded: {} files (content fidelity)\n", rep.reencoded_files));
            out("  objective: " + rep.objective + "\n");
            out(excluded_text(rep.excluded));
            if (!rep.dedup.strategy.empty())
                out(std::format(
                    "  deduplication ({}): {} repeated chunks ({} bytes), {} shared streams ({} bytes)\n",
                    rep.dedup.strategy, rep.dedup.duplicate_chunks, rep.dedup.duplicate_chunk_bytes,
                    rep.dedup.shared_streams, rep.dedup.shared_stream_bytes));
            if (rep.target_ratio)
                out(std::format("  target ratio {:.3f}: {} (achieved {:.3f}; {})\n", *rep.target_ratio,
                                rep.target_met ? "met" : "not met", ratio,
                                o.profile.optimization.target_is_best_effort ? "best effort" : "required"));
            for (const auto& n : rep.notes)
                out("  note: " + n + "\n");
            if (a.has("explain")) {
                for (const auto& t : rep.transforms)
                    out(std::format("transform {} on {}{} (depth {}): {}\n", t.method, t.item,
                                    t.part.empty() ? "" : " part " + t.part, t.depth, t.note));
                out("decisions:\n");
                for (const auto& d : rep.decisions)
                    out(decision_text(d));
            }
        }
    }
    if (!rep.target_met)
        err("warning: the target archive ratio was not met\n");
    return issues.empty() && rep.issues.empty() && rep.skipped_candidates.empty() && rep.target_met &&
                   !kept_any(rep.leftovers)
               ? exit_success
               : exit_warnings;
}

std::string bytes_text(std::uint64_t b) {
    if (b >= (1ull << 30))
        return std::format("{:.2f} GiB", static_cast<double>(b) / (1ull << 30));
    if (b >= (1ull << 20))
        return std::format("{:.2f} MiB", static_cast<double>(b) / (1ull << 20));
    if (b >= 1024)
        return std::format("{:.1f} KiB", static_cast<double>(b) / 1024);
    return std::format("{} B", b);
}

int cmd_analyze(const Args& a) {
    if (a.positional.empty())
        return usage_error("analyze <input>... [--profile <p>]...");
    const stdfs::path cfg = config_dir(a);
    std::vector<config::Issue> issues;
    engine::AnalyzeOptions o;
    std::vector<std::string> refs = a.all("profile");
    if (refs.empty())
        refs.push_back("Balanced");
    for (const auto& ref : refs) {
        auto base = resolve_profile(ref, cfg, issues);
        if (!base)
            return fail_config(base.error());
        if (auto s = inherit_rules(*base, cfg); !s)
            return fail_config(s.error());
        auto prof = apply_overrides(*base, a);
        if (!prof)
            return fail_config(prof.error());
        auto v = config::validate_profile(*prof);
        issues.insert(issues.end(), v.begin(), v.end());
        o.profiles.push_back(std::move(*prof));
    }
    if (!issues.empty())
        err(config::format_issues(issues));
    if (config::has_errors(issues))
        return exit_usage;
    for (const auto& in : a.positional)
        o.inputs.push_back(to_path(in));
    if (auto m = a.value("sample-mib")) {
        std::uint64_t v = 0;
        if (!parse_number(*m, v) || v > (1u << 20))
            return usage_error("--sample-mib needs a number of MiB (0 to 1048576)");
        o.sample_budget = v << 20;
    }
    o.scan.capture_security = !a.has("no-security");
    o.scan.capture_ownership = !a.has("no-security");
    o.scan.capture_xattrs = !a.has("no-security");
    o.scan.capture_alt_streams = !a.has("no-alt-streams");
    o.scan.capture_atime = a.has("atime");
    o.scan.exclude = a.all("exclude");

    engine::Progress progress;
    Result<engine::AnalysisReport> r = [&] {
        ProgressPrinter pp(a, progress);
        return engine::analyze_inputs(o, progress, interrupt_source().get_token());
    }();
    if (!r)
        return fail(r.error());
    const auto& rep = *r;
    if (a.has("json")) {
        out(report(a, engine::analysis_report_json(rep, a.has("files"))));
    } else {
        for (const auto& i : rep.issues)
            err("warning: " + i + "\n");
        out(std::format("analyzed {} files, {} directories, {} hard links: {} in {:.2f} s\n", rep.files,
                        rep.directories, rep.hardlinks, bytes_text(rep.bytes), rep.seconds));
        out(excluded_text(rep.excluded));
        out("formats (by bytes):\n");
        for (const auto& f : rep.formats) {
            out(std::format("  {:<14} {:>7} files {:>11}  entropy {:.2f}  compressibility {:<6}  {}\n",
                            f.format, f.files, bytes_text(f.bytes), f.entropy, f.compressibility,
                            f.description));
            for (const auto& t : f.transforms)
                out("      transform: " + t + "\n");
        }
        out("size distribution:\n");
        for (const auto& b : rep.size_distribution)
            if (b.files)
                out(std::format("  {:<18} {:>7} files {:>11}\n", b.range, b.files, bytes_text(b.bytes)));
        out(std::format("potential duplicates: {} groups, {} would be stored again without deduplication\n",
                        rep.duplicates.size(), bytes_text(rep.duplicate_bytes)));
        for (std::size_t i = 0; i < rep.duplicates.size() && i < 10; ++i) {
            const auto& d = rep.duplicates[i];
            std::string paths;
            for (std::size_t k = 0; k < d.paths.size() && k < 4; ++k)
                paths += (k ? ", " : "") + d.paths[k];
            if (d.paths.size() > 4)
                paths += std::format(", {} more", d.paths.size() - 4);
            out(std::format("  {} x {} ({}): {}\n", d.paths.size(), bytes_text(d.size),
                            d.exact ? "identical content" : "same size, head, and tail", paths));
        }
        if (rep.duplicates.size() > 10)
            out(std::format("  {} more groups\n", rep.duplicates.size() - 10));
        out("estimates (not guarantees):\n");
        out(std::format("  {:<16} {:>11} {:>25} {:>7} {:>10} {:>10} {:>10} {:>11}\n", "profile", "expected",
                        "range", "ratio", "confidence", "compress", "extract", "peak memory"));
        for (const auto& e : rep.estimates) {
            const double ratio =
                e.input_bytes ? static_cast<double>(e.size_expected) / static_cast<double>(e.input_bytes)
                              : 0.0;
            out(std::format("  {:<16} {:>11} {:>25} {:>6.1f}% {:>10} {:>9.2f}s {:>9.2f}s {:>11}\n", e.profile,
                            bytes_text(e.size_expected),
                            bytes_text(e.size_low) + " - " + bytes_text(e.size_high), ratio * 100.0,
                            e.confidence, e.compress_seconds, e.extract_seconds, bytes_text(e.peak_memory)));
        }
        for (const auto& e : rep.estimates) {
            out(std::format("{}:\n  objective: {}\n  codecs: ", e.profile, e.objective));
            for (std::size_t i = 0; i < e.codecs.size(); ++i)
                out((i ? ", " : "") + e.codecs[i]);
            out(std::format("\n  size: {}\n  time: {}\n  temporary storage: up to {}; largest decoder memory "
                            "per block: {}\n",
                            e.basis, e.time_basis, bytes_text(e.temp_storage),
                            bytes_text(e.max_decode_memory)));
            for (const auto& l : e.lanes)
                out(std::format("  lane {}: {} -> ratio {:.3f} ({:.3f}-{:.3f}), {}\n", l.lane,
                                bytes_text(l.bytes), l.ratio, l.ratio_low, l.ratio_high,
                                l.exact ? std::format("every block compressed ({} blocks)", l.samples)
                                : l.measured
                                    ? std::format("{} samples of {} ({})", l.samples,
                                                  bytes_text(l.sample_block), bytes_text(l.sampled_bytes))
                                    : std::string("format heuristic")));
            for (const auto& [m, b] : e.methods)
                out(std::format("  chosen on samples: {} ({})\n", m, bytes_text(b)));
            if (e.target)
                out("  target archive ratio: " + *e.target + "\n");
            if (a.has("explain")) {
                out("  sample decisions:\n");
                for (const auto& d : e.sample_decisions)
                    out(decision_text(d));
            }
        }
        if (a.has("files")) {
            out("files:\n");
            for (const auto& f : rep.records) {
                const auto& c = f.classification;
                out(std::format("  {}  {}  {} [{}; {}; entropy {:.2f}]{}\n", f.path, bytes_text(f.size),
                                c.format, analysis::category_name(c.category),
                                analysis::confidence_name(c.confidence), c.entropy,
                                c.extension_mismatch ? " (extension mismatch)" : ""));
            }
        }
    }
    return issues.empty() && rep.issues.empty() ? exit_success : exit_warnings;
}

int cmd_selftest(const Args& a) {
    engine::Progress progress;
    const engine::SelftestReport rep = [&] {
        ProgressPrinter pp(a, progress);
        return engine::run_selftest(progress, interrupt_source().get_token());
    }();
    if (a.has("json")) {
        out(engine::selftest_report_json(rep));
    } else {
        for (const auto& c : rep.checks)
            out(std::format("{:<7} {:<13} {}{}\n",
                            c.skipped  ? "SKIP"
                            : c.passed ? "PASS"
                                       : "FAIL",
                            c.group, c.name, c.detail.empty() ? "" : "  (" + c.detail + ")"));
        out(std::format("self-test: {} passed, {} failed, {} skipped in {:.2f} s\n", rep.passed, rep.failed,
                        rep.skipped, rep.seconds));
    }
    if (rep.cancelled || interrupt_source().stop_requested())
        return exit_resource;
    return rep.ok() ? exit_success : exit_verification;
}

template <class E>
bool pick(const Args& a, const std::string& opt,
          std::initializer_list<std::pair<std::string_view, E>> choices, E& value, std::string& error) {
    auto v = a.value(opt);
    if (!v)
        return true;
    for (const auto& [name, val] : choices)
        if (*v == name) {
            value = val;
            return true;
        }
    error = "invalid value '" + *v + "' for --" + opt;
    return false;
}

int cmd_extract(const Args& a) {
    if (a.positional.empty())
        return usage_error("extract <archive> [entry or pattern...] [--output <dir>]");
    engine::ExtractOptions o;
    o.archive = to_path(a.positional[0]);
    o.select.assign(a.positional.begin() + 1, a.positional.end());
    o.exclude = a.all("exclude");
    o.literal = a.has("literal");
    std::error_code ec;
    const auto out_opt = a.value("output");
    o.destination = out_opt ? to_path(*out_opt) : stdfs::current_path(ec);
    using engine::ExistingPolicy, engine::NamePolicy, engine::CollisionPolicy, engine::LinkPolicy;
    if (a.has("overwrite"))
        o.existing = ExistingPolicy::overwrite;
    std::string error;
    if (!pick<ExistingPolicy>(a, "existing",
                              {{"fail", ExistingPolicy::fail},
                               {"skip", ExistingPolicy::skip},
                               {"overwrite", ExistingPolicy::overwrite},
                               {"resume", ExistingPolicy::resume}},
                              o.existing, error) ||
        !pick<NamePolicy>(a, "names", {{"reject", NamePolicy::reject}, {"map", NamePolicy::map}}, o.names,
                          error) ||
        !pick<CollisionPolicy>(a, "collisions",
                               {{"reject", CollisionPolicy::reject}, {"rename", CollisionPolicy::rename}},
                               o.collisions, error) ||
        !pick<LinkPolicy>(a, "links", {{"skip", LinkPolicy::skip}, {"restore", LinkPolicy::restore}}, o.links,
                          error))
        return usage_error(error);
    o.metadata.timestamps = !a.has("no-timestamps");
    o.metadata.attributes = !a.has("no-attributes");
    o.metadata.security = a.has("restore-security");
    o.metadata.special_bits = a.has("restore-special-bits");
    o.alt_streams = !a.has("no-alt-streams");
    o.continue_on_error = a.has("continue-on-error");
    o.dry_run = a.has("dry-run");
    o.durable = a.has("sync");
    o.check_free_space = !a.has("no-space-check");
    if (auto m = a.value("max-output")) {
        std::uint64_t mib = 0;
        if (!parse_number(*m, mib) || mib == 0 || mib > (1ull << 40))
            return usage_error("--max-output needs a size in MiB");
        o.max_output_bytes = mib << 20;
    }
    if (auto m = a.value("memory-limit")) {
        std::uint64_t mib = 0;
        if (!parse_number(*m, mib) || mib == 0 || mib > (1ull << 24))
            return usage_error("--memory-limit needs a size in MiB");
        o.limits.max_block_memory = mib << 20;
    }
    if (!parse_read_limits(a, o.limits, error))
        return usage_error(error);
    if (auto t = a.value("threads"); t && !parse_number(*t, o.threads))
        return usage_error("--threads needs a number");
    o.password = password_source(a);
    engine::Progress progress;
    Result<engine::ExtractReport> r = [&] {
        ProgressPrinter pp(a, progress);
        o.last_job = true;
        return engine::extract_archive(o, progress, interrupt_source().get_token());
    }();
    if (!r)
        return fail(r.error());
    const auto& rep = *r;
    if (a.has("json")) {
        out(report(a, engine::extract_report_json(rep, o.archive, a.has("items"))));
    } else {
        if (!rep.index_warning.empty())
            err("warning: " + rep.index_warning + "\n");
        leftovers_text(rep.leftovers);
        if (a.has("items"))
            for (const auto& x : rep.items)
                out(std::format("{:<25} {}\n", engine::item_outcome_name(x.outcome), x.path));
        for (const auto& i : rep.warnings)
            err(std::format("warning: {}: {}\n", i.path, i.message));
        for (const auto& i : rep.failures)
            err(std::format("error: {}: {}\n", i.path, i.message));
        if (rep.stopped_early)
            err("stopped at the first failure (use --continue-on-error to continue past failures)\n");
        if (rep.dry_run)
            out(std::format("{} bytes would be written\n", rep.planned_bytes));
        using engine::ItemOutcome;
        const auto not_reached = rep.count(ItemOutcome::not_reached);
        out(std::format(
            "{} {}\n  {} files, {} directories, {} links, {} hard links, {} alternate streams\n"
            "  {} bytes written, {:.2f} s\n  items: {} restored, {} restored with differences, {} skipped, "
            "{} failed{}\n{}",
            rep.dry_run ? "dry run for" : "extracted to", path_text(rep.destination), rep.files,
            rep.directories, rep.links, rep.hardlinks, rep.alt_streams, rep.bytes_written, rep.seconds,
            rep.count(ItemOutcome::restored), rep.count(ItemOutcome::differs),
            rep.count(ItemOutcome::skipped), rep.count(ItemOutcome::failed),
            not_reached ? std::format(", {} not reached", not_reached) : "",
            rep.resumed ? std::format("  {} files already in place were kept (resume)\n", rep.resumed) : ""));
        if (rep.reencoded)
            out(std::format("  re-encoded: {} files (content fidelity)\n", rep.reencoded));
    }
    if (!rep.ok())
        return rep.digest_failure ? exit_verification : rep.resource_failure ? exit_resource : exit_input;
    return rep.warnings.empty() && rep.index_warning.empty() && !kept_any(rep.leftovers) ? exit_success
                                                                                         : exit_warnings;
}

std::string time_text(const std::optional<std::int64_t>& ns) {
    if (!ns)
        return "-";
    const auto tp = std::chrono::sys_time<std::chrono::seconds>(
        std::chrono::floor<std::chrono::seconds>(std::chrono::nanoseconds(*ns)));
    return std::format("{:%Y-%m-%d %H:%M:%S}", tp);
}

int cmd_list(const Args& a) {
    if (a.positional.empty())
        return usage_error("list <archive> [entry or pattern...]");
    archive::ReadLimits limits;
    std::string error;
    if (!parse_read_limits(a, limits, error))
        return usage_error(error);
    auto r = archive::ArchiveReader::open(to_path(a.positional[0]), limits, password_source(a));
    if (!r)
        return fail(r.error());
    const auto& x = r->index();
    const auto chosen = engine::choose_entries(
        x, {{a.positional.begin() + 1, a.positional.end()}, a.all("exclude"), a.has("literal")});
    if (!chosen)
        return fail(chosen.error());
    const engine::ContentMap map(x);
    static constexpr std::string_view type_names[] = {"file", "dir", "symlink", "hardlink", "special"};
    std::array<std::uint64_t, std::size(type_names)> count{};
    std::uint64_t bytes = 0, packed = 0;
    json arr = json::array();
    std::string text = std::format("{:<8} {:>14} {:>14} {:<12} {:<19} {}\n", "type", "size", "packed share",
                                   "method", "modified", "name");
    for (std::size_t i = 0; i < x.entries.size(); ++i) {
        if (!(*chosen)[i])
            continue;
        const auto& e = x.entries[i];
        const std::string path = engine::entry_display_path(x, i);
        const auto type = type_names[static_cast<std::size_t>(e.type)];
        ++count[static_cast<std::size_t>(e.type)];
        bytes += e.size;
        packed += map.attributed(i);
        if (a.has("json")) {
            json j = {{"path", path},
                      {"type", type},
                      {"size", e.size},
                      {"packed_bytes", map.attributed(i)},
                      {"method", map.codecs(i)}};
            if (e.meta.mtime_ns)
                j["mtime_ns"] = *e.meta.mtime_ns;
            if (e.type == archive::EntryType::file)
                j["blake3"] = to_hex(e.digest);
            if (!e.meta.sparse_data_ranges.empty()) {
                json s = json::array();
                for (const auto& [off, len] : e.meta.sparse_data_ranges)
                    s.push_back({off, len});
                j["sparse_data_ranges"] = s;
            }
            if (const auto& o = e.meta.content_origin)
                j["content_origin"] = {{"kind", o->kind}, {"size", o->size}, {"blake3", to_hex(o->digest)}};
            if (e.type == archive::EntryType::symlink)
                j["target"] = unicode::to_display_utf8(e.link_target);
            if (e.type == archive::EntryType::hardlink)
                j["link_to"] = engine::entry_display_path(x, e.hardlink_target);
            if (!e.meta.alt_streams.empty()) {
                json s = json::array();
                for (const auto& as : e.meta.alt_streams)
                    s.push_back({{"name", unicode::to_display_utf8(as.name)}, {"size", as.size}});
                j["alt_streams"] = s;
            }
            arr.push_back(std::move(j));
        } else {
            std::string extra;
            if (e.type == archive::EntryType::symlink)
                extra = " -> " + unicode::to_display_utf8(e.link_target);
            if (e.type == archive::EntryType::hardlink)
                extra = " => " + engine::entry_display_path(x, e.hardlink_target);
            if (const auto& o = e.meta.content_origin)
                extra += std::format("  (re-encoded from {} bytes)", o->size);
            text += std::format("{:<8} {:>14} {:>14} {:<12} {:<19} {}{}{}\n", type, e.size, map.attributed(i),
                                map.codecs(i), time_text(e.meta.mtime_ns), path,
                                e.type == archive::EntryType::directory ? "/" : "", extra);
        }
    }
    if (a.has("json")) {
        out(arr.dump(2) + "\n");
    } else {
        text += std::format("total: {} files, {} folders, {} links, {} bytes, packed {} bytes{}\n", count[0],
                            count[1], count[2] + count[3], bytes, packed,
                            bytes ? std::format(" ({:.1f}%)", 100.0 * static_cast<double>(packed) /
                                                                  static_cast<double>(bytes))
                                  : "");
        if (const auto rest = map.unattributed(); rest != 0 && a.positional.size() == 1 && !a.has("exclude"))
            text += std::format("       {} bytes more in blocks that no entry reads by itself (dictionaries, "
                                "and what updates left behind)\n",
                                rest);
        out(text);
    }
    return r->index_warning().empty() ? exit_success : exit_warnings;
}

int cmd_verify(const Args& a) {
    if (a.positional.size() != 1)
        return usage_error("verify needs exactly one archive");
    engine::VerifyOptions o;
    o.structure_only = a.has("structure");
    std::string error;
    if (!parse_read_limits(a, o.limits, error))
        return usage_error(error);
    if (auto t = a.value("threads"); t && !parse_number(*t, o.threads))
        return usage_error("--threads needs a number");
    o.password = password_source(a);
    engine::Progress progress;
    Result<engine::VerifyReport> r = [&] {
        ProgressPrinter pp(a, progress);
        return engine::verify_archive(to_path(a.positional[0]), o, progress, interrupt_source().get_token());
    }();
    if (!r)
        return fail(r.error());
    const auto& rep = *r;
    if (a.has("json")) {
        out(report(a, engine::verify_report_json(rep, o.structure_only)));
    } else {
        if (!rep.index_warning.empty())
            err("warning: " + rep.index_warning + "\n");
        if (!rep.recovery_warning.empty())
            err("warning: " + rep.recovery_warning + "\n");
        if (!rep.missing_methods.empty())
            err("error: this build cannot decode: " + method_list(rep.missing_methods) + "\n");
        for (const auto& p : rep.problems)
            err(std::format("error: {}: {}\n", p.path, p.message));
        out(std::format("{} verification {}: {} entries, {} blocks, {} bytes checked in {:.2f} s\n",
                        o.structure_only ? "structure" : "full", rep.ok() ? "passed" : "FAILED",
                        rep.entries_checked, rep.blocks_checked, rep.bytes_checked, rep.seconds));
    }
    if (!rep.missing_methods.empty())
        return exit_input;
    if (!rep.problems.empty())
        return exit_verification;
    return rep.index_warning.empty() && rep.recovery_warning.empty() ? exit_success : exit_warnings;
}

int cmd_repair(const Args& a) {
    if (a.positional.size() != 1)
        return usage_error("repair needs exactly one archive");
    engine::RepairOptions o;
    o.archive = to_path(a.positional[0]);
    if (auto f = a.value("output"))
        o.output = to_path(*f);
    o.overwrite = a.has("overwrite");
    o.dry_run = a.has("dry-run");
    if (auto t = a.value("threads"); t && !parse_number(*t, o.threads))
        return usage_error("--threads needs a number");
    engine::Progress progress;
    Result<engine::RepairReport> r = [&] {
        ProgressPrinter pp(a, progress);
        return engine::repair_archive(o, progress, interrupt_source().get_token());
    }();
    if (!r)
        return fail(r.error());
    const auto& rep = *r;
    if (a.has("json")) {
        out(engine::repair_report_json(rep, o.dry_run));
    } else {
        out(std::format("damaged: {} of {} sectors of the archive, {} of the {} that repair it, {} with "
                        "checksums{}\n",
                        rep.damaged_data, rep.data_sectors, rep.damaged_parity, rep.parity_sectors,
                        rep.damaged_controls, rep.end_damaged ? "; the end of the file" : ""));
        if (!rep.unrepairable.empty())
            err("error: cannot be repaired: " + rep.unrepairable +
                "; 'salvage' restores the files that are intact\n");
        else if (!rep.damaged())
            out("nothing to repair\n");
        else if (rep.written)
            out(std::format(
                "repaired: {} ({} bytes, identical to the archive as it was created) in {:.2f} s\n",
                path_text(rep.output), rep.archive_bytes, rep.seconds));
        else
            out("can be repaired (dry run: nothing was written)\n");
    }
    if (!rep.unrepairable.empty())
        return exit_verification;
    return rep.damaged() && !rep.written ? exit_warnings : exit_success;
}

int cmd_salvage(const Args& a) {
    if (a.positional.size() != 1)
        return usage_error("salvage needs exactly one archive");
    engine::SalvageOptions o;
    o.archive = to_path(a.positional[0]);
    if (auto d = a.value("output"))
        o.destination = to_path(*d);
    o.overwrite = a.has("overwrite");
    o.dry_run = a.has("dry-run");
    o.check_free_space = !a.has("no-space-check");
    std::string error;
    if (!pick<bool>(a, "links", {{"skip", false}, {"restore", true}}, o.restore_links, error))
        return usage_error(error);
    if (auto m = a.value("max-output")) {
        std::uint64_t mib = 0;
        if (!parse_number(*m, mib) || mib == 0 || mib > (1ull << 40))
            return usage_error("--max-output needs a size in MiB");
        o.max_output_bytes = mib << 20;
    }
    if (auto m = a.value("memory-limit")) {
        std::uint64_t mib = 0;
        if (!parse_number(*m, mib) || mib == 0 || mib > (1ull << 24))
            return usage_error("--memory-limit needs a size in MiB");
        o.limits.max_block_memory = mib << 20;
    }
    if (!parse_read_limits(a, o.limits, error))
        return usage_error(error);
    o.password = password_source(a);
    engine::Progress progress;
    Result<engine::SalvageReport> r = [&] {
        ProgressPrinter pp(a, progress);
        return engine::salvage_archive(o, progress, interrupt_source().get_token());
    }();
    if (!r)
        return fail(r.error());
    const auto& rep = *r;
    if (a.has("json")) {
        json j;
        j["archive"] = fs::os::display(rep.archive);
        j["destination"] = fs::os::display(rep.destination);
        j["archive_bytes"] = rep.archive_bytes;
        j["dry_run"] = rep.dry_run;
        j["header_ok"] = rep.header_ok;
        j["trailer_ok"] = rep.trailer_ok;
        j["seed_known"] = rep.seed_known;
        j["encrypted"] = rep.encrypted;
        j["index_recovered"] = rep.index_recovered;
        j["index_source"] = rep.index_source;
        j["directories"] = rep.directories;
        j["links"] = rep.links;
        j["bytes_written"] = rep.bytes_written;
        j["raw_blocks_written"] = rep.raw_blocks_written;
        j["seconds"] = rep.seconds;
        j["notes"] = rep.notes;
        j["warnings"] = rep.warnings;
        json ib = json::array();
        for (const auto& b : rep.intact_blocks)
            ib.push_back({{"offset", b.offset},
                          {"block_id", b.block_id},
                          {"stored_size", b.stored_size},
                          {"raw_size", b.raw_size},
                          {"form", b.form},
                          {"output_name", b.output_name}});
        j["intact_blocks"] = std::move(ib);
        json db = json::array();
        for (const auto& b : rep.damaged_blocks)
            db.push_back({{"offset", b.offset}, {"block_id", b.block_id}, {"reason", b.reason}});
        j["damaged_blocks"] = std::move(db);
        json rf = json::array();
        for (const auto& f : rep.restored_files)
            rf.push_back({{"path", f.path}, {"size", f.size}});
        j["restored_files"] = std::move(rf);
        json lf = json::array();
        for (const auto& f : rep.lost_files)
            lf.push_back({{"path", f.path},
                          {"size", f.size},
                          {"missing_blocks", f.missing_blocks},
                          {"reason", f.reason}});
        j["lost_files"] = std::move(lf);
        out(j.dump(2) + "\n");
    } else {
        for (const auto& w : rep.warnings)
            err("warning: " + w + "\n");
        for (const auto& n : rep.notes)
            out("note: " + n + "\n");
        for (const auto& f : rep.lost_files) {
            std::string blks;
            for (const auto b : f.missing_blocks)
                blks += (blks.empty() ? "" : ",") + std::to_string(b);
            err(std::format("lost: {} ({} bytes){}: {}\n", f.path, f.size,
                            blks.empty() ? "" : " [blocks " + blks + "]", f.reason));
        }
        out(std::format(
            "salvage{}: index={}, {} intact blocks, {} damaged blocks, {} restored files, {} lost "
            "files, {} raw blocks written, {} bytes in {:.2f} s\n",
            rep.dry_run ? " (dry run)" : "", rep.index_source, rep.intact_blocks.size(),
            rep.damaged_blocks.size(), rep.restored_files.size(), rep.lost_files.size(),
            rep.raw_blocks_written, rep.bytes_written, rep.seconds));
    }
    if (rep.fully_intact())
        return exit_success;
    if (rep.index_recovered || !rep.intact_blocks.empty())
        return exit_warnings;
    return exit_input;
}

// Rule tester: which format rules apply to each path and why.
int cmd_rules(const Args& a) {
    if (a.positional.empty())
        return usage_error("rules <path>... [--profile <p>]");
    const stdfs::path cfg = config_dir(a);
    std::vector<config::Issue> issues;
    auto base = resolve_profile(a.value("profile").value_or("Balanced"), cfg, issues);
    if (!base)
        return fail_config(base.error());
    if (auto s = inherit_rules(*base, cfg); !s)
        return fail_config(s.error());
    auto prof = apply_overrides(*base, a);
    if (!prof)
        return fail_config(prof.error());
    auto v = config::validate_profile(*prof);
    issues.insert(issues.end(), v.begin(), v.end());
    if (!issues.empty())
        err(config::format_issues(issues));
    if (config::has_errors(issues))
        return exit_usage;
    const config::Profile& p = *prof;
    json all = json::array();
    std::string text;
    for (const auto& arg : a.positional) {
        const stdfs::path fp = to_path(arg);
        // The path in the archive: as typed when relative, else the name.
        std::string path = engine::path_text(fp.is_absolute() ? fp.filename() : fp.lexically_normal());
        std::replace(path.begin(), path.end(), '\\', '/');
        while (path.size() > 1 && path.back() == '/')
            path.pop_back();
        std::error_code ec;
        const auto st = stdfs::status(fp, ec);
        const bool found = !ec && stdfs::exists(st);
        const bool dir = found && stdfs::is_directory(st);
        std::optional<analysis::Classification> c;
        if (found && stdfs::is_regular_file(st)) {
            std::ifstream f(fp, std::ios::binary);
            Bytes head(analysis::kBase64HeadBytes);
            f.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size()));
            head.resize(static_cast<std::size_t>(f.gcount()));
            c = analysis::classify(head, stdfs::file_size(fp, ec), path);
        }
        const engine::PolicySubject subject{path, c ? &*c : nullptr, dir};
        const engine::Policy pol = engine::resolve_policy(p, subject);
        json matches = json::array();
        for (const auto& m : pol.matches) {
            const auto& r = p.format_rules[m.rule];
            json o = {{"rule", m.rule + 1},
                      {"pattern", r.pattern},
                      {"action", r.action},
                      {"priority", r.priority},
                      {"aspect", engine::aspect_name(m.aspect)},
                      {"applies", !m.shadowed_by}};
            if (m.shadowed_by)
                o["overridden_by"] = *m.shadowed_by + 1;
            if (!r.inherited_from.empty())
                o["inherited_from"] = r.inherited_from;
            matches.push_back(std::move(o));
        }
        json e = {{"path", path},
                  {"found", found},
                  {"directory", dir},
                  {"matches", std::move(matches)},
                  {"excluded", pol.excluded(p)}};
        std::string kind = dir      ? "directory"
                           : !found ? "not found: name, path, and directory rules only"
                                    : "";
        if (c) {
            e["detected"] = {{"format", c->format},
                             {"category", analysis::category_name(c->category)},
                             {"group", analysis::content_group(*c)},
                             {"mime", c->mime}};
            kind = c->format + ", " + std::string(analysis::category_name(c->category)) + ", " + c->mime;
        }
        if (!pol.excluded(p)) {
            const std::string m = pol.forced_method(p);
            e["method"] = m.empty() ? "auto" : m;
            if (const auto d = pol.depth_limit(p))
                e["depth_limit"] = *d;
            e["solid_group"] = pol.solid_group(p);
            if (c)
                e["lane"] = engine::route_for(p, *c, path).lane;
        }
        text += std::format("{}{} ({})\n", path, dir ? "/" : "", kind);
        for (const auto& line : engine::explain_policy(p, subject, pol))
            text += "  " + line + "\n";
        if (c && !pol.excluded(p))
            text += "  lane: " + engine::route_for(p, *c, path).lane + "\n";
        all.push_back(std::move(e));
    }
    out(a.has("json") ? json({{"profile", p.name}, {"items", std::move(all)}}).dump(2) + "\n" : text);
    return issues.empty() ? exit_success : exit_warnings;
}

std::vector<std::string> split_list(const std::string& s) {
    std::vector<std::string> v;
    for (std::size_t pos = 0; pos <= s.size();) {
        const auto comma = s.find(',', pos);
        std::string item = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        if (!item.empty())
            v.push_back(std::move(item));
        if (comma == std::string::npos)
            break;
        pos = comma + 1;
    }
    return v;
}

int cmd_bench(const Args& a) {
    if (a.positional.empty())
        return usage_error("bench <input>... [--codec <key[:param=value]...>]... [--compare-profile <p>]... "
                           "[--ablate <features>|all] [--repeat <n>]");
    const stdfs::path cfg = config_dir(a);
    std::vector<config::Issue> issues;
    auto base = resolve_profile(a.value("profile").value_or("Balanced"), cfg, issues);
    if (!base)
        return fail_config(base.error());
    if (auto st = inherit_rules(*base, cfg); !st)
        return fail_config(st.error());
    // Here --codec names candidates; the base profile takes --set and --threads.
    Args base_args = a;
    base_args.values.erase("codec");
    auto prof = apply_overrides(*base, base_args);
    if (!prof)
        return fail_config(prof.error());
    auto v = config::validate_profile(*prof);
    issues.insert(issues.end(), v.begin(), v.end());
    if (config::has_errors(issues)) {
        err(config::format_issues(issues));
        return exit_usage;
    }

    engine::BenchOptions o;
    std::vector<std::string> skipped;
    for (const auto& spec : a.all("codec")) {
        auto c = engine::codec_candidate(*prof, spec);
        if (!c)
            return usage_error(c.error().message);
        o.candidates.push_back(std::move(*c));
    }
    for (const auto& ref : a.all("compare-profile")) {
        auto p = resolve_profile(ref, cfg, issues);
        if (!p)
            return fail_config(p.error());
        if (auto st = inherit_rules(*p, cfg); !st)
            return fail_config(st.error());
        auto pv = config::validate_profile(*p);
        issues.insert(issues.end(), pv.begin(), pv.end());
        if (config::has_errors(issues)) {
            err(config::format_issues(issues));
            return exit_usage;
        }
        o.candidates.push_back(engine::profile_candidate(*p));
    }
    if (!issues.empty())
        err(config::format_issues(issues));
    if (auto ab = a.value("ablate")) {
        std::vector<std::string> features = split_list(*ab);
        if (features.size() == 1 && features[0] == "all")
            features.assign(engine::kAblationFeatures.begin(), engine::kAblationFeatures.end());
        auto ab_candidates = engine::ablation_candidates(*prof, features, skipped);
        if (!ab_candidates)
            return usage_error(ab_candidates.error().message);
        for (auto& c : *ab_candidates)
            o.candidates.push_back(std::move(c));
    }
    if (o.candidates.empty())
        o.candidates = engine::default_codec_candidates(*prof, skipped);
    if (auto r = a.value("repeat")) {
        if (!parse_number(*r, o.repetitions) || o.repetitions < 1 ||
            o.repetitions > engine::kMaxBenchRepetitions)
            return usage_error(
                std::format("--repeat needs a number from 1 to {}", engine::kMaxBenchRepetitions));
    }
    if (auto t = a.value("threads"); t && !parse_number(*t, o.threads))
        return usage_error("--threads needs a number");
    if (auto w = a.value("work-dir"))
        o.work_dir = to_path(*w);
    o.deterministic = a.has("deterministic");
    const std::string sort = a.value("sort").value_or("size");
    if (sort != "size" && sort != "compress" && sort != "extract" && sort != "memory" && sort != "name" &&
        sort != "none")
        return usage_error("--sort needs size, compress, extract, memory, name, or none");
    std::optional<stdfs::path> csv;
    if (auto c = a.value("csv")) {
        csv = to_path(*c);
        std::error_code ec;
        if (stdfs::exists(*csv, ec) && !a.has("overwrite"))
            return fail(
                Error(ErrorCode::already_exists, "'" + path_text(*csv) + "' exists (use --overwrite)"));
    }
    for (const auto& in : a.positional)
        o.inputs.push_back(to_path(in));

    engine::Progress progress;
    Result<engine::BenchReport> r = [&] {
        ProgressPrinter pp(a, progress);
        return engine::run_benchmark(o, progress, interrupt_source().get_token());
    }();
    if (!r)
        return fail(r.error());
    auto& rep = *r;
    rep.notes.insert(rep.notes.begin(), skipped.begin(), skipped.end());
    auto key = [&](const engine::BenchResult& x) {
        if (sort == "compress")
            return x.compress_seconds.mean;
        if (sort == "extract")
            return x.extract_seconds.mean;
        if (sort == "memory")
            return std::max(x.compress_memory.max, x.extract_memory.max);
        return x.archive_bytes.mean;
    };
    if (sort == "name")
        std::stable_sort(rep.results.begin(), rep.results.end(),
                         [](const auto& x, const auto& y) { return x.label < y.label; });
    else if (sort != "none")
        std::stable_sort(rep.results.begin(), rep.results.end(), [&](const auto& x, const auto& y) {
            if (x.error.empty() != y.error.empty())
                return x.error.empty();
            return key(x) < key(y);
        });
    if (csv) {
        std::ofstream f(*csv, std::ios::binary | std::ios::trunc);
        const std::string text = engine::bench_report_csv(rep);
        if (!f || !f.write(text.data(), static_cast<std::streamsize>(text.size())))
            return fail(Error(ErrorCode::io, "cannot write '" + path_text(*csv) + "'"));
    }
    bool failed_round_trip = false, failed_candidate = false;
    for (const auto& x : rep.results) {
        failed_candidate |= !x.error.empty();
        failed_round_trip |= x.error.empty() && !x.round_trip_ok;
    }
    if (a.has("json")) {
        out(report(a, engine::bench_report_json(rep, a.has("settings"))));
    } else {
        const auto& sys = rep.environment.system;
        out(std::format("benchmark: {} files, {}, {} run{} per candidate, {:.1f} s\n", rep.files,
                        bytes_text(rep.input_bytes), rep.repetitions, rep.repetitions == 1 ? "" : "s",
                        rep.seconds));
        std::string features;
        for (const auto& f : sys.cpu_features)
            features += (features.empty() ? "" : " ") + f;
        out(std::format(
            "system: {}, {} logical processors, {} memory, {}\nprocessor features: {}\nbuild: {}\n",
            sys.processor, sys.logical_processors, bytes_text(sys.memory_bytes), sys.os,
            features.empty() ? "-" : features, rep.environment.build));
        std::size_t w = 9;
        for (const auto& x : rep.results)
            w = std::max(w, x.label.size());
        out(std::format("{:<{}} {:>11} {:>7} {:>10} {:>19} {:>10} {:>19} {:>10} {:>11} {}\n", "candidate", w,
                        "archive", "ratio", "overhead", "compress s (sd)", "MiB/s", "extract s (sd)", "MiB/s",
                        "peak memory", "round trip"));
        for (const auto& x : rep.results) {
            if (!x.error.empty()) {
                out(std::format("{:<{}} not run: {}\n", x.label, w, x.error));
                continue;
            }
            out(std::format(
                "{:<{}} {:>11} {:>6.2f}% {:>10} {:>19} {:>10.1f} {:>19} {:>10.1f} {:>11} {}\n", x.label, w,
                bytes_text(static_cast<std::uint64_t>(x.archive_bytes.mean)), x.ratio * 100.0,
                bytes_text(x.overhead_bytes),
                std::format("{:.4f} ({:.4f})", x.compress_seconds.mean, x.compress_seconds.stddev),
                x.compress_mib_s,
                std::format("{:.4f} ({:.4f})", x.extract_seconds.mean, x.extract_seconds.stddev),
                x.extract_mib_s,
                bytes_text(static_cast<std::uint64_t>(std::max(x.compress_memory.max, x.extract_memory.max))),
                !x.round_trip_ok       ? "FAILED: " + x.round_trip_note
                : x.compared_reencoded ? std::format("verified, {} re-encoded", x.compared_reencoded)
                                       : std::string("verified")));
            if (x.archive_bytes.min != x.archive_bytes.max)
                out(std::format("  archive size varied between runs: {:.0f} - {:.0f} bytes\n",
                                x.archive_bytes.min, x.archive_bytes.max));
        }
        for (const auto& n : rep.notes)
            out("note: " + n + "\n");
    }
    return failed_round_trip                       ? exit_verification
           : (failed_candidate || !issues.empty()) ? exit_warnings
                                                   : exit_success;
}

constexpr std::string_view kHelp = R"(usage: {0} <command> [options]

Commands:
  create <archive> <input>...  build an archive from files and directories
      --profile <p>            profile name or file (default: Balanced)
      --codec <key> [--level <n>]  use one codec ("store" for none)
      --set <key>=<value>      override any profile key (repeatable),
                               e.g. --set solid.block_mib=64
      --threads <n>            worker threads (default: profile, then all)
      --exclude <glob>         skip matching names (repeatable)
      --deterministic          reproducible output (derived identifier, omits timestamps and host identity)
      --encrypt                encrypt contents, names, and metadata (Argon2id and
                               XChaCha20-Poly1305); the password is typed twice on the
                               console without echo, or given with --password-stdin
      --recovery <n>%          add a recovery record: 'repair' can restore the archive when up
                               to n% of it (1 to 50) are damaged and a third of the record's
                               checksums is left; it grows by a little more than n%
      --on-unreadable skip|abort   unreadable inputs (default: skip, reported)
      --no-security --no-alt-streams --atime   metadata capture switches
      --no-verify              skip the post-write archive verification pass
      --explain                print each block's decision record (candidates, costs, reason)
  update <archive> <input>...  write a new archive from the old one, encoding only what changed
      --profile <p>            profile for new blocks (default: the archive's own)
      --codec <key> [--level <n>]  use one codec for new blocks ("store" for none)
      --set <key>=<value>      override any profile key for new blocks (repeatable)
      --threads <n>            worker threads (default: profile, then all)
      --exclude <glob>         skip matching names (repeatable)
      --check-content          compare BLAKE3 digests instead of file size and time
      --keep-deleted           keep archive entries whose paths are gone from disk
      --purge-deleted          leave no bytes of deleted files and old versions in the archive;
                               without it a block that also holds kept files may keep some
      --dry-run                show what would change without writing a new archive
      --encrypt                encrypt an unencrypted archive (encrypted archives stay encrypted)
      --recovery <n>%          override the recovery record percentage (0 to remove, or 1 to 50)
      --on-unreadable skip|abort   unreadable inputs keep their old version and warn (default) or abort
      --no-security --no-alt-streams --atime   metadata capture switches
      --memory-limit <MiB> --index-limit <MiB> --chunk-ref-limit <n> --kdf-memory-limit <MiB>
      --explain                print each new block's decision record
  delete <archive> <entry>...  write a new archive without these entries (names and patterns as
                               for extract), each with everything below it; none of their bytes
                               stay in it, and every other entry stays as it is. The space that
                               the old archive took on the disk is not overwritten
      --exclude <glob> --literal   as for extract
      --dry-run                list what would go without writing a new archive
      --profile --codec --level --set --threads   as for update, for the blocks packed anew
      --recovery <n>%          override the recovery record percentage (0 to remove, or 1 to 50)
      --memory-limit <MiB> --index-limit <MiB> --chunk-ref-limit <n> --kdf-memory-limit <MiB>
      --explain                print each new block's decision record
  extract <archive> [entry...] restore everything, or the entries with these paths, each with
                               everything below it; "*.txt" names files in any folder,
                               "docs/**" everything below docs (? is any one character)
      --exclude <glob>         leave out matching names or paths (repeatable)
      --literal                the names hold no patterns: * and ? are characters of them
      --output <dir>           destination (default: current directory)
      --existing fail|skip|overwrite|resume   existing destination files (default: fail;
                               resume keeps files whose content matches and replaces the rest)
      --overwrite              same as --existing overwrite
      --names reject|map       unsafe or reserved names (default: reject)
      --collisions reject|rename   names equal on this file system (default: reject)
      --links skip|restore     links and special files (default: skip)
      --restore-security --restore-special-bits   opt-in privileged metadata
      --no-timestamps --no-attributes --no-alt-streams
      --continue-on-error      continue past per-item failures
      --dry-run                check decoders, memory, names, and conflicts only
      --sync                   flush every file to the device before renaming it into place
      --memory-limit <MiB>     per-block decode memory limit
      --index-limit <MiB>      maximum decoded index size (1-4096, default 1024)
      --chunk-ref-limit <n>    maximum chunk references implied by the index (default 2^28)
      --kdf-memory-limit <MiB> maximum Argon2id memory for encrypted archives (default 1024)
      --max-output <MiB>       refuse an extraction that would write more than this
      --no-space-check         do not refuse an extraction larger than the destination's free space
      --threads <n>            threads decoding blocks ahead of the files written
                               (default: one per logical processor; 1: none)
      --items                  list every selected item with its outcome (restored, restored
                               with differences, skipped, failed, not reached)
  list <archive> [entry...]    list all entries or those named (names and patterns as for
                               extract), with the bytes each takes in the archive: files that
                               share a block share its bytes
      --exclude <glob> --literal   as for extract
      --index-limit <MiB> --chunk-ref-limit <n> --kdf-memory-limit <MiB>
  verify <archive>         decode everything to a null sink and check digests
      --structure              check headers, index, and block checksums only
      --threads <n>            threads decoding blocks ahead (default: one per logical processor)
      --index-limit <MiB> --chunk-ref-limit <n> --kdf-memory-limit <MiB>
  repair <archive>         write a whole copy of a damaged archive that has a recovery record
      --output <file>          the copy (default: <name>.repaired.pkra beside the archive)
      --overwrite              replace an existing file of that name
      --dry-run                only report the damage and whether it can be repaired
      --threads <n>            worker threads (default: one per logical processor)
  salvage <archive>        recover intact files or verified blocks from a damaged archive
      --output <dir>           destination (default: current directory)
      --overwrite              overwrite existing files in destination
      --links <skip|restore>   as for extract (default skip)
      --dry-run                scan and report recoverable files/blocks without writing
      --memory-limit <MiB> --max-output <MiB> --no-space-check --password-stdin
      --index-limit <MiB> --chunk-ref-limit <n> --kdf-memory-limit <MiB>
  analyze <input>...       classify inputs and estimate archives without writing one
      --profile <p>            profile to estimate (repeatable: compare several; default: Balanced)
      --sample-mib <n>         bytes compressed per profile to measure (default: 32; 0 = heuristics only)
      --files                  list every file's classification
      --explain                print the optimizer's decision for each sample block
      --codec --level --set --threads --exclude   as for create (applied to every profile)
      --no-security --no-alt-streams --atime      metadata capture switches (as for create)
  rules <path>...          explain which format rules apply to each path (taken as its path
                           in the archive) and which are overridden; files are read to
                           detect their type
      --profile <p> --set <key>=<value>   the profile tested (default: Balanced)
  bench <input>...         archive the same inputs with each candidate, extract, compare
                           with the inputs, and report sizes, times, memory, overhead
      --codec <key[:param=value]...>   a codec alone on the base profile's blocks
                               (repeatable; default: every available codec)
      --compare-profile <p>    a complete profile (repeatable)
      --ablate <features>|all  the base profile without each feature: deduplication,
                               dictionaries, deltas, filters, transforms, solid
      --profile <p> --set <key>=<value> --threads <n>   the base profile (default: Balanced)
      --repeat <n>             runs per candidate (default: 3, at most 20)
      --sort size|compress|extract|memory|name|none   table order (default: size)
      --csv <file>             also write the results as CSV (--overwrite to replace)
      --work-dir <dir>         where archives and extractions are written (default: temp)
      --deterministic          reproducible archives: sizes repeat exactly, time budgets
                               and candidate deadlines do not apply
      --settings               with --json: each candidate's complete settings
  selftest                 known-answer and round-trip checks of every compiled codec,
                           filter, and transformation, the hashes, and a small archive
  inspect <archive>        report archive structure, methods, and compatibility
      --tree                   list how each transformed file decomposes into streams
      --entry PATH             one entry: streams, blocks, archive bytes attributed,
                               shared content, BLAKE3-256, metadata
      --index-limit <MiB> --chunk-ref-limit <n> --kdf-memory-limit <MiB>
  codecs                   list block codecs and filters with parameter ranges
  transforms               list stream transformations
  formats                  list every file format identification can report
  capabilities             print the capability registry (JSON)
  profiles [list]          list built-in and user profiles
  profiles show <p>        print a profile (name or file) as JSON
  profiles validate <p>    validate a profile against this build
  profiles export <p> <f>  write a profile to a file
  profiles import <f>      add a profile file to the user profiles
  profiles diff <a> <b>    settings that differ between two profiles
  profiles rename <p> <n>  rename a user profile
  profiles delete <p>      delete a user profile
  version                  print version and build information (also --version, -V)
  notices                  print the license texts of the libraries this program links
  help [command]           show general help, or help for one command (also <command> --help)

Common options:
  --json                   machine-readable output
  --no-names               with --json (create, update, delete, analyze, extract, verify, bench): file and
                           folder names replaced by "<name N>"
  --config-dir <dir>       configuration directory (default: per-user location)
  --overwrite              allow replacing existing files
  --progress               progress lines on stderr even when it is not a terminal
  --quiet                  no progress output
  --background             lower this process's processor, I/O, and memory priority
  --password-stdin         read the password of an encrypted archive from the first line of
                           standard input (UTF-8) instead of asking on the console; a
                           password is never an argument

update, delete, extract, list, verify, and inspect ask for the password when the archive is encrypted.

Exit codes: 0 success, 1 warnings, 2 usage, 3 input/archive error (also a wrong password),
            4 verification failure, 5 resource limit/cancelled, 6 internal error.
)";

std::string command_help(const std::string& full, std::string_view cmd) {
    if (cmd.empty())
        return full;
    std::string matched;
    std::string footer;
    bool in_match = false;
    bool in_footer = false;
    std::size_t pos = 0;
    while (pos < full.size()) {
        const std::size_t nl = full.find('\n', pos);
        const std::size_t end = nl == std::string::npos ? full.size() : nl + 1;
        const std::string_view line = std::string_view(full).substr(pos, end - pos);
        pos = end;
        if (in_footer) {
            footer.append(line);
            continue;
        }
        if (line.starts_with("Common options:")) {
            in_footer = true;
            in_match = false;
            footer.append(line);
            continue;
        }
        if (line.size() >= 3 && line[0] == ' ' && line[1] == ' ' && line[2] != ' ') {
            const std::string_view rest = line.substr(2);
            in_match = rest.starts_with(cmd) &&
                       (rest.size() == cmd.size() || rest[cmd.size()] == ' ' || rest[cmd.size()] == '\n');
        }
        if (in_match)
            matched.append(line);
    }
    if (matched.empty())
        return full;
    return std::format("usage: {} {} [options]\n\n{}\n{}", build_info::cli_name, cmd, matched, footer);
}

bool wants_subcommand_help(const std::vector<std::string>& args) {
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--")
            return false;
        if (args[i] == "--help" || args[i] == "-h")
            return true;
    }
    return false;
}

bool command_options(const std::string& cmd, std::set<std::string>& flags, std::set<std::string>& values,
                     bool& cancellable) {
    flags = {"background"};
    values.clear();
    cancellable = false;
    if (cmd == "version" || cmd == "--version" || cmd == "-V" || cmd == "codecs" || cmd == "transforms" ||
        cmd == "formats" || cmd == "capabilities") {
        flags.insert("json");
    } else if (cmd == "notices") {
        // No additional options.
    } else if (cmd == "profiles") {
        flags.insert({"json", "overwrite"});
        values.insert("config-dir");
    } else if (cmd == "create") {
        cancellable = true;
        flags.insert({"json", "no-names", "overwrite", "progress", "quiet", "deterministic", "encrypt",
                      "password-stdin", "no-security", "no-alt-streams", "atime", "no-verify", "explain"});
        values.insert({"config-dir", "profile", "codec", "level", "set", "threads", "exclude",
                       "on-unreadable", "recovery"});
    } else if (cmd == "update") {
        cancellable = true;
        flags.insert({"json", "no-names", "progress", "quiet", "encrypt", "password-stdin", "check-content",
                      "keep-deleted", "purge-deleted", "dry-run", "no-security", "no-alt-streams", "atime",
                      "explain"});
        values.insert({"config-dir", "profile", "codec", "level", "set", "threads", "exclude",
                       "on-unreadable", "recovery", "memory-limit", "index-limit", "chunk-ref-limit",
                       "kdf-memory-limit"});
    } else if (cmd == "delete") {
        cancellable = true;
        flags.insert(
            {"json", "no-names", "progress", "quiet", "password-stdin", "dry-run", "literal", "explain"});
        values.insert({"config-dir", "profile", "codec", "level", "set", "threads", "exclude", "recovery",
                       "memory-limit", "index-limit", "chunk-ref-limit", "kdf-memory-limit"});
    } else if (cmd == "extract") {
        cancellable = true;
        flags.insert({"json", "no-names", "overwrite", "progress", "quiet", "password-stdin", "no-timestamps",
                      "no-attributes", "no-alt-streams", "restore-security", "restore-special-bits",
                      "continue-on-error", "dry-run", "sync", "no-space-check", "items", "literal"});
        values.insert({"output", "exclude", "existing", "names", "collisions", "links", "memory-limit",
                       "index-limit", "chunk-ref-limit", "kdf-memory-limit", "max-output", "threads"});
    } else if (cmd == "list") {
        flags.insert({"json", "password-stdin", "literal"});
        values.insert({"exclude", "index-limit", "chunk-ref-limit", "kdf-memory-limit"});
    } else if (cmd == "verify") {
        cancellable = true;
        flags.insert({"json", "no-names", "progress", "quiet", "password-stdin", "structure"});
        values.insert({"threads", "index-limit", "chunk-ref-limit", "kdf-memory-limit"});
    } else if (cmd == "repair") {
        cancellable = true;
        flags.insert({"json", "progress", "quiet", "overwrite", "dry-run"});
        values.insert({"output", "threads"});
    } else if (cmd == "salvage") {
        cancellable = true;
        flags.insert(
            {"json", "progress", "quiet", "password-stdin", "overwrite", "dry-run", "no-space-check"});
        values.insert({"output", "links", "memory-limit", "index-limit", "chunk-ref-limit",
                       "kdf-memory-limit", "max-output"});
    } else if (cmd == "inspect") {
        flags.insert({"json", "password-stdin", "tree"});
        values.insert({"entry", "index-limit", "chunk-ref-limit", "kdf-memory-limit"});
    } else if (cmd == "analyze") {
        cancellable = true;
        flags.insert({"json", "no-names", "progress", "quiet", "no-security", "no-alt-streams", "atime",
                      "files", "explain"});
        values.insert({"config-dir", "profile", "codec", "level", "set", "threads", "exclude", "sample-mib"});
    } else if (cmd == "rules") {
        flags.insert("json");
        values.insert({"config-dir", "profile", "codec", "level", "set", "threads"});
    } else if (cmd == "bench") {
        cancellable = true;
        flags.insert({"json", "no-names", "overwrite", "progress", "quiet", "deterministic", "settings"});
        values.insert({"config-dir", "profile", "codec", "level", "set", "threads", "compare-profile",
                       "ablate", "repeat", "sort", "csv", "work-dir"});
    } else if (cmd == "selftest") {
        cancellable = true;
        flags.insert({"json", "progress", "quiet"});
    } else {
        return false;
    }
    return true;
}

} // namespace

int fuzz_parse_args(const std::vector<std::string>& args) {
    try {
        const auto full_help = [] {
            return std::vformat(kHelp, std::make_format_args(build_info::cli_name));
        };
        if (args.size() < 2)
            return exit_usage;
        const std::string& cmd = args[1];
        if (cmd == "help" || cmd == "--help" || cmd == "-h") {
            if (args.size() >= 3 && cmd == "help" && !args[2].starts_with('-'))
                (void)command_help(full_help(), args[2]);
            return exit_success;
        }
        if (wants_subcommand_help(args)) {
            (void)command_help(full_help(), cmd);
            return exit_success;
        }
        std::set<std::string> flags, values;
        bool cancellable = false;
        if (!command_options(cmd, flags, values, cancellable))
            return exit_usage;
        std::string error;
        auto a = parse(args, 2, flags, values, error);
        if (!a)
            return exit_usage;
        archive::ReadLimits lim;
        if (!parse_read_limits(*a, lim, error))
            return exit_usage;
        if (cmd == "create" || cmd == "update" || cmd == "delete" || cmd == "analyze" || cmd == "rules" ||
            cmd == "bench") {
            const auto base_opt = config::find_builtin("Balanced");
            if (!base_opt)
                return exit_internal;
            const config::Profile& base = *base_opt;
            Args base_args = *a;
            if (cmd == "bench")
                base_args.values.erase("codec");
            auto prof = apply_overrides(base, base_args);
            if (!prof)
                return exit_usage;
            (void)config::validate_profile(*prof);
            if (cmd == "rules") {
                for (const auto& p : a->positional) {
                    engine::PolicySubject sub;
                    sub.path = p;
                    (void)engine::resolve_policy(*prof, sub);
                }
            }
        }
        if (auto m = a->value("memory-limit")) {
            std::uint64_t mib = 0;
            if (!parse_number(*m, mib))
                return exit_usage;
        }
        if (auto m = a->value("max-output")) {
            std::uint64_t mib = 0;
            if (!parse_number(*m, mib))
                return exit_usage;
        }
        if (auto m = a->value("repeat")) {
            unsigned r = 0;
            if (!parse_number(*m, r) || r == 0 || r > 20)
                return exit_usage;
        }
        if (auto m = a->value("sample-mib")) {
            std::uint64_t s = 0;
            if (!parse_number(*m, s))
                return exit_usage;
        }
        return exit_success;
    } catch (...) {
        return exit_internal;
    }
}

int run(const std::vector<std::string>& args) {
    try {
        const auto full_help = [] {
            return std::vformat(kHelp, std::make_format_args(build_info::cli_name));
        };
        if (args.size() < 2 || args[1] == "help" || args[1] == "--help" || args[1] == "-h") {
            if (args.size() >= 3 && args[1] == "help" && !args[2].starts_with('-'))
                out(command_help(full_help(), args[2]));
            else
                out(full_help());
            return args.size() < 2 ? exit_usage : exit_success;
        }
        const std::string& cmd = args[1];
        if (wants_subcommand_help(args)) {
            out(command_help(full_help(), cmd));
            return exit_success;
        }
        // Per-command option sets so flags a command does not accept exit 2.
        std::set<std::string> flags, values;
        bool cancellable = false;
        if (!command_options(cmd, flags, values, cancellable))
            return usage_error("unknown command '" + cmd + "'");
        std::string error;
        auto a = parse(args, 2, flags, values, error);
        if (!a)
            return usage_error(error);
        if (a->has("background"))
            if (auto st = sysinfo::set_process_priority(sysinfo::Priority::background); !st)
                err("warning: " + st.error().message + "; running at normal priority\n");
        std::optional<InterruptGuard> interrupt;
        if (cancellable)
            interrupt.emplace();
        if (cmd == "version" || cmd == "--version" || cmd == "-V")
            return cmd_version(*a);
        if (cmd == "notices")
            return cmd_notices();
        if (cmd == "codecs")
            return cmd_methods(*a, false);
        if (cmd == "transforms")
            return cmd_methods(*a, true);
        if (cmd == "formats")
            return cmd_formats(*a);
        if (cmd == "capabilities")
            return cmd_capabilities(*a);
        if (cmd == "profiles")
            return cmd_profiles(*a);
        if (cmd == "inspect")
            return cmd_inspect(*a);
        if (cmd == "create")
            return cmd_create(*a);
        if (cmd == "update")
            return cmd_update(*a, false);
        if (cmd == "delete")
            return cmd_update(*a, true);
        if (cmd == "analyze")
            return cmd_analyze(*a);
        if (cmd == "rules")
            return cmd_rules(*a);
        if (cmd == "bench")
            return cmd_bench(*a);
        if (cmd == "selftest")
            return cmd_selftest(*a);
        if (cmd == "extract")
            return cmd_extract(*a);
        if (cmd == "list")
            return cmd_list(*a);
        if (cmd == "verify")
            return cmd_verify(*a);
        if (cmd == "repair")
            return cmd_repair(*a);
        if (cmd == "salvage")
            return cmd_salvage(*a);
        return usage_error("unknown command '" + cmd + "'");
    } catch (const std::bad_alloc&) {
        err("error: out of memory\n");
        return exit_resource;
    } catch (const std::system_error& e) {
        if (e.code() == std::errc::resource_unavailable_try_again) { // a thread that cannot start (D-0065)
            err("error: cannot start a thread (out of memory or a thread limit)\n");
            return exit_resource;
        }
        err(std::string("internal error: ") + e.what() + "\n");
        return exit_internal;
    } catch (const std::exception& e) {
        err(std::string("internal error: ") + e.what() + "\n");
        return exit_internal;
    }
}

} // namespace packer::cli
