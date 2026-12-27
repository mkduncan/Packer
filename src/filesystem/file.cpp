#include "filesystem/file.hpp"

#include "core/platform.hpp"
#include "core/unicode.hpp"
#include "filesystem/metadata.hpp"
#include "filesystem/os.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <random>
#include <utility>
#include <vector>

#if defined(PACKER_OS_WINDOWS)
#include <windows.h>
#include <winioctl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/fs.h>
#include <sys/syscall.h>
#endif
#endif

namespace packer::fs {
namespace {

std::string random_suffix() {
    static std::atomic<std::uint64_t> counter{0};
    // Seed a per-thread splitmix64 state once from std::random_device instead of
    // invoking BCryptGenRandom on every extracted file; temp files are also opened
    // exclusively with retry and mixed with a monotonic global counter.
    thread_local std::uint64_t state = [] {
        std::uint64_t ent = 0;
        try {
            std::random_device rd;
            ent = (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
        } catch (...) { // NOLINT(bugprone-empty-catch): fallback to clock+counter; ent=0
        }
        return ent ^ static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    }();
    std::uint64_t r = state + ((counter.fetch_add(1, std::memory_order_relaxed) + 1) * 0x9E3779B97F4A7C15ULL);
    state = r;
    r = (r ^ (r >> 30)) * 0xBF58476D1CE4E5B9ULL;
    r = (r ^ (r >> 27)) * 0x94D049BB133111EBULL;
    r ^= r >> 31;
    static constexpr char hex[] = "0123456789abcdef";
    std::string s;
    s.reserve(12);
    for (int i = 0; i < 12; ++i)
        s.push_back(hex[(r >> (4 * i)) & 15]);
    return s;
}

std::atomic<bool> g_fault_enabled{false};
std::mutex g_fault_mutex;
testing::FaultHook& fault_hook() {
    static testing::FaultHook hook;
    return hook;
}

// The error code a test's fault hook chooses for this operation (0: none).
int injected(testing::IoOp op, const std::filesystem::path& p, std::uint64_t offset, std::size_t size) {
    if (!g_fault_enabled.load(std::memory_order_acquire))
        return 0;
    std::lock_guard lock(g_fault_mutex);
    return fault_hook() ? fault_hook()(op, p, offset, size) : 0;
}

std::unexpected<Error> fail_with(int code, std::string_view what, const std::filesystem::path& p) {
#if defined(PACKER_OS_WINDOWS)
    SetLastError(static_cast<DWORD>(code));
#else
    errno = code;
#endif
    return os::last_error(what, p);
}

#if !defined(PACKER_OS_WINDOWS)
constexpr bool is_not_supported(int err) noexcept {
#if defined(EOPNOTSUPP) && (EOPNOTSUPP != ENOTSUP)
    return err == ENOTSUP || err == EOPNOTSUPP;
#else
    return err == ENOTSUP;
#endif
}
#endif

} // namespace

void testing::set_fault_hook(FaultHook hook) {
    std::lock_guard lock(g_fault_mutex);
    fault_hook() = std::move(hook);
    g_fault_enabled.store(static_cast<bool>(fault_hook()), std::memory_order_release);
}

std::wstring to_native_long_path(const std::filesystem::path& p) {
#if defined(PACKER_OS_WINDOWS)
    if (p.is_absolute()) {
        const std::wstring& raw = p.native();
        if (raw.rfind(L"\\\\?\\", 0) == 0)
            return raw;
        const bool clean = raw.find(L'/') == std::wstring::npos && raw.find(L"\\.") == std::wstring::npos &&
                           !(raw.size() > 3 && raw.back() == L'\\');
        if (clean) {
            if (raw.size() >= 3 && raw[1] == L':' && raw[2] == L'\\' &&
                raw.find(L"\\\\") == std::wstring::npos)
                return L"\\\\?\\" + raw;
            if (raw.rfind(L"\\\\", 0) == 0 && raw.size() > 2 && raw.find(L"\\\\", 2) == std::wstring::npos)
                return L"\\\\?\\UNC\\" + raw.substr(2);
        }
    }
    std::error_code ec;
    std::filesystem::path abs = p.is_absolute() ? p : std::filesystem::absolute(p, ec);
    if (ec)
        abs = p;
    std::wstring w = abs.lexically_normal().native();
    for (auto& c : w)
        if (c == L'/')
            c = L'\\';
    if (w.rfind(L"\\\\?\\", 0) == 0)
        return w;
    if (w.rfind(L"\\\\", 0) == 0)
        return L"\\\\?\\UNC\\" + w.substr(2);
    return L"\\\\?\\" + w;
#else
    return p.wstring();
#endif
}

Result<std::uint64_t> available_bytes(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::path q = std::filesystem::absolute(p, ec);
    if (ec)
        q = p;
    for (PathKind k = probe(q);
         k != PathKind::directory && k != PathKind::redirect && q.has_parent_path() && q.parent_path() != q;
         k = probe(q))
        q = q.parent_path();
#if defined(PACKER_OS_WINDOWS)
    ULARGE_INTEGER avail{};
    if (!GetDiskFreeSpaceExW(to_native_long_path(q).c_str(), &avail, nullptr, nullptr))
        return os::last_error("cannot query the free space of", q);
    return static_cast<std::uint64_t>(avail.QuadPart);
#else
    struct statvfs s{};
    if (statvfs(q.c_str(), &s) != 0)
        return os::last_error("cannot query the free space of", q);
    return static_cast<std::uint64_t>(s.f_bavail) * s.f_frsize;
#endif
}

// ---------------------------------------------------------------- InputFile

InputFile::~InputFile() {
    close();
}
InputFile::InputFile(InputFile&& o) noexcept
    : handle_(std::exchange(o.handle_, kInvalidHandle)), path_(std::move(o.path_)),
      max_read_(o.max_read_.exchange(0, std::memory_order_relaxed)) {}
InputFile& InputFile::operator=(InputFile&& o) noexcept {
    if (this != &o) {
        close();
        handle_ = std::exchange(o.handle_, kInvalidHandle);
        path_ = std::move(o.path_);
        max_read_.store(o.max_read_.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
    }
    return *this;
}
bool InputFile::is_open() const noexcept {
    return handle_ != kInvalidHandle;
}

void InputFile::close() noexcept {
    if (handle_ == kInvalidHandle)
        return;
#if defined(PACKER_OS_WINDOWS)
    CloseHandle(handle_);
#else
#if defined(__linux__) && defined(POSIX_FADV_DONTNEED)
    // Pass a strictly finite length (never 0 / LLONG_MAX) so the kernel
    // cannot chase a concurrently growing file's EOF, and skip small files.
    const std::uint64_t advised = max_read_.exchange(0, std::memory_order_relaxed);
    if (advised >= (16u << 20)) {
        const auto cap = static_cast<std::uint64_t>(std::numeric_limits<off_t>::max());
        (void)::posix_fadvise(handle_, 0, static_cast<off_t>(std::min(advised, cap)), POSIX_FADV_DONTNEED);
    }
#endif
    ::close(handle_);
#endif
    handle_ = kInvalidHandle;
}

Result<InputFile> InputFile::open(const std::filesystem::path& path) {
    InputFile f;
    f.path_ = path;
    if (const int e = injected(testing::IoOp::open, path, 0, 0))
        return fail_with(e, "cannot open", path);
#if defined(PACKER_OS_WINDOWS)
    // Read-only; other processes may keep reading and writing (changes are
    // detected by stamp comparison). FILE_FLAG_OPEN_REPARSE_POINT is not used:
    // callers decide about links before opening content.
    HANDLE h = CreateFileW(to_native_long_path(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return os::last_error("cannot open", path);
    f.handle_ = h;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0)
        return os::last_error("cannot open", path);
    f.handle_ = fd;
#endif
    return f;
}

bool is_same_file(const std::filesystem::path& p, const FileStamp& stamp) {
    const auto f = InputFile::open_source(p);
    if (!f)
        return false;
    const auto s = f->stamp();
    return s && s->same_identity(stamp);
}

Result<InputFile> InputFile::open_source(const std::filesystem::path& path) {
    InputFile f;
    f.path_ = path;
    if (const int e = injected(testing::IoOp::open, path, 0, 0))
        return fail_with(e, "cannot open", path);
#if defined(PACKER_OS_WINDOWS)
    const std::wstring native = to_native_long_path(path);
    HANDLE h = CreateFileW(native.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) {
            const DWORD attrs = GetFileAttributesW(native.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES &&
                (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0)
                return make_error(ErrorCode::changed_during_read,
                                  "source file was replaced with a link or directory while archiving");
        }
        SetLastError(err);
        return os::last_error("cannot open", path);
    }
    f.handle_ = h;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info))
        return os::last_error("stat failed", path);
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0)
        return make_error(ErrorCode::changed_during_read,
                          "source file was replaced with a link or directory while archiving");
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ELOOP)
            return make_error(ErrorCode::changed_during_read,
                              "source file was replaced with a symbolic link while archiving");
        return os::last_error("cannot open", path);
    }
    f.handle_ = fd;
    struct stat st{};
    if (::fstat(fd, &st) != 0)
        return os::last_error("stat failed", path);
    if (!S_ISREG(st.st_mode))
        return make_error(ErrorCode::changed_during_read,
                          "source file was replaced with a non-regular file while archiving");
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && (flags & O_NONBLOCK) != 0)
        (void)::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
