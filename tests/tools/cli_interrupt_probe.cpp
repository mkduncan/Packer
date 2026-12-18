// Deterministic CLI interrupt-latency probe (test-only; never shipped).
//
// Measures elapsed wall time from sending SIGINT (POSIX) or Ctrl+Break
// (Windows) to a fresh process executing packer::cli::run({"packer", "extract", ...})
// until that process exits with code 5 (cancelled). On POSIX, guards PR #6's
// self-pipe + poll() InterruptGuard against regression to the 50 ms polling loop.
//
// Usage:
//   packer_cli_interrupt_probe child <archive> <out_dir> <phase_ms>
//   packer_cli_interrupt_probe measure <work_dir> [--trials N] [--phase-ms M] [--max-median-ms X]
#include "cli/cli.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace stdfs = std::filesystem;

namespace {

int run_child(const std::string& archive, const std::string& out_dir, int phase_ms) {
    bool signaled = false;
    packer::engine::testing::set_before_commit_hook([&](const stdfs::path&, const std::stop_token& stop) {
        if (signaled)
            return;
        signaled = true;
        if (phase_ms > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(phase_ms));
        const char ready = 'R';
        (void)std::fwrite(&ready, 1, 1, stdout);
        (void)std::fflush(stdout);
        std::mutex mu;
        std::condition_variable cv;
        bool stopped = false;
        std::stop_callback cb(stop, [&] {
            {
                std::lock_guard lock(mu);
                stopped = true;
            }
            cv.notify_one();
        });
        std::unique_lock lock(mu);
        cv.wait_for(lock, std::chrono::seconds(5), [&] { return stopped || stop.stop_requested(); });
    });
    const int rc =
        packer::cli::run({"packer", "extract", archive, "--output", out_dir, "--threads", "1", "--quiet"});
    packer::engine::testing::set_before_commit_hook({});
    (void)std::fflush(nullptr);
#if defined(_WIN32)
    return rc;
#else
    // Exit right after cli::run() (including ~InterruptGuard() and temp cleanup)
    // so ASan/LSan/TSan atexit teardown does not inflate SIGINT-to-exit timing.
    ::_exit(rc);
#endif
}

bool no_regular_files_under(const stdfs::path& dir) {
    std::error_code ec;
    if (!stdfs::exists(dir, ec))
        return true;
    for (const auto& entry : stdfs::recursive_directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec))
            return false;
    }
    return true;
}

struct TrialResult {
    bool ok = false;
    int exit_code = -1;
    double elapsed_ms = 0.0;
    std::string error;
};

TrialResult run_trial(const std::string& self_exe, const std::string& archive, const stdfs::path& out_dir,
                      int phase_ms) {
    TrialResult res;
    using clock = std::chrono::steady_clock;
#if defined(_WIN32)
    auto to_wide = [](const std::string& s) -> std::wstring {
        if (s.empty())
            return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(static_cast<std::size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        return w;
    };
    auto quote = [](const std::wstring& s) -> std::wstring { return L"\"" + s + L"\""; };
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        res.error = "CreatePipe failed";
        return res;
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = quote(to_wide(self_exe)) + L" child " + quote(to_wide(archive)) + L" " +
                       quote(out_dir.wstring()) + L" " + std::to_wstring(phase_ms);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = wr;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NEW_PROCESS_GROUP, nullptr,
                        nullptr, &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        res.error = "CreateProcessW failed";
        return res;
    }
    CloseHandle(wr);
    char ch = 0;
    DWORD got = 0;
    const BOOL read_ok = ReadFile(rd, &ch, 1, &got, nullptr);
    CloseHandle(rd);
    if (!read_ok || got != 1 || ch != 'R') {
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        res.error = "child did not emit ready byte";
        return res;
    }
    const auto t0 = clock::now();
    if (!GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pi.dwProcessId)) {
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        res.error = "GenerateConsoleCtrlEvent failed";
        return res;
    }
    if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 99);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        res.error = "child timed out waiting to exit";
        return res;
    }
    const auto t1 = clock::now();
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    res.exit_code = static_cast<int>(code);
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    res.ok = true;
    return res;
