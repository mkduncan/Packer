// Extraction job. Every required decoder and the
// recorded decode memory are checked before anything is decoded; output is
// confined to the destination, never written through a redirection, each file
// is written under a temporary name, verified against its BLAKE3 digest, and
// only then moved to its final name. Directory metadata is applied after the
// directory contents. Every policy decision is reported per item.
#pragma once

#include "archive/reader.hpp"
#include "engine/create.hpp"
#include "engine/progress.hpp"
#include "filesystem/metadata.hpp"

#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

namespace packer::engine {

// resume: an existing regular file whose size and BLAKE3 digest match the
// entry is kept (its metadata and alternate streams are still restored);
// anything else is replaced. Continues an interrupted extraction: files are
// written to a temporary name and renamed into place only once complete.
enum class ExistingPolicy : std::uint8_t { fail, skip, overwrite, resume };
// Names the destination cannot hold safely (absolute, "..", device names,
// stream syntax, reserved characters): reject the item or map the name.
enum class NamePolicy : std::uint8_t { reject, map };
// Two entries that land on the same destination name (including collisions
// created by case-insensitive file systems or by name mapping).
enum class CollisionPolicy : std::uint8_t { reject, rename };
// skip: symbolic links and junctions are not created, special files are not
// created, and hard links are written as independent copies of their target.
// restore: links are created as recorded.
enum class LinkPolicy : std::uint8_t { skip, restore };

struct ExtractOptions {
    std::filesystem::path archive;
    std::filesystem::path destination;
    std::vector<std::string> select;  // names and patterns (engine/selection.hpp); empty = everything
    std::vector<std::string> exclude; // patterns of what is left out of that
    bool literal = false;             // `select` holds names only
    // Entry indices (with their descendants), in addition to `select`; alone without `select` and `exclude`.
    std::vector<std::uint64_t> select_entries;
    ExistingPolicy existing = ExistingPolicy::fail;
    NamePolicy names = NamePolicy::reject;
    CollisionPolicy collisions = CollisionPolicy::reject;
    LinkPolicy links = LinkPolicy::skip;
    fs::RestorePolicy metadata;
    bool alt_streams = true;
    bool continue_on_error = false;
    bool dry_run = false;
    bool durable = false; // flush each file to the device before renaming it into place
    // Archive bombs (D-0062): an extraction that would write more than the
    // destination volume has free, or more than max_output_bytes (0 = no
    // limit), is refused before anything is written. The bytes are those
    // the index declares for the selected files and their alternate streams
    // and for hard links written as copies (a sparse file counts its whole
    // size), without the files the existing-file policy keeps.
    bool check_free_space = true;
    std::uint64_t max_output_bytes = 0;
    // Threads decoding blocks ahead of the files being written (D-0046):
    // 0 = one per logical processor; 1 = decode on the extracting thread.
    unsigned threads = 0;
    // Decode memory of the blocks decoded ahead and not yet written.
    std::uint64_t decode_ahead_bytes = 512ull << 20;
    // The program ends after this extraction: when documents are rebuilt from
    // large buffers, sysinfo::return_large_buffers() may be called for it.
    bool last_job = false;
    archive::ReadLimits limits;
    archive::PasswordSource password; // encrypted archives
};

// What happened to a selected entry.
enum class ItemOutcome : std::uint8_t {
    restored, // written as recorded (in a dry run: would be)
    differs,  // written, with a reported difference: metadata not restored, renamed, written as a copy, ...
    skipped,  // left out by a policy: existing file, link or special-file policy
    failed,   // could not be restored
    not_reached, // the extraction stopped before it
};
inline constexpr std::size_t kItemOutcomes = 5;
// "restored", "restored with differences", "skipped", "failed", "not reached"
const char* item_outcome_name(ItemOutcome o) noexcept;
// "restored", "restored_with_differences", "skipped", "failed", "not_reached"
const char* item_outcome_key(ItemOutcome o) noexcept;

struct ItemResult {
    std::uint64_t entry = 0; // index in the archive
    std::string path;        // display path
    archive::EntryType type = archive::EntryType::file;
    ItemOutcome outcome = ItemOutcome::restored;
};

struct ExtractReport {
    std::filesystem::path destination;
    std::uint64_t files = 0, directories = 0, links = 0, hardlinks = 0, alt_streams = 0;
    std::uint64_t bytes_written = 0;
    std::uint64_t planned_bytes = 0; // what the run declared it would write (D-0062)
    std::uint64_t skipped = 0;
    std::uint64_t resumed = 0;        // files kept by the resume policy (counted in `files`)
    std::uint64_t reencoded = 0;      // files restored as re-encodings (counted in `files`; D-0069)
    std::uint64_t blocks_decoded = 0; // block decodes performed during extraction (D-0084)
    std::vector<ItemIssue> failures;  // items that could not be restored as requested
    std::vector<ItemIssue> warnings;  // policy decisions and metadata discrepancies
    std::vector<ItemResult>
        items; // every selected entry, in archive order (failures and warnings give the reasons)
    std::vector<fs::Leftover> leftovers; // temporary files a killed earlier run left for these files
    bool digest_failure = false;         // at least one failure was a content verification failure
    bool resource_failure = false;       // at least one failure was running out of memory
    bool stopped_early = false;          // stopped at the first failure (continue_on_error off)
    bool dry_run = false;
    std::string index_warning;
    double seconds = 0;
    [[nodiscard]] bool ok() const noexcept { return failures.empty(); }
    [[nodiscard]] std::uint64_t count(ItemOutcome o) const noexcept;
};

// For each of r.items (index-aligned), the messages of the failures and
// warnings about it; an alternate stream's are prefixed with its label.
std::vector<std::vector<std::string>> item_notes(const ExtractReport& r);

// Fails (without writing anything) when the archive cannot be opened, a
// required decoder is missing, a block needs more decode memory than the
// limit, or a selection matches nothing. Per-item problems are in the report.
Result<ExtractReport> extract_archive(const ExtractOptions& options, Progress& progress,
                                      const std::stop_token& stop = {});

// The same for an archive that is already open (o.archive and o.password are
// not used). The decoders and the decode memory are not checked up front.
// `leave_out` is empty or has one flag per entry: a flagged entry is neither
// extracted nor reported.
Result<ExtractReport> extract_opened(archive::ArchiveReader& reader, const ExtractOptions& options,
                                     std::vector<std::uint8_t> leave_out, Progress& progress,
                                     const std::stop_token& stop = {});

namespace testing {
// Test-only hook invoked right after BLAKE3 digest verification succeeds and
// immediately before the pre-commit cancellation check, for every regular file.
using BeforeCommitHook =
    std::function<void(const std::filesystem::path& destination, const std::stop_token& stop)>;
void set_before_commit_hook(BeforeCommitHook hook); // an empty hook removes it

// The most that the last extraction with several threads held of small files
// that were decoded and not yet reported.
struct SmallQueuePeak {
    std::uint64_t bytes = 0;
    std::size_t files = 0;
};
SmallQueuePeak last_small_queue_peak();
// Makes each of those writes take longer, so that the queue fills; 0 removes it.
void set_small_write_delay(unsigned milliseconds);
} // namespace testing

} // namespace packer::engine