#endif
    return f;
}

Result<std::size_t> InputFile::read_at(std::uint64_t offset, MutableByteSpan out) const {
    if (const int e = injected(testing::IoOp::read, path_, offset, out.size()))
        return fail_with(e, "read failed", path_);
    std::size_t done = 0;
    while (done < out.size()) {
#if defined(PACKER_OS_WINDOWS)
        OVERLAPPED ov{};
        const std::uint64_t off = offset + done;
        ov.Offset = static_cast<DWORD>(off);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(out.size() - done, 1u << 30));
        DWORD got = 0;
        if (!ReadFile(handle_, out.data() + done, want, &got, &ov)) {
            if (GetLastError() == ERROR_HANDLE_EOF)
                break;
            return os::last_error("read failed", path_);
        }
#else
        const ssize_t got =
            ::pread(handle_, out.data() + done, out.size() - done, static_cast<off_t>(offset + done));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            return os::last_error("read failed", path_);
        }
#endif
        if (got == 0)
            break;
        done += static_cast<std::size_t>(got);
    }
    if (done > 0) {
        const std::uint64_t end = offset + done;
        std::uint64_t cur = max_read_.load(std::memory_order_relaxed);
        while (end > cur && !max_read_.compare_exchange_weak(cur, end, std::memory_order_relaxed)) {
        }
    }
    return done;
}

