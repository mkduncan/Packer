// File I/O with source-data safety: inputs are opened
// read-only and never modified; outputs are written under a temporary name in
// the destination directory and moved into place only on commit.
#pragma once

#include "core/bytes.hpp"
#include "core/error.hpp"
#include "core/platform.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace packer::archive {
struct Metadata;
}

namespace packer::fs {

struct RestorePolicy;

#if defined(PACKER_OS_WINDOWS)
using NativeHandle = void*;
inline constexpr NativeHandle kInvalidHandle = nullptr;
#else
using NativeHandle = int;
inline constexpr NativeHandle kInvalidHandle = -1;
#endif

// Identity and change-detection stamp of an open file.
struct FileStamp {
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;    // last write time, ns since Unix epoch
    std::int64_t change_ns = 0;   // metadata change time where available
    std::uint64_t volume = 0;     // volume serial / st_dev
    std::uint64_t file_id_lo = 0; // file index / st_ino
    std::uint64_t file_id_hi = 0;
    std::uint32_t link_count = 1;
    [[nodiscard]] bool same_identity(const FileStamp& o) const noexcept {
        return volume == o.volume && file_id_lo == o.file_id_lo && file_id_hi == o.file_id_hi;
    }
    friend bool operator==(const FileStamp&, const FileStamp&) = default;
};

// Converts a path to the form the OS API expects; on Windows this is an
// absolute "\\?\" path so that names longer than MAX_PATH work regardless of
// the system's LongPathsEnabled setting.
std::wstring to_native_long_path(const std::filesystem::path& p);

// Bytes the caller may still write on the volume that holds `p`, or its
// nearest existing ancestor directory when `p` does not exist yet.
Result<std::uint64_t> available_bytes(const std::filesystem::path& p);

class InputFile {
public:
    InputFile() = default;
    ~InputFile();
    InputFile(InputFile&& o) noexcept;
    InputFile& operator=(InputFile&& o) noexcept;
    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;

    static Result<InputFile> open(const std::filesystem::path& path);
    // Opens a regular source file without following symlinks or reparse points
    // and without blocking on a FIFO/special file; fails with changed_during_read
    // if the path is now a link or non-regular file.
    static Result<InputFile> open_source(const std::filesystem::path& path);

    // Reads up to out.size() bytes at `offset`; returns bytes read (short only at EOF).
    Result<std::size_t> read_at(std::uint64_t offset, MutableByteSpan out) const;
    Status read_exact_at(std::uint64_t offset, MutableByteSpan out) const;
    Result<FileStamp> stamp() const;
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    void close() noexcept;
    NativeHandle handle_ = kInvalidHandle;
    std::filesystem::path path_;
    mutable std::atomic<std::uint64_t> max_read_{0};
};

// Whether `p` itself, not what a link there points to, is the file that `stamp`
// was taken from.
bool is_same_file(const std::filesystem::path& p, const FileStamp& stamp);

class OutputFile {
public:
    OutputFile() = default;
    ~OutputFile();
    OutputFile(OutputFile&& o) noexcept;
    OutputFile& operator=(OutputFile&& o) noexcept;
    OutputFile(const OutputFile&) = delete;
    OutputFile& operator=(const OutputFile&) = delete;

    // Creates a new, uniquely named temporary file next to `final_path`.
    static Result<OutputFile> create_temp_for(const std::filesystem::path& final_path);

