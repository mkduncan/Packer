// Thin platform adapters shared by the filesystem modules.
#pragma once

#include "core/error.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace packer::fs::os {

// Error from the calling thread's last OS error (GetLastError / errno).
std::unexpected<Error> last_error(std::string_view what, const std::filesystem::path& p);
// Display form of a native path (UTF-8, lossless names shown with U+FFFD).
std::string display(const std::filesystem::path& p);
// Directory containing the running executable, or empty if unavailable.
std::filesystem::path executable_dir();
// Creates a single new directory with owner-only permissions (0700 on POSIX).
// Fails if the path already exists or cannot be created.
Status create_private_directory(const std::filesystem::path& dir);

#if defined(_WIN32)
// FILETIME (100 ns since 1601) <-> nanoseconds since the Unix epoch.
std::int64_t filetime_to_unix_ns(std::uint64_t ft) noexcept;
std::uint64_t unix_ns_to_filetime(std::int64_t ns) noexcept;
#endif

} // namespace packer::fs::os