Status InputFile::read_exact_at(std::uint64_t offset, MutableByteSpan out) const {
    auto n = read_at(offset, out);
    if (!n)
        return std::unexpected(n.error());
    if (*n != out.size())
        return make_error(ErrorCode::corrupt, "unexpected end of file in '" + path_.generic_string() + "'");
    return {};
}

Result<FileStamp> InputFile::stamp() const {
    FileStamp s;
#if defined(PACKER_OS_WINDOWS)
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle_, &info))
        return os::last_error("stat failed", path_);
    s.size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    s.mtime_ns =
        os::filetime_to_unix_ns((static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
                                info.ftLastWriteTime.dwLowDateTime);
    FILE_BASIC_INFO basic{};
    if (GetFileInformationByHandleEx(handle_, FileBasicInfo, &basic, sizeof(basic)))
        s.change_ns = (basic.ChangeTime.QuadPart - 116444736000000000LL) * 100;
    s.volume = info.dwVolumeSerialNumber;
    s.file_id_lo = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    s.link_count = info.nNumberOfLinks;
#else
    struct stat st{};
    if (::fstat(handle_, &st) != 0)
        return os::last_error("stat failed", path_);
    s.size = static_cast<std::uint64_t>(st.st_size);
#if defined(PACKER_OS_MACOS)
    s.mtime_ns = st.st_mtimespec.tv_sec * 1000000000LL + st.st_mtimespec.tv_nsec;
    s.change_ns = st.st_ctimespec.tv_sec * 1000000000LL + st.st_ctimespec.tv_nsec;
#else
    s.mtime_ns = st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
    s.change_ns = st.st_ctim.tv_sec * 1000000000LL + st.st_ctim.tv_nsec;
#endif
    s.volume = static_cast<std::uint64_t>(st.st_dev);
    s.file_id_lo = static_cast<std::uint64_t>(st.st_ino);
    s.link_count = static_cast<std::uint32_t>(st.st_nlink);
#endif
    return s;
}

// --------------------------------------------------------------- OutputFile

