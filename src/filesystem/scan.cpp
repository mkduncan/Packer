#include "filesystem/scan.hpp"

#include "core/unicode.hpp"
#include "filesystem/file.hpp"
#include "filesystem/os.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <set>

#if defined(_WIN32)
#include <atomic>
#include <mutex>
#include <windows.h>
#include <winioctl.h>
#else
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#if defined(__linux__)
#include <sys/xattr.h>
#endif
#endif

namespace packer::fs {

bool glob_match(std::string_view p, std::string_view s) noexcept {
    auto lower = [](char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); };
    std::size_t pi = 0, si = 0, star = std::string_view::npos, mark = 0;
    while (si < s.size()) {
        if (pi < p.size() && p[pi] == '?') {
            ++pi;
            ++si;
            while (si < s.size() && (static_cast<unsigned char>(s[si]) & 0xC0) == 0x80)
                ++si; // the rest of a UTF-8 character
        } else if (pi < p.size() && p[pi] != '*' && lower(p[pi]) == lower(s[si])) {
            ++pi;
            ++si;
        } else if (pi < p.size() && p[pi] == '*') {
            star = pi++;
            mark = si;
        } else if (star != std::string_view::npos) {
            pi = star + 1;
            si = ++mark;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*')
        ++pi;
    return pi == p.size();
}

namespace {

using archive::Entry;
using archive::EntryType;
using archive::NameEncoding;

// The path in the archive of an item named `name` under `parent` (0 = top level).
std::string archive_path(const std::vector<ScanEntry>& entries, std::uint64_t parent, std::string_view name) {
    std::vector<std::string> parts;
    parts.push_back(unicode::to_display_utf8(name));
    std::size_t total = parts.back().size();
    for (auto cur = parent; cur != 0; cur = entries[static_cast<std::size_t>(cur - 1)].entry.parent) {
        parts.push_back(unicode::to_display_utf8(entries[static_cast<std::size_t>(cur - 1)].entry.name));
        total += 1 + parts.back().size();
    }
    std::string p;
    p.reserve(total);
    for (std::size_t i = parts.size(); i-- > 0;) {
        if (i + 1 < parts.size())
            p += '/';
        p += parts[i];
    }
    return p;
}

// Whether an item is left out; recorded in `r.excluded` with its reason.
bool excluded(const ScanOptions& o, ScanResult& r, std::uint64_t parent, std::string_view name,
              bool directory) {
    std::string reason;
    for (const auto& g : o.exclude)
        if (glob_match(g, name)) {
            reason = "excluded by the pattern '" + unicode::to_display_utf8(g) + "'";
            break;
        }
    if (reason.empty() && !o.exclude_rule)
        return false;
    std::string path = archive_path(r.entries, parent, name);
    if (reason.empty())
        reason = o.exclude_rule(path, directory);
    if (reason.empty())
        return false;
    r.excluded.push_back({std::move(path), std::move(reason), directory});
    return true;
}

#if defined(_WIN32)

// REPARSE_DATA_BUFFER is declared only in the DDK headers.
struct ReparseBuffer {
    struct SymlinkData {
        USHORT substitute_offset, substitute_length, print_offset, print_length;
        ULONG flags;
        WCHAR path[1];
    };
    struct MountData {
        USHORT substitute_offset, substitute_length, print_offset, print_length;
        WCHAR path[1];
    };
    ULONG tag;
    USHORT data_length;
    USHORT reserved;
    union {
        SymlinkData symlink;
        MountData mount;
    };
};

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Handle() {
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
};

Result<std::string> read_link_target(const std::filesystem::path& p, DWORD tag) {
    Handle f;
    f.h = CreateFileW(to_native_long_path(p).c_str(), FILE_READ_ATTRIBUTES,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (f.h == INVALID_HANDLE_VALUE)
        return os::last_error("cannot open link", p);
    alignas(8) std::uint8_t buf[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
    DWORD got = 0;
    if (!DeviceIoControl(f.h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf, sizeof(buf), &got, nullptr))
        return os::last_error("cannot read link", p);
    if (got < offsetof(ReparseBuffer, symlink))
        return make_error(ErrorCode::corrupt, "malformed reparse data");
    const auto* rb = reinterpret_cast<const ReparseBuffer*>(buf);
    if (rb->tag != tag)
        return make_error(ErrorCode::changed_during_read, "link changed while scanning");
    const WCHAR* base = nullptr;
    std::size_t header = 0;
    USHORT off = 0, len = 0;
    if (tag == IO_REPARSE_TAG_SYMLINK) {
        header = offsetof(ReparseBuffer, symlink) + offsetof(ReparseBuffer::SymlinkData, path);
        if (got < header)
            return make_error(ErrorCode::corrupt, "malformed reparse data");
        base = rb->symlink.path;
        off = rb->symlink.substitute_offset;
        len = rb->symlink.substitute_length;
    } else {
        header = offsetof(ReparseBuffer, mount) + offsetof(ReparseBuffer::MountData, path);
        if (got < header)
            return make_error(ErrorCode::corrupt, "malformed reparse data");
        base = rb->mount.path;
        off = rb->mount.substitute_offset;
        len = rb->mount.substitute_length;
    }
    if (header > got || off > got - header || len > got - header - off || (off % sizeof(WCHAR)) != 0 ||
        (len % sizeof(WCHAR)) != 0)
        return make_error(ErrorCode::corrupt, "malformed reparse data");
    const std::size_t off_chars = static_cast<std::size_t>(off) / sizeof(WCHAR);
    const std::size_t len_chars = static_cast<std::size_t>(len) / sizeof(WCHAR);
    return unicode::wide_to_wtf8(std::wstring_view(base + off_chars, len_chars));
}

std::optional<Bytes> read_security(const std::filesystem::path& p) {
    const std::wstring n = to_native_long_path(p);
    const SECURITY_INFORMATION si =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    DWORD need = 0;
    GetFileSecurityW(n.c_str(), si, nullptr, 0, &need);
    if (need == 0)
        return std::nullopt;
    Bytes sd(need);
    if (!GetFileSecurityW(n.c_str(), si, sd.data(), need, &need))
        return std::nullopt;
    sd.resize(GetSecurityDescriptorLength(sd.data()));
    return sd;
}

std::atomic<bool> g_alt_stream_fault_enabled{false};
std::mutex g_alt_stream_fault_mutex;
testing::AltStreamFaultHook& alt_stream_fault_hook() {
    static testing::AltStreamFaultHook hook;
    return hook;
}

// A listing that fails part way is an error, not a shorter list: the streams
// not listed would be left out of the archive without a word.
Result<std::vector<AltStreamSource>> read_alt_streams(const std::filesystem::path& p) {
    if (g_alt_stream_fault_enabled.load(std::memory_order_acquire)) {
        int code = 0;
        {
            std::lock_guard lock(g_alt_stream_fault_mutex);
            if (alt_stream_fault_hook())
                code = alt_stream_fault_hook()(p);
        }
        if (code != 0) {
            SetLastError(static_cast<DWORD>(code));
            return os::last_error("cannot list alternate streams", p);
        }
    }
    std::vector<AltStreamSource> out;
    WIN32_FIND_STREAM_DATA d;
    HANDLE h = FindFirstStreamW(to_native_long_path(p).c_str(), FindStreamInfoStandard, &d, 0);
    if (h == INVALID_HANDLE_VALUE) {
        // No named streams, or a file system without them.
        const DWORD err = GetLastError();
        if (err == ERROR_HANDLE_EOF || err == ERROR_INVALID_FUNCTION || err == ERROR_INVALID_PARAMETER ||
            err == ERROR_NOT_SUPPORTED)
            return out;
        return os::last_error("cannot list alternate streams", p);
    }
    do {
        std::wstring_view name(d.cStreamName);
        // "::$DATA" is the unnamed main stream.
        if (name == L"::$DATA" || !name.starts_with(L":") || !name.ends_with(L":$DATA"))
            continue;
        name = name.substr(1, name.size() - 1 - 6);
        out.push_back({unicode::wide_to_wtf8(name), static_cast<std::uint64_t>(d.StreamSize.QuadPart)});
    } while (FindNextStreamW(h, &d));
    if (GetLastError() != ERROR_HANDLE_EOF) {
        auto e = os::last_error("cannot list alternate streams", p);
        FindClose(h);
        return std::unexpected(e.error());
    }
    FindClose(h);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    return out;
}

// Allocated (non-hole) ranges of a sparse file.
std::vector<std::pair<std::uint64_t, std::uint64_t>> read_sparse_ranges(const std::filesystem::path& p,
                                                                        std::uint64_t size) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    HANDLE h = CreateFileW(to_native_long_path(p).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return out;
    FILE_ALLOCATED_RANGE_BUFFER query{}, ranges[64];
    query.FileOffset.QuadPart = 0;
    query.Length.QuadPart = static_cast<LONGLONG>(size);
    for (;;) {
        DWORD got = 0;
        const BOOL ok = DeviceIoControl(h, FSCTL_QUERY_ALLOCATED_RANGES, &query, sizeof(query), ranges,
                                        sizeof(ranges), &got, nullptr);
        if (!ok && GetLastError() != ERROR_MORE_DATA) {
            out.clear();
            break;
        }
        const DWORD n = got / sizeof(FILE_ALLOCATED_RANGE_BUFFER);
        for (DWORD i = 0; i < n; ++i) {
            const auto off = static_cast<std::uint64_t>(ranges[i].FileOffset.QuadPart);
            const auto len =
                std::min(static_cast<std::uint64_t>(ranges[i].Length.QuadPart), size - std::min(size, off));
            if (len)
                out.emplace_back(off, len);
        }
        if (ok || n == 0)
            break;
        const auto next = ranges[n - 1].FileOffset.QuadPart + ranges[n - 1].Length.QuadPart;
        query.Length.QuadPart = static_cast<LONGLONG>(size) - next;
        query.FileOffset.QuadPart = next;
        if (query.Length.QuadPart <= 0)
            break;
    }
    CloseHandle(h);
    return out;
}

std::uint64_t ft64(const FILETIME& f) {
    return (static_cast<std::uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
}

class Scanner {
public:
    Scanner(const ScanOptions& o, std::stop_token stop, const ScanProgress& progress)
        : o_(o), stop_(std::move(stop)), progress_(progress) {}

    Status add(const std::filesystem::path& p, std::uint64_t parent, std::string_view name_override = {}) {
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW(to_native_long_path(p).c_str(), GetFileExInfoStandard, &a))
            return os::last_error("cannot read", p);
        WIN32_FIND_DATAW fd{};
        fd.dwFileAttributes = a.dwFileAttributes;
        fd.ftCreationTime = a.ftCreationTime;
        fd.ftLastAccessTime = a.ftLastAccessTime;
        fd.ftLastWriteTime = a.ftLastWriteTime;
        fd.nFileSizeHigh = a.nFileSizeHigh;
        fd.nFileSizeLow = a.nFileSizeLow;
        if (excluded(o_, r_, parent,
                     name_override.empty() ? unicode::wide_to_wtf8(p.filename().native())
                                           : std::string(name_override),
                     (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                         !(a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)))
            return {};
        if (a.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            WIN32_FIND_DATAW f2;
            HANDLE h = FindFirstFileExW(to_native_long_path(p).c_str(), FindExInfoBasic, &f2,
                                        FindExSearchNameMatch, nullptr, 0);
            if (h != INVALID_HANDLE_VALUE) {
                fd.dwReserved0 = f2.dwReserved0;
                FindClose(h);
            }
        }
        if (const auto self = visit(p, fd, parent, name_override))
            walk(p, *self);
        return {};
    }

    ScanResult take() { return std::move(r_); }

private:
    void issue(const std::filesystem::path& p, std::string msg, bool skipped = true, bool unseen = false) {
        r_.issues.push_back({os::display(p), std::move(msg), skipped, unseen});
    }

    // The item is archived without the streams that could not be listed.
    void alt_streams(const std::filesystem::path& p, ScanEntry& se) {
        auto s = read_alt_streams(p);
        if (s) {
            se.alt_streams = std::move(*s);
        } else {
            se.alt_streams_failed = true;
            issue(p, s.error().message + "; archived without its alternate streams", false);
        }
    }

    // Records one item; returns the parent reference of a directory whose
    // children are to be listed next.
    std::optional<std::uint64_t> visit(const std::filesystem::path& p, const WIN32_FIND_DATAW& fd,
                                       std::uint64_t parent, std::string_view name) {
        if (stop_.stop_requested())
            return {};
        ScanEntry se;
        se.source = p;
        Entry& e = se.entry;
        e.parent = parent;
        e.name = name.empty() ? unicode::wide_to_wtf8(p.filename().native()) : std::string(name);
        e.name_encoding = unicode::is_valid_utf8(e.name) ? NameEncoding::utf8 : NameEncoding::wtf8;
        e.meta.win_attributes = fd.dwFileAttributes;
        e.meta.mtime_ns = os::filetime_to_unix_ns(ft64(fd.ftLastWriteTime));
        e.meta.btime_ns = os::filetime_to_unix_ns(ft64(fd.ftCreationTime));
        if (o_.capture_atime)
            e.meta.atime_ns = os::filetime_to_unix_ns(ft64(fd.ftLastAccessTime));
        const bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        const bool reparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        const DWORD tag = fd.dwReserved0;
        if (o_.capture_security)
            e.meta.security_descriptor = read_security(p);
        if (reparse && (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT)) {
            auto target = read_link_target(p, tag);
            if (!target) {
                issue(p, target.error().message);
                return {};
            }
            e.type = EntryType::symlink;
            e.link_kind = tag == IO_REPARSE_TAG_MOUNT_POINT ? archive::LinkKind::junction
                          : is_dir                          ? archive::LinkKind::symlink_dir
                                                            : archive::LinkKind::symlink_file;
            e.link_target = std::move(*target);
            ++r_.links;
            push(std::move(se));
            return {};
        }
        if (is_dir) {
            e.type = EntryType::directory;
            if (o_.capture_alt_streams)
                alt_streams(p, se);
            ++r_.directories;
            return push(std::move(se));
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DEVICE) {
            issue(p, "device file skipped");
            return {};
        }
        e.type = EntryType::file;
        e.size = (static_cast<std::uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        // Capture volume and file index without following reparse points so
        // creation can detect a source swapped for a link or another file.
        if (HANDLE ih = CreateFileW(to_native_long_path(p).c_str(), 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            ih != INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION bi{};
            if (GetFileInformationByHandle(ih, &bi) &&
                (bi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0) {
                FileStamp st;
                st.size = (static_cast<std::uint64_t>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
                st.mtime_ns = os::filetime_to_unix_ns(ft64(bi.ftLastWriteTime));
                st.volume = bi.dwVolumeSerialNumber;
                st.file_id_lo = (static_cast<std::uint64_t>(bi.nFileIndexHigh) << 32) | bi.nFileIndexLow;
                st.link_count = bi.nNumberOfLinks;
                se.stamp = st;
            }
            CloseHandle(ih);
        }
        if (o_.capture_alt_streams)
            alt_streams(p, se);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) {
            e.meta.sparse_data_ranges = read_sparse_ranges(p, e.size);
            // An empty list means "all hole"; record one empty range so the
            // file is still restored as sparse.
            if (e.meta.sparse_data_ranges.empty())
                e.meta.sparse_data_ranges.emplace_back(0, 0);
        }
        ++r_.files;
        r_.total_bytes += e.size;
        for (const auto& a : se.alt_streams)
            r_.total_bytes += a.size;
        push(std::move(se));
        return {};
    }

    // Returns the archive parent reference (index + 1) of the new entry.
    std::uint64_t push(ScanEntry se) {
        r_.entries.push_back(std::move(se));
        if (progress_ && (r_.entries.size() & 1023) == 0)
            progress_(r_.entries.size(), r_.total_bytes);
        return r_.entries.size();
    }

    using Children = std::vector<std::pair<std::wstring, WIN32_FIND_DATAW>>;

    // The directory's children, sorted.
    Children list(const std::filesystem::path& dir) {
        const std::wstring pattern = to_native_long_path(dir) + L"\\*";
        WIN32_FIND_DATAW fd;
        const int fault = testing::injected(testing::IoOp::list, dir);
        HANDLE h = fault != 0 ? INVALID_HANDLE_VALUE
                              : FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                                 nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) {
            if (fault != 0)
                SetLastError(static_cast<DWORD>(fault));
            const DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND)
                issue(dir, os::last_error("cannot list directory", dir).error().message, false, true);
            return {};
        }
        Children children;
        do {
            const std::wstring_view n(fd.cFileName);
            if (n == L"." || n == L"..")
                continue;
            children.emplace_back(std::wstring(n), fd);
        } while (FindNextFileW(h, &fd));
        // Any other end is a failed listing; the entries not listed would be
        // left out without a word.
        if (GetLastError() != ERROR_NO_MORE_FILES)
            issue(dir, os::last_error("cannot list directory", dir).error().message + "; listing incomplete",
                  false, true);
        FindClose(h);
        // Deterministic order: by UTF-16 code units.
        std::sort(children.begin(), children.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        return children;
    }

    // Depth first, each directory's children in sorted order. The pending
    // directories are kept on the heap: a tree a thousand levels deep must
    // not exhaust the thread's stack.
    void walk(const std::filesystem::path& root, std::uint64_t root_self) {
        struct Frame {
            std::filesystem::path dir;
            std::uint64_t self;
            Children children;
            std::size_t next = 0;
        };
        std::vector<Frame> stack;
        stack.push_back({root, root_self, list(root)});
        while (!stack.empty()) {
            if (stop_.stop_requested())
                return;
            Frame& f = stack.back();
            if (f.next == f.children.size()) {
                stack.pop_back();
                continue;
            }
            const auto& [n, d] = f.children[f.next++];
            const std::uint64_t self = f.self;
            const std::string name = unicode::wide_to_wtf8(n);
            if (excluded(o_, r_, self, name,
                         (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                             !(d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)))
                continue;
            std::filesystem::path child = f.dir / n;
            // The listing comes from the parent's directory index, which NTFS
            // updates lazily (directory times and sizes of files being written
            // can lag); the file's own record is authoritative.
            WIN32_FIND_DATAW cur = d;
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (GetFileAttributesExW(to_native_long_path(child).c_str(), GetFileExInfoStandard, &a)) {
                cur.dwFileAttributes = a.dwFileAttributes;
                cur.ftCreationTime = a.ftCreationTime;
                cur.ftLastAccessTime = a.ftLastAccessTime;
                cur.ftLastWriteTime = a.ftLastWriteTime;
                cur.nFileSizeHigh = a.nFileSizeHigh;
                cur.nFileSizeLow = a.nFileSizeLow;
            }
            if (const auto sub = visit(child, cur, self, name)) {
                Children grand = list(child);
                stack.push_back({std::move(child), *sub, std::move(grand)});
            }
        }
    }

    const ScanOptions& o_;
    std::stop_token stop_;
    const ScanProgress& progress_;
    ScanResult r_;
};

#else // POSIX

#if defined(SEEK_DATA) && defined(SEEK_HOLE)
// Allocated (non-hole) ranges of a sparse file via SEEK_DATA / SEEK_HOLE.
// Returns std::nullopt when the filesystem does not support hole queries or
// the file has no holes.
std::optional<std::vector<std::pair<std::uint64_t, std::uint64_t>>>
read_sparse_ranges_posix(const std::filesystem::path& p, std::uint64_t size) {
    if (size == 0)
        return std::nullopt;
    const int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0)
        return std::nullopt;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    off_t cur = 0;
    const off_t end = static_cast<off_t>(size);
    bool supported = true;
    while (cur < end) {
        errno = 0;
        const off_t data_off = ::lseek(fd, cur, SEEK_DATA);
        if (data_off < 0) {
            if (errno == ENXIO || !out.empty())
                break; // only holes remain up to EOF
            supported = false;
            break;
        }
        if (data_off >= end)
            break;
        const off_t hole_off = ::lseek(fd, data_off, SEEK_HOLE);
        if (hole_off < 0) {
            if (errno == ENXIO) {
                const auto off = static_cast<std::uint64_t>(data_off);
                if (size > off)
                    out.emplace_back(off, size - off);
                break;
            }
            supported = false;
            break;
        }
        if (hole_off <= data_off) {
            supported = false;
            break;
        }
        const auto off = static_cast<std::uint64_t>(data_off);
        const auto hi = std::min<std::uint64_t>(static_cast<std::uint64_t>(hole_off), size);
        if (hi > off)
            out.emplace_back(off, hi - off);
        cur = hole_off;
    }
    ::close(fd);
    if (!supported)
        return std::nullopt;
    if (out.size() == 1 && out[0].first == 0 && out[0].second == size)
        return std::nullopt;
    if (out.empty())
        out.emplace_back(0, 0); // all-hole sparse file
    return out;
}
#endif

template <typename Id, typename Record, typename LookupFn, typename ExtractFn>
std::optional<std::string> lookup_posix_id_name(Id id, int size_hint_key, LookupFn lookup,
                                                ExtractFn extract) {
    const long hint = ::sysconf(size_hint_key);
    std::size_t cap = hint > 0 ? static_cast<std::size_t>(hint) : 4096u;
    cap = std::clamp<std::size_t>(cap, 1024u, 1u << 20);
    std::vector<char> buf(cap);
    Record rec{};
    Record* res = nullptr;
    for (int tries = 0; tries < 8;) {
        errno = 0;
        const int err = lookup(id, &rec, buf.data(), buf.size(), &res);
        if (err == 0) {
            const char* name = res ? extract(res) : nullptr;
            return name ? std::optional<std::string>(name) : std::nullopt;
        }
        if (err == EINTR || (err < 0 && errno == EINTR)) {
            ++tries;
            continue;
        }
        if ((err == ERANGE || (err < 0 && errno == ERANGE)) && buf.size() < (1u << 20)) {
            buf.resize(std::min<std::size_t>(buf.size() * 2, 1u << 20));
            continue;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

std::optional<std::string> lookup_user_name(uid_t uid) {
    return lookup_posix_id_name<uid_t, passwd>(uid, _SC_GETPW_R_SIZE_MAX, ::getpwuid_r,
                                               [](const passwd* r) { return r->pw_name; });
}

std::optional<std::string> lookup_group_name(gid_t gid) {
    return lookup_posix_id_name<gid_t, group>(gid, _SC_GETGR_R_SIZE_MAX, ::getgrgid_r,
                                              [](const group* r) { return r->gr_name; });
}

class Scanner {
public:
    Scanner(const ScanOptions& o, std::stop_token stop, const ScanProgress& progress)
        : o_(o), stop_(std::move(stop)), progress_(progress) {}

    Status add(const std::filesystem::path& p, std::uint64_t parent, std::string_view name_override = {}) {
        struct stat st{};
        if (lstat(p.c_str(), &st) != 0)
            return os::last_error("cannot read", p);
        if (excluded(o_, r_, parent,
                     name_override.empty() ? p.filename().native() : std::string(name_override),
                     S_ISDIR(st.st_mode)))
            return {};
        if (const auto dir = visit(p, st, parent, name_override))
            walk(p, *dir);
        return {};
    }
    ScanResult take() { return std::move(r_); }

private:
    void issue(const std::filesystem::path& p, std::string msg, bool skipped = true, bool unseen = false) {
        r_.issues.push_back({os::display(p), std::move(msg), skipped, unseen});
    }

    static std::int64_t ns(const struct timespec& t) {
        return static_cast<std::int64_t>(t.tv_sec) * 1000000000LL + t.tv_nsec;
    }

    using DirId = std::pair<std::uint64_t, std::uint64_t>;
    struct Dir {
        std::uint64_t self;
        DirId id;
    };

    // Records one item; returns a directory whose children are to be listed
    // next (it stays among the ancestors until they are).
    std::optional<Dir> visit(const std::filesystem::path& p, const struct stat& st, std::uint64_t parent,
                             std::string_view name) {
        if (stop_.stop_requested())
            return {};
        ScanEntry se;
        se.source = p;
        Entry& e = se.entry;
        e.parent = parent;
        e.name = name.empty() ? p.filename().native() : std::string(name);
        e.name_encoding = unicode::is_valid_utf8(e.name) ? NameEncoding::utf8 : NameEncoding::raw_bytes;
        e.meta.posix_mode = static_cast<std::uint32_t>(st.st_mode & 07777);
#if defined(__APPLE__)
        e.meta.mtime_ns = ns(st.st_mtimespec);
        e.meta.btime_ns = ns(st.st_birthtimespec);
        if (o_.capture_atime)
            e.meta.atime_ns = ns(st.st_atimespec);
#else
        e.meta.mtime_ns = ns(st.st_mtim);
        if (o_.capture_atime)
            e.meta.atime_ns = ns(st.st_atim);
#endif
        if (o_.capture_ownership) {
            e.meta.uid = static_cast<std::uint32_t>(st.st_uid);
            e.meta.gid = static_cast<std::uint32_t>(st.st_gid);
            if (const auto& usr = owner_name(st.st_uid))
                e.meta.owner = *usr;
            if (const auto& grp = group_name(st.st_gid))
                e.meta.group = *grp;
        }
#if defined(__linux__)
        if (o_.capture_xattrs && !S_ISLNK(st.st_mode)) {
            // Query list size and grow dynamically on ERANGE so large xattr lists
            // are never silently truncated; report non-ENOTSUP failures as issues.
            std::vector<char> names;
            ssize_t n = -1;
            for (int attempt = 0; attempt < 8; ++attempt) {
                const ssize_t need = ::llistxattr(p.c_str(), nullptr, 0);
                if (need <= 0) {
                    n = need;
                    break;
                }
                if (static_cast<std::uint64_t>(need) > archive::limits::max_meta_value) {
                    issue(p, "extended attribute list exceeds format metadata limit; skipped", false);
                    n = 0;
                    break;
                }
                names.resize(static_cast<std::size_t>(need));
                n = ::llistxattr(p.c_str(), names.data(), names.size());
                if (n >= 0 || errno != ERANGE)
                    break;
            }
            constexpr auto is_not_supported = [](int err) noexcept {
#if defined(EOPNOTSUPP) && (EOPNOTSUPP != ENOTSUP)
                return err == ENOTSUP || err == EOPNOTSUPP;
#else
                return err == ENOTSUP;
#endif
            };
            if (n < 0 && !is_not_supported(errno) && errno != ENODATA) {
                issue(p, os::last_error("cannot read extended attributes on", p).error().message, false);
            }
            for (ssize_t i = 0; n > 0 && i < n;) {
                const std::string key(names.data() + i);
                i += static_cast<ssize_t>(key.size()) + 1;
                if (key.empty())
                    continue;
                if (key.size() > archive::limits::max_name) {
                    issue(p, "extended attribute name exceeds limit; skipped", false);
                    continue;
                }
                Bytes v;
                ssize_t m = -1;
                bool too_large = false;
                for (int attempt = 0; attempt < 8; ++attempt) {
                    const ssize_t need = ::lgetxattr(p.c_str(), key.c_str(), nullptr, 0);
                    if (need < 0) {
                        m = need;
                        break;
                    }
                    if (static_cast<std::uint64_t>(need) > archive::limits::max_meta_value) {
                        too_large = true;
                        break;
                    }
                    v.resize(static_cast<std::size_t>(need));
                    m = ::lgetxattr(p.c_str(), key.c_str(), v.empty() ? nullptr : v.data(), v.size());
                    if (m >= 0 || errno != ERANGE)
                        break;
                }
                if (too_large) {
                    issue(p, "extended attribute '" + key + "' exceeds format metadata limit; skipped",
                          false);
                } else if (m >= 0) {
                    v.resize(static_cast<std::size_t>(m));
                    e.meta.xattrs.emplace_back(key, std::move(v));
                } else if (errno != ENODATA && !is_not_supported(errno)) {
                    issue(
                        p,
                        os::last_error("cannot read extended attribute '" + key + "' on", p).error().message,
                        false);
                }
            }
            std::sort(e.meta.xattrs.begin(), e.meta.xattrs.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
        }
#endif
        if (S_ISLNK(st.st_mode)) {
            std::string target(4096, '\0');
            const ssize_t n = readlink(p.c_str(), target.data(), target.size());
            if (n < 0) {
                issue(p, os::last_error("cannot read link", p).error().message);
                return {};
            }
            target.resize(static_cast<std::size_t>(n));
            e.type = EntryType::symlink;
            e.link_target = std::move(target);
            ++r_.links;
            push(std::move(se));
            return {};
        }
        if (S_ISDIR(st.st_mode)) {
            const DirId id(static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino));
            if (!ancestors_.insert(id).second) {
                issue(p, "directory cycle detected");
                return {};
            }
            e.type = EntryType::directory;
            ++r_.directories;
            return Dir{push(std::move(se)), id};
        }
        if (S_ISREG(st.st_mode)) {
            e.type = EntryType::file;
            e.size = static_cast<std::uint64_t>(st.st_size);
            FileStamp fs_stamp;
            fs_stamp.size = e.size;
#if defined(__APPLE__)
            fs_stamp.mtime_ns = ns(st.st_mtimespec);
            fs_stamp.change_ns = ns(st.st_ctimespec);
#else
            fs_stamp.mtime_ns = ns(st.st_mtim);
            fs_stamp.change_ns = ns(st.st_ctim);
#endif
            fs_stamp.volume = static_cast<std::uint64_t>(st.st_dev);
            fs_stamp.file_id_lo = static_cast<std::uint64_t>(st.st_ino);
            fs_stamp.link_count = static_cast<std::uint32_t>(st.st_nlink);
            se.stamp = fs_stamp;
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
            if (e.size > 0 && st.st_blocks >= 0 &&
                static_cast<std::uint64_t>(st.st_blocks) * 512ull < e.size) {
                if (auto sr = read_sparse_ranges_posix(p, e.size))
                    e.meta.sparse_data_ranges = std::move(*sr);
            }
#endif
            ++r_.files;
            r_.total_bytes += e.size;
            push(std::move(se));
            return {};
        }
        e.type = EntryType::special;
        e.special = S_ISFIFO(st.st_mode)  ? archive::SpecialKind::fifo
                    : S_ISCHR(st.st_mode) ? archive::SpecialKind::char_device
                    : S_ISBLK(st.st_mode) ? archive::SpecialKind::block_device
                                          : archive::SpecialKind::socket;
        e.device = static_cast<std::uint64_t>(st.st_rdev);
        ++r_.specials;
        push(std::move(se));
        return {};
    }

    std::uint64_t push(ScanEntry se) {
        r_.entries.push_back(std::move(se));
        if (progress_ && (r_.entries.size() & 1023) == 0)
            progress_(r_.entries.size(), r_.total_bytes);
        return r_.entries.size();
    }

    // The directory's child names, sorted.
    std::vector<std::string> list(const std::filesystem::path& dir) {
        const int fault = testing::injected(testing::IoOp::list, dir);
        DIR* d = fault != 0 ? nullptr : opendir(dir.c_str());
        if (!d) {
            if (fault != 0)
                errno = fault;
            issue(dir, os::last_error("cannot list directory", dir).error().message, false, true);
            return {};
        }
        std::vector<std::string> names;
        errno = 0;
        // NOLINTNEXTLINE(concurrency-mt-unsafe): private DIR* per call; POSIX readdir_r is deprecated
        while (const dirent* de = readdir(d)) {
            const std::string n = de->d_name;
            if (n != "." && n != "..")
                names.push_back(n);
            errno = 0;
        }
        // readdir also returns null on failure, with errno set.
        if (errno != 0)
            issue(dir, os::last_error("cannot list directory", dir).error().message + "; listing incomplete",
                  false, true);
        closedir(d);
        std::sort(names.begin(), names.end());
        return names;
    }

    // Depth first, each directory's children in sorted order. The pending
    // directories are kept on the heap: a tree a thousand levels deep must
    // not exhaust the thread's stack.
    void walk(const std::filesystem::path& root, const Dir& root_dir) {
        struct Frame {
            std::filesystem::path dir;
            Dir d;
            std::vector<std::string> names;
            std::size_t next = 0;
        };
        std::vector<Frame> stack;
        stack.push_back({root, root_dir, list(root)});
        while (!stack.empty()) {
            if (stop_.stop_requested())
                return;
            Frame& f = stack.back();
            if (f.next == f.names.size()) {
                ancestors_.erase(f.d.id);
                stack.pop_back();
                continue;
            }
            const std::string n = f.names[f.next++];
            const std::uint64_t self = f.d.self;
            std::filesystem::path child = f.dir / n;
            struct stat st{};
            if (lstat(child.c_str(), &st) != 0) {
                if (excluded(o_, r_, self, n, false))
                    continue;
                issue(child, os::last_error("cannot read", child).error().message, true, true);
                continue;
            }
            if (excluded(o_, r_, self, n, S_ISDIR(st.st_mode)))
                continue;
            if (const auto sub = visit(child, st, self, n)) {
                auto grand = list(child);
                stack.push_back({std::move(child), *sub, std::move(grand)});
            }
        }
    }

    // Per-scan UID/GID caches keep ownership resolution consistent within one
    // scan (mid-scan user-database changes do not split names across entries)
    // and stay strictly private to this single-threaded Scanner instance.
    const std::optional<std::string>& owner_name(uid_t uid) {
        auto [it, inserted] = uid_cache_.try_emplace(uid);
        if (inserted)
            it->second = lookup_user_name(uid);
        return it->second;
    }

    const std::optional<std::string>& group_name(gid_t gid) {
        auto [it, inserted] = gid_cache_.try_emplace(gid);
        if (inserted)
            it->second = lookup_group_name(gid);
        return it->second;
    }

    const ScanOptions& o_;
    std::stop_token stop_;
    const ScanProgress& progress_;
    ScanResult r_;
    std::set<DirId> ancestors_;
    std::unordered_map<uid_t, std::optional<std::string>> uid_cache_;
    std::unordered_map<gid_t, std::optional<std::string>> gid_cache_;
};

#endif

} // namespace

#if defined(_WIN32)
void testing::set_alt_streams_fault_hook(AltStreamFaultHook hook) {
    std::lock_guard lock(g_alt_stream_fault_mutex);
    alt_stream_fault_hook() = std::move(hook);
    g_alt_stream_fault_enabled.store(static_cast<bool>(alt_stream_fault_hook()), std::memory_order_release);
}
#endif

Result<ScanResult> scan(std::span<const std::filesystem::path> roots, const ScanOptions& options,
                        const std::stop_token& stop, const ScanProgress& progress) {
    Scanner s(options, stop, progress);
    std::set<std::string> top_names;
    for (const auto& root : roots) {
        std::error_code ec;
        std::filesystem::path abs = std::filesystem::absolute(root, ec);
        if (ec)
            return make_error(ErrorCode::invalid_argument, "invalid input path '" + os::display(root) + "'");
        // "dir/" and "dir/." name the directory itself.
        while (!abs.has_filename() && abs.has_relative_path())
            abs = abs.parent_path();
        if (abs.filename() == ".")
            abs = abs.parent_path();
        if (!abs.has_relative_path())
            return make_error(ErrorCode::invalid_argument, "cannot archive a filesystem root ('" +
                                                               os::display(abs) +
                                                               "'); name a directory inside it");
#if defined(_WIN32)
        std::string name = unicode::wide_to_wtf8(abs.filename().native());
        std::string key = name;
        std::transform(key.begin(), key.end(), key.begin(),
                       [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
#else
        std::string name = abs.filename().native();
        const std::string& key = name;
#endif
        if (!top_names.insert(key).second)
            return make_error(ErrorCode::invalid_argument,
                              "two inputs share the top-level name '" + unicode::to_display_utf8(name) + "'");
        PACKER_TRY_STATUS(s.add(abs, 0, name));
    }
    if (stop.stop_requested())
        return make_error(ErrorCode::cancelled, "cancelled");
    return s.take();
}

} // namespace packer::fs
