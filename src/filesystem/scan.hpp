// Source tree scanning: produces archive entries in pre-order
// (every parent before its children) with lossless names and captured
// metadata. Links are recorded as links and never followed; special files
// are recorded as metadata entries and never read.
#pragma once

#include "archive/format.hpp"
#include "core/error.hpp"
#include "filesystem/file.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace packer::fs {

struct ScanOptions {
    bool capture_security = true;     // Windows security descriptor (owner, group, DACL)
    bool capture_ownership = true;    // POSIX uid/gid and names; off for privacy
    bool capture_alt_streams = true;  // Windows alternate data streams
    bool capture_xattrs = true;       // POSIX extended attributes
    bool capture_atime = false;       // access time changes on every read; off by default
    std::vector<std::string> exclude; // case-insensitive globs matched against names
    // Format policy exclusion: called with each item's path in
    // the archive ('/' separators); a non-empty result excludes the item, a
    // directory with everything below it (not read), and is its reason.
    std::function<std::string(std::string_view path, bool directory)> exclude_rule;
};

// An item left out by `exclude` or `exclude_rule`.
struct ScanExclusion {
    std::string path; // in the archive
    std::string reason;
    bool directory = false;
};

struct AltStreamSource {
    std::string name; // stream name without the leading ':' and ':$DATA' suffix (WTF-8)
    std::uint64_t size = 0;
};

struct ScanEntry {
    std::filesystem::path source; // full native path
    archive::Entry entry;         // name, parent, type, link data, metadata; size for files
    std::vector<AltStreamSource> alt_streams;
    bool alt_streams_failed = false; // alternate-stream enumeration failed; list is incomplete
    std::optional<FileStamp> stamp;  // captured file identity for regular files
};

struct ScanIssue {
    std::string path;
    std::string message;
    bool skipped = true; // the item is not in the archive
    bool unseen = false; // there may be files that the scan does not know about
};

struct ScanResult {
    std::vector<ScanEntry> entries;
    std::vector<ScanIssue> issues;
    std::vector<ScanExclusion> excluded; // in scan order
    std::uint64_t files = 0, directories = 0, links = 0, specials = 0;
    std::uint64_t total_bytes = 0; // file content + alternate streams
};

using ScanProgress = std::function<void(std::uint64_t entries, std::uint64_t bytes)>;

// Each root becomes a top-level archive entry named after its last path
// component. Fails only for unusable roots; problems with individual items
// are reported as issues.
Result<ScanResult> scan(std::span<const std::filesystem::path> roots, const ScanOptions& options,
                        const std::stop_token& stop = {}, const ScanProgress& progress = {});

// Case-insensitive glob ('*', '?') used for exclusions and selections.
bool glob_match(std::string_view pattern, std::string_view name) noexcept;

#if defined(_WIN32)
namespace testing {
// Test-only fault hook for alternate-stream enumeration (returns a Win32 error
// code to fail read_alt_streams with, or 0 to run normally).
using AltStreamFaultHook = std::function<int(const std::filesystem::path&)>;
void set_alt_streams_fault_hook(AltStreamFaultHook hook);
} // namespace testing
#endif

} // namespace packer::fs