OutputFile::~OutputFile() {
    if (!committed_)
        discard();
}
OutputFile::OutputFile(OutputFile&& o) noexcept
    : handle_(std::exchange(o.handle_, kInvalidHandle)), pos_(o.pos_), temp_(std::move(o.temp_)),
      final_(std::move(o.final_)), committed_(std::exchange(o.committed_, true)) {}
OutputFile& OutputFile::operator=(OutputFile&& o) noexcept {
    if (this != &o) {
        if (!committed_)
            discard();
        handle_ = std::exchange(o.handle_, kInvalidHandle);
        pos_ = o.pos_;
        temp_ = std::move(o.temp_);
        final_ = std::move(o.final_);
        committed_ = std::exchange(o.committed_, true);
    }
    return *this;
}

void OutputFile::close() noexcept {
    if (handle_ == kInvalidHandle)
        return;
#if defined(PACKER_OS_WINDOWS)
    CloseHandle(handle_);
#else
    ::close(handle_);
#endif
    handle_ = kInvalidHandle;
}

Result<OutputFile> OutputFile::create_temp_for(const std::filesystem::path& final_path) {
    OutputFile f;
    f.final_ = final_path;
    f.committed_ = false;
#if defined(PACKER_OS_WINDOWS)
    const std::wstring base = to_native_long_path(final_path);
    static constexpr wchar_t kWideTempMarker[] = L".packer-tmp";
#endif
    for (int attempt = 0; attempt < 16; ++attempt) {
        const std::string suffix = random_suffix();
        std::filesystem::path tmp = final_path;
        tmp += "." + suffix + std::string(kTempMarker);
        if (const int e = injected(testing::IoOp::create, final_path, 0, 0))
            return fail_with(e, "cannot create temporary file", tmp);
#if defined(PACKER_OS_WINDOWS)
        std::wstring tmp_w;
        tmp_w.reserve(base.size() + 1 + suffix.size() + (sizeof(kWideTempMarker) / sizeof(wchar_t)) - 1);
        tmp_w.append(base);
        tmp_w.push_back(L'.');
        for (const char ch : suffix)
            tmp_w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
        tmp_w.append(kWideTempMarker);
        // Share read-only (no write, no delete) so our own post-write verifier can
        // read the synced temporary file while no other process can modify or unlink it.
        HANDLE h =
            CreateFileW(tmp_w.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | DELETE,
                        FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS)
                continue;
            return os::last_error("cannot create temporary file", tmp);
        }
        f.handle_ = h;
#else
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST)
                continue;
            return os::last_error("cannot create temporary file", tmp);
        }
        // Marks the file as in use for remove_leftover_temporaries; the
        // lock ends with the process.
        ::flock(fd, LOCK_EX | LOCK_NB);
        f.handle_ = fd;
#endif
        f.temp_ = tmp;
        return f;
    }
    return make_error(ErrorCode::io,
                      "cannot create a unique temporary file next to '" + final_path.generic_string() + "'");
}

Status OutputFile::write_at(std::uint64_t offset, ByteSpan data) {
    if (const int e = injected(testing::IoOp::write, final_, offset, data.size()))
        return fail_with(e, "write failed", temp_);
    std::size_t done = 0;
    while (done < data.size()) {
#if defined(PACKER_OS_WINDOWS)
        OVERLAPPED ov{};
        const std::uint64_t off = offset + done;
        ov.Offset = static_cast<DWORD>(off);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(data.size() - done, 1u << 30));
        DWORD put = 0;
        if (!WriteFile(handle_, data.data() + done, want, &put, &ov))
            return os::last_error("write failed", temp_);
#else
        const ssize_t put =
            ::pwrite(handle_, data.data() + done, data.size() - done, static_cast<off_t>(offset + done));
        if (put < 0) {
            if (errno == EINTR)
                continue;
            return os::last_error("write failed", temp_);
        }
#endif
        if (put == 0)
            return make_error(ErrorCode::io, "write made no progress");
        done += static_cast<std::size_t>(put);
    }
    return {};
}

Status OutputFile::write(ByteSpan data) {
    PACKER_TRY_STATUS(write_at(pos_, data));
    pos_ += data.size();
    return {};
}

