// Archive verification (`packer verify` and post-write verification pass):
// full mode decodes every stream to a null sink and checks every digest;
// structure mode checks headers, the index, and every block payload checksum
// without decoding.
#pragma once

#include "archive/reader.hpp"
#include "engine/create.hpp"
#include "engine/progress.hpp"

#include <filesystem>
#include <stop_token>

namespace packer::engine {

struct VerifyOptions {
    bool structure_only = false;
    // Threads decoding blocks ahead of the digest checks (D-0046): 0 = one
    // per logical processor; 1 = decode on the checking thread.
    unsigned threads = 0;
    std::uint64_t decode_ahead_bytes = 512ull << 20;
    archive::ReadLimits limits;
    archive::PasswordSource password; // encrypted archives
};

inline constexpr std::size_t kMaxAffectedListed = 1000;

struct VerifyReport {
    std::uint64_t entries_checked = 0;
    std::uint64_t bytes_checked = 0;
    std::uint64_t blocks_checked = 0;
    std::uint64_t blocks_decoded = 0;
    std::vector<archive::MethodRef> missing_methods;
    std::vector<ItemIssue> problems;
    // Structure check: entries whose content is in a damaged block (each is
    // listed in `problems`, up to kMaxAffectedListed).
    std::uint64_t affected_entries = 0;
    std::string index_warning;
    std::string recovery_warning; // damage to the recovery record; the content is not affected
    double seconds = 0;
    [[nodiscard]] bool ok() const noexcept { return problems.empty() && missing_methods.empty(); }
};

// Fails only when the archive cannot be opened; content problems are listed
// in the report (callers map a non-ok report to a verification failure).
Result<VerifyReport> verify_archive(const std::filesystem::path& path, const VerifyOptions& options,
                                    Progress& progress, std::stop_token stop = {});

// Archive-relative path of an entry, components joined with '/', for display
// (lossless names are rendered with U+FFFD where not valid UTF-8).
std::string entry_display_path(const archive::Index& index, std::uint64_t entry);

} // namespace packer::engine
