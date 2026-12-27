// Low-level archive writer: appends encoded blocks, then writes the index
// (primary and, by default, a redundant secondary copy) and the trailer. The
// archive is built under a temporary name and moved into place only after it
// has been completely written and synced.
#pragma once

#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "archive/pipeline.hpp"
#include "archive/recovery.hpp"
#include "core/error.hpp"
#include "filesystem/file.hpp"

#include <array>
#include <filesystem>
#include <functional>
#include <optional>

namespace packer::archive {

// Encryption of a new archive (D-0067).
struct EncryptOptions {
    std::string_view password; // read only while the writer is created
    std::uint64_t opslimit = kDefaultOpslimit;
    std::uint64_t memlimit = kDefaultMemlimit;
};

struct WriterOptions {
    bool overwrite = false;
    bool redundant_index = true;
    bool deterministic = false;
    // Archive identifier. Deterministic archives must supply one (derived from
    // their inputs); otherwise a random identifier is generated.
    std::optional<std::array<std::uint8_t, 16>> uuid;
    std::string writer_name; // defaults to "<product> <version>"
    // Seals block payloads and the index. Excludes `deterministic`: the data
    // key and salt are random.
    std::optional<EncryptOptions> encryption;
    // Periodically flushes written blocks to persistent storage every N bytes
    // so multi-GiB writes do not accumulate unflushed OS cache pages (0 = only in finish()).
    std::uint64_t flush_interval_bytes = 64ull << 20;
    // Parity sectors of the recovery record in percent of the archive's sectors;
    // 0 writes none. finish() computes them from the written file.
    unsigned recovery_percent = 0;
    unsigned recovery_threads = 1;
    RecoveryStep recovery_step = [](std::uint64_t) { return Status{}; };
};

class ArchiveWriter {
public:
    static Result<ArchiveWriter> create(const std::filesystem::path& path, WriterOptions options);

    ArchiveWriter(ArchiveWriter&&) noexcept = default;
    ArchiveWriter& operator=(ArchiveWriter&&) noexcept = default;

    // Appends a block and records its descriptor; returns the block id.
    Result<std::uint64_t> add_block(const EncodedBlock& block, std::vector<std::uint64_t> dependencies = {});

    // The index under construction. Callers add chunks, streams, and entries;
    // blocks are added by add_block. Feature bits and the required-method
    // list are derived automatically in finish().
    [[nodiscard]] Index& index() noexcept { return index_; }
    [[nodiscard]] const Header& header() const noexcept { return header_; }
    [[nodiscard]] std::uint64_t seed() const noexcept;
    [[nodiscard]] std::uint64_t position() const noexcept { return out_.position(); }
    [[nodiscard]] std::uint64_t flush_count() const noexcept { return flush_count_; }
    [[nodiscard]] const std::filesystem::path& temp_path() const noexcept { return out_.temp_path(); }
    // After finish(): the key record and authentication tags of an encrypted
    // archive, included in its size; 0 otherwise.
    [[nodiscard]] std::uint64_t encryption_overhead() const noexcept { return encryption_overhead_; }
    // After finish(): the bytes of the recovery record and of the zeros before it.
    [[nodiscard]] std::uint64_t recovery_bytes() const noexcept { return recovery_bytes_; }

    // Validates the index, writes index records and trailer, syncs, and
    // atomically moves the archive into place. Returns the archive size.
    // `before_commit` runs after the temporary file is flushed and closed
    // (so it can be opened for read/verification on Windows as well as POSIX),
    // sees the final size and temporary path, and may veto the commit (the
    // caller then abandons the temporary file).
    Result<std::uint64_t>
    finish(const std::function<Status(std::uint64_t archive_size, const std::filesystem::path& temp_path)>&
               before_commit = {});
    // Deletes the temporary file.
    void abandon() noexcept { out_.discard(); }

private:
    ArchiveWriter() = default;
    fs::OutputFile out_;
    Header header_;
    Index index_;
    WriterOptions options_;
    std::optional<ArchiveKeys> keys_;
    std::uint64_t encryption_overhead_ = 0;
    std::uint64_t recovery_bytes_ = 0;
    std::uint64_t flushed_pos_ = 0;
    std::uint64_t flush_count_ = 0;
};

// Derives feature bits and the sorted required-method list from the index.
void finalize_index_metadata(Index& index);

} // namespace packer::archive