Status OutputFile::sync() {
#if defined(PACKER_OS_WINDOWS)
    if (!FlushFileBuffers(handle_))
        return os::last_error("flush failed", temp_);
#else
    if (::fsync(handle_) != 0)
        return os::last_error("fsync failed", temp_);
#endif
    return {};
}

Status OutputFile::flush_written(std::uint64_t from, std::uint64_t to) {
    if (handle_ == kInvalidHandle || to <= from)
        return {};
#if defined(PACKER_OS_WINDOWS)
    if (!FlushFileBuffers(handle_))
        return os::last_error("flush failed", temp_);
#elif defined(__linux__)
    const int fd = handle_;
    if (::fdatasync(fd) != 0)
        return os::last_error("fdatasync failed", temp_);
#if defined(POSIX_FADV_DONTNEED)
    (void)::posix_fadvise(fd, static_cast<off_t>(from), static_cast<off_t>(to - from), POSIX_FADV_DONTNEED);
#endif
#else
    if (::fsync(handle_) != 0)
        return os::last_error("fsync failed", temp_);
#endif
    return {};
}

Status OutputFile::flush_before(std::uint64_t from, std::uint64_t to) {
#if defined(__linux__)
    if (handle_ == kInvalidHandle || to <= from)
        return {};
    // A length of 0 would mean the whole file.
    if ((from == 0 || ::sync_file_range(handle_, 0, static_cast<off_t>(from),
                                        SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE |
                                            SYNC_FILE_RANGE_WAIT_AFTER) == 0) &&
        ::sync_file_range(handle_, static_cast<off_t>(from), static_cast<off_t>(to - from),
                          SYNC_FILE_RANGE_WRITE) == 0)
        return {};
    // A failed write is reported once only; anything else means that the file
    // system or the kernel does not offer the call.
    if (errno == EIO || errno == ENOSPC || errno == EDQUOT)
        return os::last_error("sync_file_range failed", temp_);
#endif
    return flush_written(from, to);
}

Status OutputFile::sync_and_close() {
    if (handle_ != kInvalidHandle) {
        PACKER_TRY_STATUS(sync());
        close();
    }
    return {};
}

Status OutputFile::set_sparse() {
#if defined(PACKER_OS_WINDOWS)
    DWORD got = 0;
    if (!DeviceIoControl(handle_, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &got, nullptr))
        return os::last_error("cannot mark sparse", temp_);
#endif
    return {};
}

Status OutputFile::set_size(std::uint64_t size) {
#if defined(PACKER_OS_WINDOWS)
    FILE_END_OF_FILE_INFO eof{};
    eof.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFileInformationByHandle(handle_, FileEndOfFileInfo, &eof, sizeof(eof)))
        return os::last_error("cannot set file size", temp_);
#else
    if (::ftruncate(handle_, static_cast<off_t>(size)) != 0)
        return os::last_error("cannot set file size", temp_);
#endif
    return {};
}

void OutputFile::punch_hole(std::uint64_t offset, std::uint64_t length) noexcept {
#if defined(__APPLE__) && defined(F_PUNCHHOLE)
    if (handle_ == kInvalidHandle || length == 0)
        return;
    const int fd = handle_;
    struct stat st{};
    std::uint64_t blk = 4096;
    if (::fstat(fd, &st) == 0 && st.st_blksize > 0)
        blk = static_cast<std::uint64_t>(st.st_blksize);
    const std::uint64_t end = (offset <= ~0ull - length) ? (offset + length) : ~0ull;
    const std::uint64_t rem = offset % blk;
    const std::uint64_t start =
        rem == 0 ? offset : (offset <= ~0ull - (blk - rem) ? offset + (blk - rem) : ~0ull);
    const std::uint64_t stop = end - (end % blk);
    if (stop <= start)
        return;
    struct fpunchhole ph{};
    ph.fp_flags = 0;
    ph.reserved = 0;
    ph.fp_offset = static_cast<off_t>(start);
    ph.fp_length = static_cast<off_t>(stop - start);
    (void)::fcntl(fd, F_PUNCHHOLE, &ph);
#else
    (void)offset;
    (void)length;
#endif
}

