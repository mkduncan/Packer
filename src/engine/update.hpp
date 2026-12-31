// Incremental archive update: writes a new archive from an existing one and
// current source inputs, copying intact blocks whose live fraction is high
// enough and encoding only new, changed, or overly fragmented content. The
// new archive is verified in full beside the old one before replacing it.
#pragma once

#include "archive/reader.hpp"
#include "archive/writer.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/optimizer.hpp"
#include "engine/progress.hpp"
#include "engine/selection.hpp"
#include "filesystem/file.hpp"
#include "filesystem/scan.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace packer::engine {

struct UpdateOptions {
    std::filesystem::path archive;
    std::vector<std::filesystem::path> inputs;
    config::Profile profile;
    // Set to compress new content as the archive was made: called once after the archive is open, with the
    // built-in profile that it names (Balanced when it names none), and `profile` is not read.
    std::function<Result<config::Profile>(const std::string& builtin)> archive_profile;
    fs::ScanOptions scan;
    archive::ReadLimits limits;
    // Password callback for an encrypted archive (called once when opening).
    archive::PasswordSource password;
    // Encrypt an unencrypted archive (or supply the password when --encrypt is
    // passed explicitly). An encrypted old archive stays encrypted and carries
    // over its Argon2id cost parameters under a fresh salt and data key.
    std::optional<archive::EncryptOptions> encryption;
    UnreadablePolicy unreadable = UnreadablePolicy::skip;
    bool check_content = false; // compare BLAKE3 digests instead of size + mtime
    bool keep_deleted = false;  // retain files and folders gone from disk
    // Entries to take out. There are no inputs then: nothing on the disk is looked at, and every other entry
    // stays. A hard link to an entry that goes becomes the file. `purge_deleted` holds in any case.
    std::optional<Selection> remove;
    // The new archive holds no byte that belongs to none of its entries: a block with any is packed anew
    // without them, and so is one that reads a dictionary, which is made of samples of files.
    bool purge_deleted = false;
    bool dry_run = false; // report changes without writing a new archive
    unsigned threads = 0; // 0 = profile setting, then all logical processors
    // Recovery percentage override: nullopt = inherit from old archive, 0 = none, 1..50 = percent.
    std::optional<unsigned> recovery_percent;
};

enum class UpdateAction : std::uint8_t {
    added,
    changed,
    moved,
    deleted,
    kept_deleted,
    unchanged,
    untouched,
};

[[nodiscard]] const char* update_action_name(UpdateAction a) noexcept;

struct UpdateItem {
    std::string path;
    std::string from_path; // non-empty for moved files
    UpdateAction action = UpdateAction::unchanged;
    std::uint64_t size = 0;
};

struct UpdateReport {
    std::filesystem::path archive;
    std::string profile;
    bool profile_from_archive = false; // the archive names it
    bool dry_run = false;
    bool rebuilt_fresh = false;
    bool written = false;
    bool post_write_verified = false;
    std::uint64_t added = 0;
    std::uint64_t changed = 0;
    std::uint64_t moved = 0;
    std::uint64_t deleted = 0;
    std::uint64_t kept_deleted = 0;
    std::uint64_t unchanged = 0;
    std::uint64_t untouched_files = 0;
    std::vector<std::string> untouched_roots;
    std::uint64_t files = 0, directories = 0, links = 0, hardlinks = 0, specials = 0;
    std::uint64_t input_bytes = 0;
    std::uint64_t reencoded_files = 0;
    std::uint64_t old_archive_bytes = 0;
    std::uint64_t archive_bytes = 0;
    std::uint64_t encryption_overhead_bytes = 0;
    std::uint64_t recovery_bytes = 0;
    unsigned recovery_percent = 0;
    std::uint64_t blocks_copied = 0;
    std::uint64_t blocks_encoded = 0;
    std::uint64_t blocks_reencoded =
        0;                           // old blocks dropped (>25% dead, whole-archive limit, joined, or fresh)
    std::uint64_t blocks_joined = 0; // small kept blocks consolidated with new or other small blocks
    std::uint64_t blocks = 0;
    std::uint64_t stored_blocks = 0;
    std::uint64_t raw_bytes_kept = 0;
    std::uint64_t dead_bytes_kept = 0;
    double seconds = 0;
    std::vector<UpdateItem> changes; // added, changed, moved, deleted, kept_deleted
    std::vector<ItemIssue> issues;
    std::vector<fs::ScanExclusion> excluded;
    std::vector<std::string> methods;
    std::vector<BlockDecision> decisions;
    std::vector<TransformRecord> transforms;
    std::string objective;
    std::optional<double> target_ratio;
    bool target_met = true;
    std::vector<std::string> notes;
    std::vector<SkippedCandidate> skipped_candidates;
    std::vector<fs::Leftover> leftovers;
    CreateReport::Dedup dedup;
    CreateReport::Dictionaries dictionaries;
    CreateReport::Deltas deltas;
};

Result<UpdateReport> update_archive(const UpdateOptions& options, Progress& progress,
                                    const std::stop_token& stop = {});

} // namespace packer::engine
