// Restoring filesystem metadata and creating links. Every
// function reports what could not be reproduced instead of failing silently.
#pragma once

#include "archive/format.hpp"
#include "core/error.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace packer::fs {

struct RestorePolicy {
    bool timestamps = true;
    bool attributes = true;    // Windows attributes / POSIX mode bits (without setuid/setgid/sticky)
    bool security = false;     // Windows security descriptor / POSIX ownership: explicit opt-in
    bool special_bits = false; // POSIX setuid/setgid/sticky: explicit opt-in
};

// Applies metadata to an existing path. Returns human-readable discrepancies
// (empty when everything requested was reproduced).
std::vector<std::string> apply_metadata(const std::filesystem::path& p, const archive::Metadata& m,
                                        archive::EntryType type, const RestorePolicy& policy);

#if defined(_WIN32)
using NativeHandle = void*;
#else
using NativeHandle = int;
#endif

// Attempts to apply regular-file metadata directly to an already-open native
// handle (Windows HANDLE or POSIX fd) without reopening the path. Returns true
// when handled completely (with any warnings appended to `diffs`), or false
// when the caller must fall back to apply_metadata() by path (e.g. security
// descriptors, special bits, xattrs, or NTFS compression changes).
bool apply_metadata_to_handle(NativeHandle native_handle, const std::filesystem::path& p,
                              const archive::Metadata& m, const RestorePolicy& policy,
                              bool parent_uncompressed, std::vector<std::string>& diffs);

// Fast check whether a directory lacks NTFS compression (always true on POSIX).
bool directory_is_uncompressed(const std::filesystem::path& dir);

// Writes an alternate data stream (Windows "file:name"). The producer pushes
// the stream's bytes into the sink it is given.
using ByteSinkFn = std::function<Status(std::span<const std::uint8_t>)>;
Status write_named_stream(const std::filesystem::path& file, std::string_view name,
                          const std::function<Status(const ByteSinkFn&)>& produce);

// Creates a symbolic link or junction exactly as recorded. Fails with
// access_denied when the platform requires a privilege the process lacks.
Status create_link(const std::filesystem::path& at, const std::string& target, archive::LinkKind kind);

Status create_hard_link(const std::filesystem::path& at, const std::filesystem::path& existing);

// What exists at a path, without following redirections.
enum class PathKind : std::uint8_t { none, file, directory, redirect, other };
PathKind probe(const std::filesystem::path& p);

// Creates one directory; fails with already_exists if anything is there.
Status create_directory(const std::filesystem::path& p);

// Removes an alternate data stream (best effort, used after a failed write).
void remove_named_stream(const std::filesystem::path& file, std::string_view name);

// Name-component validity for the destination platform.
// Returns an empty string when acceptable, otherwise the reason.
std::string invalid_component_reason(std::string_view wtf8_name);

} // namespace packer::fs