Status OutputFile::commit(bool overwrite, bool durable) {
#if defined(PACKER_OS_WINDOWS)
    const std::wstring dst = to_native_long_path(final_);
    if (handle_ != kInvalidHandle) {
        if (durable)
            PACKER_TRY_STATUS(sync());
        // Rename the still-open handle via FileRenameInfo so no gap exists between
        // verification and commit during which another process could modify or sweep
        // the temporary file (D-03).
        auto rename_open = [&](HANDLE h) -> bool {
            const std::size_t name_bytes = dst.size() * sizeof(wchar_t);
            const std::size_t info_bytes =
                offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t);
            alignas(FILE_RENAME_INFO) std::uint8_t stack_buf[1024];
            std::vector<std::uint8_t> heap_buf;
            std::uint8_t* raw = stack_buf;
            if (info_bytes > sizeof(stack_buf)) {
                heap_buf.resize(info_bytes, 0);
                raw = heap_buf.data();
            } else {
                std::memset(stack_buf, 0, info_bytes);
            }
            auto* info = reinterpret_cast<FILE_RENAME_INFO*>(raw);
            info->ReplaceIfExists = overwrite ? TRUE : FALSE;
            info->RootDirectory = nullptr;
            info->FileNameLength = static_cast<DWORD>(name_bytes);
            std::memcpy(info->FileName, dst.data(), name_bytes);
            return SetFileInformationByHandle(h, FileRenameInfo, info, static_cast<DWORD>(info_bytes)) !=
                   FALSE;
        };
        HANDLE h = handle_;
        if (rename_open(h)) {
            close();
            committed_ = true;
            return {};
        }
        const DWORD first_err = GetLastError();
        if (overwrite && first_err == ERROR_ACCESS_DENIED) {
            const DWORD attrs = GetFileAttributesW(dst.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES &&
                (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
                (attrs & FILE_ATTRIBUTE_READONLY) != 0) {
                if (SetFileAttributesW(dst.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY)) {
                    if (rename_open(h)) {
                        close();
                        committed_ = true;
                        return {};
                    }
                    const DWORD retry_err = GetLastError();
                    SetFileAttributesW(dst.c_str(), attrs);
                    SetLastError(retry_err);
                } else {
                    SetLastError(first_err);
                }
            } else {
                SetLastError(first_err);
            }
            return os::last_error("cannot move into place", final_);
        }
        if (first_err != ERROR_INVALID_FUNCTION && first_err != ERROR_NOT_SUPPORTED) {
            SetLastError(first_err);
            return os::last_error("cannot move into place", final_);
        }
        // Fallback only for filesystems that do not support FileRenameInfo.
        close();
    }
    // Write-through waits for the rename to reach the disk; only a durable
    // commit pays for that (one flush per extracted file otherwise).
    const DWORD flags = (durable ? MOVEFILE_WRITE_THROUGH : 0) | (overwrite ? MOVEFILE_REPLACE_EXISTING : 0);
    const std::wstring src = to_native_long_path(temp_);
    if (!MoveFileExW(src.c_str(), dst.c_str(), flags)) {
        const DWORD first_err = GetLastError();
        if (overwrite && first_err == ERROR_ACCESS_DENIED) {
            const DWORD attrs = GetFileAttributesW(dst.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES &&
                (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
                (attrs & FILE_ATTRIBUTE_READONLY) != 0) {
                if (SetFileAttributesW(dst.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY)) {
                    if (MoveFileExW(src.c_str(), dst.c_str(), flags)) {
                        committed_ = true;
                        return {};
                    }
                    const DWORD retry_err = GetLastError();
                    SetFileAttributesW(dst.c_str(), attrs);
                    SetLastError(retry_err);
                } else {
                    SetLastError(first_err);
                }
            } else {
                SetLastError(first_err);
            }
        }
        return os::last_error("cannot move into place", final_);
    }
#else
    // Keep the open descriptor and its flock(LOCK_EX) held across the rename/link
    // so remove_leftover_temporaries cannot sweep the temp file between verify and commit.
    if (handle_ != kInvalidHandle && durable)
        PACKER_TRY_STATUS(sync());
    if (!overwrite) {
        // link() fails atomically with EEXIST if the target exists; fall back
        // cleanly on filesystems that forbid hard links (e.g. FAT/exFAT/FUSE).
        if (::link(temp_.c_str(), final_.c_str()) == 0) {
            ::unlink(temp_.c_str());
        } else {
            const int le = errno;
            if (le == EPERM || is_not_supported(le) || le == EXDEV) {
                bool moved = false;
#if defined(__linux__) && defined(SYS_renameat2) && defined(RENAME_NOREPLACE)
                if (::syscall(SYS_renameat2, AT_FDCWD, temp_.c_str(), AT_FDCWD, final_.c_str(),
                              static_cast<unsigned>(RENAME_NOREPLACE)) == 0) {
                    moved = true;
                } else if (errno == EEXIST) {
                    return os::last_error("cannot move into place", final_);
                }
#endif
                if (!moved) {
                    struct stat st{};
                    if (::lstat(final_.c_str(), &st) == 0)
                        return make_error(ErrorCode::already_exists, "cannot move into place '" +
                                                                         os::display(final_) +
                                                                         "': target already exists");
                    if (::rename(temp_.c_str(), final_.c_str()) != 0)
                        return os::last_error("cannot move into place", final_);
                }
            } else {
                errno = le;
                return os::last_error("cannot move into place", final_);
            }
        }
    } else if (::rename(temp_.c_str(), final_.c_str()) != 0) {
        return os::last_error("cannot move into place", final_);
    }
    if (durable) {
        // Flush parent directory entry so the rename survives power loss.
        const std::filesystem::path dir =
            final_.has_parent_path() ? final_.parent_path() : std::filesystem::path(".");
        const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd >= 0) {
            (void)::fsync(dfd);
            ::close(dfd);
        }
    }
    close();
#endif
    committed_ = true;
    return {};
}