#else
    int pfd[2]{-1, -1};
    if (::pipe(pfd) != 0) {
        res.error = "pipe failed";
        return res;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        (void)::close(pfd[0]);
        (void)::close(pfd[1]);
        res.error = "fork failed";
        return res;
    }
    if (pid == 0) {
        (void)::close(pfd[0]);
        (void)::dup2(pfd[1], STDOUT_FILENO);
        (void)::close(pfd[1]);
        std::string phase_s = std::to_string(phase_ms);
        std::string out_s = out_dir.string();
        std::string mode = "child";
        char* argv[] = {const_cast<char*>(self_exe.c_str()),
                        mode.data(),
                        const_cast<char*>(archive.c_str()),
                        out_s.data(),
                        phase_s.data(),
                        nullptr};
        ::execv(self_exe.c_str(), argv);
        ::_exit(127);
    }
    (void)::close(pfd[1]);
    struct pollfd pf{};
    pf.fd = pfd[0];
    pf.events = POLLIN;
    int prc = 0;
    do {
        prc = ::poll(&pf, 1, 10000);
    } while (prc < 0 && errno == EINTR);
    char ch = 0;
    const ssize_t got = (prc > 0 && (pf.revents & POLLIN)) ? ::read(pfd[0], &ch, 1) : -1;
    (void)::close(pfd[0]);
    int status = 0;
    if (got != 1 || ch != 'R') {
        (void)::kill(pid, SIGKILL);
        (void)::waitpid(pid, &status, 0);
        res.error = "child did not emit ready byte";
        return res;
    }
    const auto t0 = clock::now();
    (void)::kill(pid, SIGINT);
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    const auto t1 = clock::now();
    res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : (128 + WTERMSIG(status));
    res.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    res.ok = true;
    return res;
#endif
}

int run_measure(const std::string& self_exe, const std::vector<std::string>& args) {
    if (args.size() < 3) {
        std::fprintf(stderr, "usage: %s measure <work_dir> [--trials N] [--phase-ms M] [--max-median-ms X]\n",
                     self_exe.c_str());
        return 2;
    }
    const stdfs::path work(args[2]);
    int trials = 9;
    int phase_ms = 5;
#if defined(_WIN32)
    // PR #6's 50 ms poll -> self-pipe change is POSIX-only; Windows uses
    // SetConsoleCtrlHandler. Enforce cancellation + generous latency bound.
    double max_median_ms = 500.0;
#else
    double max_median_ms = 20.0;
#endif
    for (std::size_t i = 3; i + 1 < args.size(); i += 2) {
        if (args[i] == "--trials")
            trials = std::stoi(args[i + 1]);
        else if (args[i] == "--phase-ms")
            phase_ms = std::stoi(args[i + 1]);
        else if (args[i] == "--max-median-ms")
            max_median_ms = std::stod(args[i + 1]);
        else {
            std::fprintf(stderr, "unknown option: %s\n", args[i].c_str());
            return 2;
        }
    }
    std::error_code ec;
    stdfs::remove_all(work, ec);
    stdfs::create_directories(work / "in", ec);
    {
        std::ofstream f(work / "in/payload.bin", std::ios::binary);
        f << "tiny interrupt latency probe payload 0123456789abcdefghijklmnopqrstuvwxyz";
    }
    const stdfs::path arc = work / "tiny.pkra";
    packer::engine::CreateOptions co;
    co.inputs = {work / "in"};
    co.output = arc;
    co.profile = *packer::config::find_builtin("Quick");
    co.threads = 1;
    packer::engine::Progress pr;
    auto created = packer::engine::create_archive(co, pr);
    if (!created) {
        std::fprintf(stderr, "failed to create probe archive: %s\n", created.error().message.c_str());
        return 1;
    }
    const std::string arc_s = arc.string();
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(trials));
    for (int i = 0; i < trials; ++i) {
        const stdfs::path out_dir = work / ("out_" + std::to_string(i));
        const TrialResult r = run_trial(self_exe, arc_s, out_dir, phase_ms);
        if (!r.ok) {
            std::fprintf(stderr, "trial %d failed: %s\n", i, r.error.c_str());
            return 1;
        }
        if (r.exit_code != 5) {
            std::fprintf(stderr, "trial %d expected exit 5, got %d (%.3f ms)\n", i, r.exit_code,
                         r.elapsed_ms);
            return 1;
        }
        if (!no_regular_files_under(out_dir)) {
            std::fprintf(stderr, "trial %d left files under %s\n", i, out_dir.string().c_str());
            return 1;
        }
        samples.push_back(r.elapsed_ms);
    }
    std::vector<double> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted[sorted.size() / 2];
    std::printf("SIGINT_LATENCY trials=%d phase_ms=%d median_ms=%.3f min_ms=%.3f max_ms=%.3f limit_ms=%.1f "
                "samples=[",
                trials, phase_ms, median, sorted.front(), sorted.back(), max_median_ms);
    for (std::size_t i = 0; i < samples.size(); ++i)
        std::printf("%s%.2f", i == 0 ? "" : ",", samples[i]);
    std::printf("]\n");
    std::fflush(stdout);
    stdfs::remove_all(work, ec);
    if (median > max_median_ms) {
        std::fprintf(stderr, "median interrupt latency %.3f ms exceeded limit %.1f ms\n", median,
                     max_median_ms);
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2)
        return 2;
    const std::string mode = argv[1];
    if (mode == "child") {
        if (argc != 5)
            return 2;
        return run_child(argv[2], argv[3], std::stoi(argv[4]));
    }
    if (mode == "measure") {
        std::vector<std::string> args(argv, argv + argc);
        std::error_code ec;
        const stdfs::path self = stdfs::absolute(stdfs::path(argv[0]), ec);
        return run_measure(ec ? std::string(argv[0]) : self.string(), args);
    }
    return 2;
}
