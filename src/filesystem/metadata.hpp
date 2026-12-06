// Restoring filesystem metadata and creating links (Sections 19.1, 20). Every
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

// Name-component validity for the destination platform (Section 19.1).
// Returns an empty string when acceptable, otherwise the reason.
std::string invalid_component_reason(std::string_view wtf8_name);

} // namespace packer::fs