Status OutputFile::commit_with_metadata(bool overwrite, bool durable, const archive::Metadata& m,
                                        const RestorePolicy& policy, bool parent_uncompressed,
                                        std::vector<std::string>& meta_warnings) {
    meta_warnings.clear();
#if defined(PACKER_OS_WINDOWS)
    const std::wstring dst = to_native_long_path(final_);
    if (handle_ != kInvalidHandle) {
        if (durable)
            PACKER_TRY_STATUS(sync());
        auto rename_open = [&](HANDLE h) -> bool {
            const std::size_t name_bytes = dst.size() * sizeof(wchar_t);
            const std::size_t info_bytes =
                offsetof(FILE_RENAME_INFO, FileName) + name_bytes + sizeof(wchar_t);
            alignas(FILE_RENAME_INFO) std::uint8_t stack_buf[1024];
            std::vector<std::uint8_t> heap_buf;
            std::uint8_t* raw = stack_buf;
            if (info_bytes > sizeof(stack_buf)) {
                heap_buf.resize(info_bytes, 0);
                raw = heap_buf.data();
            } else {
                std::memset(stack_buf, 0, info_bytes);
            }
            auto* info = reinterpret_cast<FILE_RENAME_INFO*>(raw);
            info->ReplaceIfExists = overwrite ? TRUE : FALSE;
            info->RootDirectory = nullptr;
            info->FileNameLength = static_cast<DWORD>(name_bytes);
            std::memcpy(info->FileName, dst.data(), name_bytes);
            return SetFileInformationByHandle(h, FileRenameInfo, info, static_cast<DWORD>(info_bytes)) !=
                   FALSE;
        };
        HANDLE h = handle_;
        bool renamed = rename_open(h);
        if (!renamed) {
            const DWORD first_err = GetLastError();
            if (overwrite && first_err == ERROR_ACCESS_DENIED) {
                const DWORD attrs = GetFileAttributesW(dst.c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES &&
                    (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
                    (attrs & FILE_ATTRIBUTE_READONLY) != 0) {
                    if (SetFileAttributesW(dst.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY)) {
                        if (rename_open(h)) {
                            renamed = true;
                        } else {
                            const DWORD retry_err = GetLastError();
                            SetFileAttributesW(dst.c_str(), attrs);
                            SetLastError(retry_err);
                            return os::last_error("cannot move into place", final_);
                        }
                    } else {
                        SetLastError(first_err);
                        return os::last_error("cannot move into place", final_);
                    }
                } else {
                    SetLastError(first_err);
                    return os::last_error("cannot move into place", final_);
                }
            } else if (first_err != ERROR_INVALID_FUNCTION && first_err != ERROR_NOT_SUPPORTED) {
                SetLastError(first_err);
                return os::last_error("cannot move into place", final_);
            }
        }
        if (renamed) {
            const bool applied =
                apply_metadata_to_handle(h, final_, m, policy, parent_uncompressed, meta_warnings);
            close();
            committed_ = true;
            if (!applied)
                meta_warnings = apply_metadata(final_, m, archive::EntryType::file, policy);
            return {};
        }
        // Fallback only for filesystems that do not support FileRenameInfo.
        close();
    }
    PACKER_TRY_STATUS(commit(overwrite, durable));
    meta_warnings = apply_metadata(final_, m, archive::EntryType::file, policy);
    return {};
#else
    bool applied = false;
    if (handle_ != kInvalidHandle)
        applied = apply_metadata_to_handle(handle_, final_, m, policy, parent_uncompressed, meta_warnings);
    PACKER_TRY_STATUS(commit(overwrite, durable));
    if (!applied)
        meta_warnings = apply_metadata(final_, m, archive::EntryType::file, policy);
    return {};
#endif
}

void OutputFile::discard() noexcept {
    close();
    if (!temp_.empty() && !committed_) {
#if defined(PACKER_OS_WINDOWS)
        try {
            DeleteFileW(to_native_long_path(temp_).c_str());
        } catch (...) {
            DeleteFileW(temp_.c_str());
        }
#else
        ::unlink(temp_.c_str());
#endif
    }
    committed_ = true;
}

std::vector<Leftover> remove_leftover_temporaries(const std::filesystem::path& dir,
                                                  const std::set<std::filesystem::path>& names) {
    std::vector<Leftover> found;
    using string_type = std::filesystem::path::string_type;
    const string_type marker = std::filesystem::path(kTempMarker).native();
    std::error_code ec;
#if defined(PACKER_OS_WINDOWS)
    const std::filesystem::path root = to_native_long_path(dir);
#else
    const std::filesystem::path& root = dir;
#endif
    for (auto it = std::filesystem::directory_iterator(root, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        // "<name>.<12 hex digits>.packer-tmp"
        const string_type n = it->path().filename().native();
        if (n.size() < marker.size() + 13 || n.compare(n.size() - marker.size(), marker.size(), marker) != 0)
            continue;
        const std::size_t dot = n.size() - marker.size() - 13;
        if (n[dot] != '.')
            continue;
        bool hex = true;
        for (std::size_t i = dot + 1; i < dot + 13; ++i)
            hex = hex && ((n[i] >= '0' && n[i] <= '9') || (n[i] >= 'a' && n[i] <= 'f'));
        if (!hex || !names.contains(std::filesystem::path(n.substr(0, dot))))
            continue;
        Leftover l;
        l.path = (dir / std::filesystem::path(n)).generic_string<std::filesystem::path::value_type>();
#if defined(PACKER_OS_WINDOWS)
        if (DeleteFileW(it->path().c_str()))
            l.removed = true;
        else if (GetLastError() == ERROR_SHARING_VIOLATION)
            l.reason = "in use by another process";
        else
            l.reason = os::last_error("cannot remove", l.path).error().message;
#else
        const int fd = ::open(it->path().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            l.reason = os::last_error("cannot open", l.path).error().message;
        } else {
            if (::flock(fd, LOCK_EX | LOCK_NB) != 0)
                l.reason = "in use by another process";
            else if (::unlink(it->path().c_str()) == 0)
                l.removed = true;
            else
                l.reason = os::last_error("cannot remove", l.path).error().message;
            ::close(fd);
        }
#endif
        found.push_back(std::move(l));
    }
    return found;
}

Status read_whole_file(const std::filesystem::path& path, Bytes& out, std::uint64_t max_size) {
    PACKER_TRY_ASSIGN(InputFile f, InputFile::open(path));
    PACKER_TRY_ASSIGN(FileStamp st, f.stamp());
    if (st.size > max_size)
        return make_error(ErrorCode::limit_exceeded,
                          "file '" + path.generic_string() + "' exceeds size limit");
    out.resize(static_cast<std::size_t>(st.size));
    return f.read_exact_at(0, out);
}

Status write_file_atomic(const std::filesystem::path& path, ByteSpan data, bool overwrite) {
    PACKER_TRY_ASSIGN(OutputFile f, OutputFile::create_temp_for(path));
    PACKER_TRY_STATUS(f.write(data));
    return f.commit(overwrite);
}

} // namespace packer::fs