    Status write(ByteSpan data);
    Status write_at(std::uint64_t offset, ByteSpan data);
    [[nodiscard]] std::uint64_t position() const noexcept { return pos_; }
    Status sync();
    // Flushes written data in [from, to) to disk and hints the OS page cache
    // that completed sequential write ranges no longer need to stay resident.
    Status flush_written(std::uint64_t from, std::uint64_t to);
    // For data that is read again soon. On Linux it waits until everything before
    // `from` is on disk, only starts to write [from, to), and leaves all of it in
    // the page cache; elsewhere it is flush_written().
    Status flush_before(std::uint64_t from, std::uint64_t to);
    // Flushes and closes the temporary file without committing or deleting it,
    // so another reader (e.g. post-write verification) can open `temp_path()`
    // before `commit()` moves it into place.
    Status sync_and_close();
    // Closes the open handle without syncing or committing, so alternate data
    // streams can be written onto `temp_path()` before `commit()`.
    void close_handle() noexcept { close(); }
    // Marks the file sparse: ranges never written read as zeros and occupy
    // no space (Windows needs the flag; POSIX file systems do this natively).
    Status set_sparse();
    // Sets the file length; growing a sparse file adds a hole.
    Status set_size(std::uint64_t size);
    // Best-effort hole punch over a known-zero range [offset, offset + length).
    // On macOS APFS, clears any blocks speculatively preallocated across skipped
    // sparse regions; aligns strictly inward to the filesystem block size so
    // adjacent written data is never disturbed.
    void punch_hole(std::uint64_t offset, std::uint64_t length) noexcept;
    // Closes and renames the temporary file to the final name. Fails with
    // already_exists when the target exists and overwrite is false. `durable`
    // flushes the data to the device first (power-loss safety); without it the
    // rename still never exposes a partially written file to other processes
    // or after this process is terminated.
    Status commit(bool overwrite, bool durable = true);
    // Commits like commit() and applies regular-file metadata on the same open
    // handle when possible (Windows: after FileRenameInfo; POSIX: before
    // link/rename). Falls back to apply_metadata() by path when needed.
    Status commit_with_metadata(bool overwrite, bool durable, const archive::Metadata& m,
                                const RestorePolicy& policy, bool parent_uncompressed,
                                std::vector<std::string>& meta_warnings);
    // Closes and deletes the temporary file (also done by the destructor if
    // the file was neither committed nor discarded).
    void discard() noexcept;

    [[nodiscard]] const std::filesystem::path& temp_path() const noexcept { return temp_; }
    [[nodiscard]] const std::filesystem::path& final_path() const noexcept { return final_; }

private:
    void close() noexcept;
    NativeHandle handle_ = kInvalidHandle;
    std::uint64_t pos_ = 0;
    std::filesystem::path temp_;
    std::filesystem::path final_;
    bool committed_ = false;
};

// Suffix of temporary files: "<final name>.<12 hex digits>.packer-tmp".
inline constexpr std::string_view kTempMarker = ".packer-tmp";

// A temporary file a killed earlier run left next to an output (crash
// recovery): removed, or kept with the reason.
struct Leftover {
    std::filesystem::path path;
    bool removed = false;
    std::string reason; // why it was kept
};

// Removes the temporary files left in `dir` for the outputs named in `names`
// (file names, one listing of `dir`). A temporary file a running process
// still writes is kept: Windows refuses to delete it (it is open without
// sharing), and on POSIX the writer holds an advisory lock on it.
std::vector<Leftover> remove_leftover_temporaries(const std::filesystem::path& dir,
                                                  const std::set<std::filesystem::path>& names);

// Fault injection for tests: a hook fails chosen file
// operations with an operating-system error code, as a full volume, a failing
// disk, or a denied permission would. Nothing in the CLI or the GUI installs
// one; without a hook every operation runs normally.
namespace testing {
enum class IoOp : std::uint8_t { open, read, create, write, list };
// Returns the error code (Windows: a system error; POSIX: an errno value) to
// fail the operation with, or 0 to run it. `offset` and `size` are 0 for
// open, create, and list.
using FaultHook =
    std::function<int(IoOp op, const std::filesystem::path& file, std::uint64_t offset, std::size_t size)>;
void set_fault_hook(FaultHook hook); // an empty hook removes it
// The error code that the hook chooses for this operation (0: none).
int injected(IoOp op, const std::filesystem::path& file, std::uint64_t offset = 0, std::size_t size = 0);
} // namespace testing

Status read_whole_file(const std::filesystem::path& path, Bytes& out, std::uint64_t max_size);
Status write_file_atomic(const std::filesystem::path& path, ByteSpan data, bool overwrite);

} // namespace packer::fs
