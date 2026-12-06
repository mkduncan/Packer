// Helpers for the fault-injection and corruption tests (Section 31.7).
#pragma once

#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/extract.hpp"
#include "filesystem/file.hpp"

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <random>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace packer::fault_support {

namespace stdfs = std::filesystem;
using namespace packer::engine;
using fs::testing::IoOp;

#if defined(_WIN32)
constexpr int kDiskFull = ERROR_DISK_FULL;
constexpr int kReadError = ERROR_CRC;
constexpr int kDenied = ERROR_ACCESS_DENIED;
#else
constexpr int kDiskFull = ENOSPC;
constexpr int kReadError = EIO;
constexpr int kDenied = EACCES;
#endif

class TempDir {
public:
    TempDir() {
        std::random_device rd;
        path_ =
            stdfs::temp_directory_path() / ("packer-faults-" + std::to_string(rd()) + std::to_string(rd()));
        stdfs::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(path_, ec);
    }
    stdfs::path operator/(const char* s) const { return path_ / s; }
    const stdfs::path& path() const { return path_; }

private:
    stdfs::path path_;
};

// Installs a fault hook for the lifetime of the guard.
struct FaultGuard {
    explicit FaultGuard(fs::testing::FaultHook hook) { fs::testing::set_fault_hook(std::move(hook)); }
    ~FaultGuard() { fs::testing::set_fault_hook({}); }
    FaultGuard(const FaultGuard&) = delete;
    FaultGuard& operator=(const FaultGuard&) = delete;
};

inline void put(const stdfs::path& p, std::string_view s) {
    stdfs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}

inline std::string get(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

inline std::string noise(std::size_t n, unsigned seed) {
    std::mt19937 rng(seed);
    std::string s(n, '\0');
    for (auto& c : s)
        c = static_cast<char>(rng());
    return s;
}

// Four files, two of them incompressible, 1.3 MB in all.
inline void make_inputs(const stdfs::path& in) {
    put(in / "a.bin", noise(400000, 1));
    put(in / "b.txt", std::string(200000, 'b'));
    put(in / "c.bin", noise(500000, 2));
    std::string text;
    for (int i = 0; i < 8000; ++i)
        text += "record " + std::to_string(i) + "\n";
    put(in / "d.txt", text);
}

inline Result<CreateReport> create(const stdfs::path& in, const stdfs::path& out,
                                   UnreadablePolicy unreadable = UnreadablePolicy::skip) {
    CreateOptions o;
    o.inputs = {in};
    o.output = out;
    o.profile = *config::find_builtin("Quick");
    o.unreadable = unreadable;
    Progress p;
    return create_archive(o, p);
}

inline Result<ExtractReport> extract(const stdfs::path& archive, const stdfs::path& dest,
                                     bool continue_on_error) {
    ExtractOptions o;
    o.archive = archive;
    o.destination = dest;
    o.continue_on_error = continue_on_error;
    o.threads = 1;
    Progress p;
    return extract_archive(o, p);
}

inline std::size_t temporary_files(const stdfs::path& dir) {
    std::size_t n = 0;
    for (const auto& e : stdfs::recursive_directory_iterator(dir))
        n += e.path().filename().string().find(".packer-tmp") != std::string::npos;
    return n;
}

// Every file under `dest` has the content of the same file under `source`;
// returns how many there are.
inline std::size_t complete_files(const stdfs::path& source, const stdfs::path& dest) {
    std::size_t n = 0;
    if (!stdfs::exists(dest))
        return 0;
    for (const auto& e : stdfs::recursive_directory_iterator(dest)) {
        if (!e.is_regular_file() || e.path().filename().string().find(".packer-tmp") != std::string::npos)
            continue;
        const auto rel = stdfs::relative(e.path(), dest);
        EXPECT_EQ(get(e.path()), get(source / rel)) << rel.string() << " is incomplete or different";
        ++n;
    }
    return n;
}

inline bool mentions(const std::vector<ItemIssue>& issues, std::string_view what) {
    for (const auto& i : issues)
        if (i.message.find(what) != std::string::npos)
            return true;
    return false;
}

} // namespace packer::fault_support
