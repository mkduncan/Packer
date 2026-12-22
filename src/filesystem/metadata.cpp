#include "filesystem/metadata.hpp"

#include "core/unicode.hpp"
#include "filesystem/file.hpp"
#include "filesystem/os.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#if defined(_WIN32)
#include <windows.h>
#include <winioctl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/xattr.h>
#endif
#endif

namespace packer::fs {

std::string invalid_component_reason(std::string_view n) {
    if (n.empty())
        return "empty name";
    if (n == "." || n == "..")
        return "relative path component";
    for (unsigned char c : n) {
        if (c == '/')
            return "contains a path separator";
        if (c == 0)
            return "contains NUL";
#if defined(_WIN32)
        if (c == '\\')
            return "contains a path separator";
        if (c < 0x20)
            return "contains a control character";
        if (c == ':')
            return "contains ':' (drive or alternate-stream syntax)";
        if (c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*')
            return "contains a reserved character";
#endif
    }
#if defined(_WIN32)
    if (n.back() == '.' || n.back() == ' ')
        return "ends with a dot or space";
    // Reserved device names, also with an extension ("CON.txt").
    std::string base(n.substr(0, n.find('.')));
    while (!base.empty() && base.back() == ' ')
        base.pop_back();
    for (auto& ch : base)
        ch = static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
    static constexpr std::array<std::string_view, 6> fixed = {"CON", "PRN",    "AUX",
                                                              "NUL", "CONIN$", "CONOUT$"};
    if (std::find(fixed.begin(), fixed.end(), base) != fixed.end())
        return "reserved device name";
    if (base.size() == 4 && (base.starts_with("COM") || base.starts_with("LPT")) && base[3] >= '0' &&
        base[3] <= '9')
        return "reserved device name";
#endif
    return {};
}

#if defined(_WIN32)

namespace {

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Handle() {
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
};

std::string last_error_message(const std::filesystem::path& p, std::string_view what) {
    return os::last_error(what, p).error().message;
}

LARGE_INTEGER ft_of(std::int64_t ns) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(os::unix_ns_to_filetime(ns));
    return li;
}

// REPARSE_DATA_BUFFER is declared only in the DDK headers.
struct ReparseHeader {
    ULONG tag;
    USHORT data_length;
    USHORT reserved;
};

} // namespace

PathKind probe(const std::filesystem::path& p) {
    const DWORD a = GetFileAttributesW(to_native_long_path(p).c_str());
    if (a == INVALID_FILE_ATTRIBUTES)
        return PathKind::none;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT)
        return PathKind::redirect;
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? PathKind::directory : PathKind::file;
}

Status create_directory(const std::filesystem::path& p) {
    if (CreateDirectoryW(to_native_long_path(p).c_str(), nullptr))
        return {};
    if (GetLastError() == ERROR_ALREADY_EXISTS)
        return make_error(ErrorCode::already_exists, "'" + os::display(p) + "' already exists");
    return os::last_error("cannot create directory", p);
}

void remove_named_stream(const std::filesystem::path& file, std::string_view name) {
    DeleteFileW((to_native_long_path(file) + L":" + unicode::wtf8_to_wide(name)).c_str());
}

std::vector<std::string> apply_metadata(const std::filesystem::path& p, const archive::Metadata& m,
                                        archive::EntryType type, const RestorePolicy& policy) {
    std::vector<std::string> diffs;
    const bool dir = type == archive::EntryType::directory;
    const bool link = type == archive::EntryType::symlink;
    const std::wstring native = to_native_long_path(p);
    const DWORD flags =
        (dir || link ? FILE_FLAG_BACKUP_SEMANTICS : 0) | (link ? FILE_FLAG_OPEN_REPARSE_POINT : 0);
    const bool security = policy.security && m.security_descriptor && !m.security_descriptor->empty();
    const bool has_ts = policy.timestamps && (m.btime_ns || m.mtime_ns || m.atime_ns);
    const bool has_attrs = policy.attributes && m.win_attributes;
    if (!security && !has_ts && !has_attrs) {
        if (!m.xattrs.empty() && (policy.attributes || policy.security))
            diffs.push_back("extended attributes not restored (not supported on Windows)");
        return diffs;
    }
    auto open = [&](DWORD rights) {
        return CreateFileW(native.c_str(), rights, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, flags, nullptr);
    };
    // Ownership rights are asked for only to restore security (standard
    // users do not hold them; the open is then retried without).
    Handle f;
    f.h = open(FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES |
               (security ? READ_CONTROL | WRITE_DAC | WRITE_OWNER : 0));
    if (f.h == INVALID_HANDLE_VALUE && security)
        f.h = open(FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES);
    if (f.h == INVALID_HANDLE_VALUE) {
        diffs.push_back(last_error_message(p, "cannot open to restore metadata"));
        return diffs;
    }
    if (security) {
        auto* sd =
            reinterpret_cast<PSECURITY_DESCRIPTOR>(const_cast<std::uint8_t*>(m.security_descriptor->data()));
        if (IsValidSecurityDescriptor(sd)) {
            SECURITY_INFORMATION si = DACL_SECURITY_INFORMATION;
            if (!SetKernelObjectSecurity(f.h, si, sd))
                diffs.push_back("access-control list not restored");
            if (!SetKernelObjectSecurity(f.h, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION, sd))
                diffs.push_back("owner not restored (requires privilege)");
        } else {
            diffs.push_back("recorded security descriptor is invalid; not restored");
        }
    }
    FILE_BASIC_INFO bi{};
    if (policy.timestamps) {
        if (m.btime_ns)
            bi.CreationTime = ft_of(*m.btime_ns);
        if (m.mtime_ns)
            bi.LastWriteTime = ft_of(*m.mtime_ns);
        if (m.atime_ns)
            bi.LastAccessTime = ft_of(*m.atime_ns);
    }
    DWORD want_attrs = 0;
    if (policy.attributes && m.win_attributes) {
        // Only attributes a caller can set; the rest are file-system managed.
        constexpr DWORD settable = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
                                   FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED |
                                   FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_TEMPORARY;
        want_attrs = *m.win_attributes & settable;
        bi.FileAttributes = want_attrs ? want_attrs : FILE_ATTRIBUTE_NORMAL;
        if (dir)
            bi.FileAttributes = want_attrs | FILE_ATTRIBUTE_DIRECTORY;
        // NTFS compression is inherited from the parent directory; set or
        // clear it only where it differs from the recorded state.
        FILE_BASIC_INFO now{};
        const bool known = GetFileInformationByHandleEx(f.h, FileBasicInfo, &now, sizeof(now)) != 0;
        const bool want = (*m.win_attributes & FILE_ATTRIBUTE_COMPRESSED) != 0;
        if (!link && known && want != ((now.FileAttributes & FILE_ATTRIBUTE_COMPRESSED) != 0)) {
            Handle c;
            c.h = CreateFileW(native.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              dir ? FILE_FLAG_BACKUP_SEMANTICS : 0, nullptr);
            USHORT fmt = want ? COMPRESSION_FORMAT_DEFAULT : COMPRESSION_FORMAT_NONE;
            DWORD got = 0;
            if (c.h == INVALID_HANDLE_VALUE ||
                !DeviceIoControl(c.h, FSCTL_SET_COMPRESSION, &fmt, sizeof(fmt), nullptr, 0, &got, nullptr))
                diffs.push_back(want ? "NTFS compression not restored (unsupported by the destination?)"
                                     : "inherited NTFS compression could not be cleared");
        }
    }
    if ((policy.timestamps || policy.attributes) &&
        !SetFileInformationByHandle(f.h, FileBasicInfo, &bi, sizeof(bi)))
        diffs.push_back(last_error_message(p, "timestamps/attributes not restored on"));
    if (!m.xattrs.empty() && (policy.attributes || policy.security))
        diffs.push_back("extended attributes not restored (not supported on Windows)");
    return diffs;
}

bool directory_is_uncompressed(const std::filesystem::path& dir) {
    const DWORD a = GetFileAttributesW(to_native_long_path(dir).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_COMPRESSED) == 0;
}

bool apply_metadata_to_handle(std::intptr_t native_handle, const std::filesystem::path& p,
                              const archive::Metadata& m, const RestorePolicy& policy,
                              bool parent_uncompressed, std::vector<std::string>& diffs) {
    const bool security = policy.security && m.security_descriptor && !m.security_descriptor->empty();
    if (security)
        return false;
    HANDLE h = reinterpret_cast<HANDLE>(native_handle);
    const bool has_ts = policy.timestamps && (m.btime_ns || m.mtime_ns || m.atime_ns);
    const bool has_attrs = policy.attributes && m.win_attributes;
    if (has_attrs) {
        const bool want_comp = (*m.win_attributes & FILE_ATTRIBUTE_COMPRESSED) != 0;
        if (want_comp)
            return false;
        if (!parent_uncompressed) {
            FILE_BASIC_INFO now{};
            const bool known = GetFileInformationByHandleEx(h, FileBasicInfo, &now, sizeof(now)) != 0;
            if (known && (now.FileAttributes & FILE_ATTRIBUTE_COMPRESSED) != 0)
                return false;
        }
    }
    if (has_ts || has_attrs) {
        FILE_BASIC_INFO bi{};
        if (policy.timestamps) {
            if (m.btime_ns)
                bi.CreationTime = ft_of(*m.btime_ns);
            if (m.mtime_ns)
                bi.LastWriteTime = ft_of(*m.mtime_ns);
            if (m.atime_ns)
                bi.LastAccessTime = ft_of(*m.atime_ns);
        }
        if (has_attrs) {
            constexpr DWORD settable = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
                                       FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE |
                                       FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE |
                                       FILE_ATTRIBUTE_TEMPORARY;
            const DWORD want_attrs = *m.win_attributes & settable;
            bi.FileAttributes = want_attrs ? want_attrs : FILE_ATTRIBUTE_NORMAL;
        }
        if (!SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof(bi)))
            diffs.push_back(last_error_message(p, "timestamps/attributes not restored on"));
    }
    if (!m.xattrs.empty() && (policy.attributes || policy.security))
        diffs.push_back("extended attributes not restored (not supported on Windows)");
    return true;
}

Status write_named_stream(const std::filesystem::path& file, std::string_view name,
                          const std::function<Status(const ByteSinkFn&)>& produce) {
    const std::wstring host = to_native_long_path(file);
    const std::wstring target = host + L":" + unicode::wtf8_to_wide(name);
    // A kept read-only file (under --existing resume) refuses stream creation
    // unless READONLY is temporarily cleared on the host file.
    DWORD saved_attrs = INVALID_FILE_ATTRIBUTES;
    const DWORD host_attrs = GetFileAttributesW(host.c_str());
    if (host_attrs != INVALID_FILE_ATTRIBUTES && (host_attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
        (host_attrs & FILE_ATTRIBUTE_READONLY) != 0) {
        if (SetFileAttributesW(host.c_str(), host_attrs & ~FILE_ATTRIBUTE_READONLY))
            saved_attrs = host_attrs;
    }
    struct RestoreAttrs {
        const std::wstring& p;
        DWORD attrs;
        ~RestoreAttrs() {
            if (attrs != INVALID_FILE_ATTRIBUTES)
                SetFileAttributesW(p.c_str(), attrs);
        }
    } restore{host, saved_attrs};
    Handle f;
    f.h = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (f.h == INVALID_HANDLE_VALUE)
        return os::last_error("cannot create alternate stream", target);
    return produce([&](std::span<const std::uint8_t> b) -> Status {
        while (!b.empty()) {
            const DWORD n = static_cast<DWORD>(std::min<std::size_t>(b.size(), 1u << 30));
            DWORD wrote = 0;
            if (!WriteFile(f.h, b.data(), n, &wrote, nullptr) || wrote != n)
                return os::last_error("write failed", target);
            b = b.subspan(n);
        }
        return {};
    });
}

Status create_link(const std::filesystem::path& at, const std::string& target, archive::LinkKind kind) {
    const std::wstring wt = unicode::wtf8_to_wide(target);
    const std::wstring wat = to_native_long_path(at);
    if (kind == archive::LinkKind::junction) {
        // Junction: create a directory and set a mount-point reparse buffer.
        if (!CreateDirectoryW(wat.c_str(), nullptr))
            return os::last_error("cannot create junction", at);
        std::wstring print = wt;
        if (print.starts_with(L"\\??\\"))
            print = print.substr(4);
        const std::size_t sub_bytes = wt.size() * sizeof(wchar_t),
                          print_bytes = print.size() * sizeof(wchar_t);
        std::vector<std::uint8_t> buf(sizeof(ReparseHeader) + 8 + sub_bytes + 2 + print_bytes + 2, 0);
        auto* h = reinterpret_cast<ReparseHeader*>(buf.data());
        h->tag = IO_REPARSE_TAG_MOUNT_POINT;
        h->data_length = static_cast<USHORT>(buf.size() - sizeof(ReparseHeader));
        auto* f = reinterpret_cast<USHORT*>(buf.data() + sizeof(ReparseHeader));
        f[0] = 0;                                  // substitute offset
        f[1] = static_cast<USHORT>(sub_bytes);     // substitute length
        f[2] = static_cast<USHORT>(sub_bytes + 2); // print offset
        f[3] = static_cast<USHORT>(print_bytes);   // print length
        std::uint8_t* path = buf.data() + sizeof(ReparseHeader) + 8;
        std::memcpy(path, wt.c_str(), sub_bytes + sizeof(wchar_t));
        std::memcpy(path + sub_bytes + sizeof(wchar_t), print.c_str(), print_bytes + sizeof(wchar_t));
        Handle d;
        d.h = CreateFileW(wat.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        DWORD got = 0;
        if (d.h == INVALID_HANDLE_VALUE ||
            !DeviceIoControl(d.h, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(buf.size()),
                             nullptr, 0, &got, nullptr)) {
            auto e = os::last_error("cannot create junction", at);
            if (d.h != INVALID_HANDLE_VALUE) {
                CloseHandle(d.h);
                d.h = INVALID_HANDLE_VALUE;
            }
            RemoveDirectoryW(wat.c_str());
            return e;
        }
        return {};
    }
    std::wstring t = wt;
    // Symbolic links record the substitute name; "\??\" absolute targets map to
    // their Win32 form for CreateSymbolicLinkW.
    if (t.starts_with(L"\\??\\"))
        t = t.substr(4);
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (kind == archive::LinkKind::symlink_dir)
        flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    if (!CreateSymbolicLinkW(wat.c_str(), t.c_str(), flags))
        return os::last_error("cannot create symbolic link (needs Developer Mode or privilege)", at);
    return {};
}

Status create_hard_link(const std::filesystem::path& at, const std::filesystem::path& existing) {
    if (!CreateHardLinkW(to_native_long_path(at).c_str(), to_native_long_path(existing).c_str(), nullptr))
        return os::last_error("cannot create hard link", at);
    return {};
}

#else // POSIX

PathKind probe(const std::filesystem::path& p) {
    struct stat st{};
    if (lstat(p.c_str(), &st) != 0)
        return PathKind::none;
    if (S_ISLNK(st.st_mode))
        return PathKind::redirect;
    if (S_ISDIR(st.st_mode))
        return PathKind::directory;
    return S_ISREG(st.st_mode) ? PathKind::file : PathKind::other;
}

Status create_directory(const std::filesystem::path& p) {
    if (mkdir(p.c_str(), 0777) == 0)
        return {};
    if (errno == EEXIST)
        return make_error(ErrorCode::already_exists, "'" + os::display(p) + "' already exists");
    return os::last_error("cannot create directory", p);
}

void remove_named_stream(const std::filesystem::path&, std::string_view) {}

namespace {

#if !defined(__linux__)
// Captured once during single-threaded static initialization so worker threads never
// race process-wide umask(2) mutations during extraction (D-05).
const mode_t kInitialUmask = [] {
    const mode_t m = ::umask(0022);
    ::umask(m);
    return m;
}();
#endif

mode_t current_umask() {
#if defined(__linux__)
    // Reading /proc/self/status avoids calling umask(2), which mutates process-wide state.
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.starts_with("Umask:")) {
            std::size_t pos = 6;
            while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t'))
                ++pos;
            unsigned val = 0;
            bool any = false;
            while (pos < line.size() && line[pos] >= '0' && line[pos] <= '7') {
                val = (val << 3) | static_cast<unsigned>(line[pos] - '0');
                any = true;
                ++pos;
            }
            if (any)
                return static_cast<mode_t>(val & 0777u);
        }
    }
    return 0022;
#else
    return kInitialUmask;
#endif
}

struct timespec ns_to_timespec(std::int64_t ns) noexcept {
    // Floor division keeps tv_nsec in [0, 999'999'999] for pre-1970 fractional timestamps.
    std::int64_t sec = ns / 1000000000LL;
    std::int64_t rem = ns % 1000000000LL;
    if (rem < 0) {
        --sec;
        rem += 1000000000LL;
    }
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(sec);
    ts.tv_nsec = static_cast<long>(rem);
    return ts;
}

} // namespace

std::vector<std::string> apply_metadata(const std::filesystem::path& p, const archive::Metadata& m,
                                        archive::EntryType type, const RestorePolicy& policy) {
    std::vector<std::string> diffs;
    const bool link = type == archive::EntryType::symlink;
    if (policy.security && (m.uid || m.gid)) {
        if (lchown(p.c_str(), m.uid ? static_cast<uid_t>(*m.uid) : static_cast<uid_t>(-1),
                   m.gid ? static_cast<gid_t>(*m.gid) : static_cast<gid_t>(-1)) != 0)
            diffs.push_back("ownership not restored (requires privilege)");
    }
    // Restore extended attributes BEFORE chmod so files archived read-only (e.g. 0444)
    // still have owner write permission while user.* xattrs are written (D-04).
    if (!m.xattrs.empty() && !link) {
#if defined(__linux__)
        for (const auto& [name, value] : m.xattrs) {
            const bool privileged = name.starts_with("security.") || name.starts_with("trusted.");
            if (privileged && !policy.security) {
                diffs.push_back("extended attribute '" + name + "' not restored (use --restore-security)");
                continue;
            }
            if (!privileged && !policy.attributes)
                continue;
            const void* ptr = value.empty() ? static_cast<const void*>("") : value.data();
            if (::lsetxattr(p.c_str(), name.c_str(), ptr, value.size(), 0) != 0)
                diffs.push_back(
                    os::last_error("extended attribute '" + name + "' not restored on", p).error().message);
        }
#else
        if (policy.attributes || policy.security)
            diffs.push_back("extended attributes not restored (not supported on this platform)");
#endif
    }
    if (policy.attributes && !link) {
        const mode_t mask = current_umask();
        if (m.posix_mode) {
            mode_t mode = static_cast<mode_t>(*m.posix_mode & (policy.special_bits ? 07777 : 0777));
            if (!policy.security)
                mode &= static_cast<mode_t>(~mask);
            if (chmod(p.c_str(), mode) != 0)
                diffs.push_back("permissions not restored");
        } else if (type == archive::EntryType::file) {
            // Regular files are created from 0600 temp files; apply default umask when no mode was recorded.
            const mode_t mode = static_cast<mode_t>(0666 & ~mask);
            if (chmod(p.c_str(), mode) != 0)
                diffs.push_back("default permissions not applied");
        }
    }
    if (policy.timestamps && (m.mtime_ns || m.atime_ns)) {
        struct timespec ts[2];
        ts[0].tv_nsec = UTIME_OMIT;
        ts[1].tv_nsec = UTIME_OMIT;
        if (m.atime_ns)
            ts[0] = ns_to_timespec(*m.atime_ns);
        if (m.mtime_ns)
            ts[1] = ns_to_timespec(*m.mtime_ns);
        if (utimensat(AT_FDCWD, p.c_str(), ts, link ? AT_SYMLINK_NOFOLLOW : 0) != 0)
            diffs.push_back("timestamps not restored");
    }
    return diffs;
}

bool directory_is_uncompressed(const std::filesystem::path&) {
    return true;
}

bool apply_metadata_to_handle(std::intptr_t native_handle, const std::filesystem::path&,
                              const archive::Metadata& m, const RestorePolicy& policy, bool,
                              std::vector<std::string>& diffs) {
    if (policy.security || policy.special_bits || !m.xattrs.empty())
        return false;
    const int fd = static_cast<int>(native_handle);
    if (policy.attributes) {
        const mode_t mask = current_umask();
        if (m.posix_mode) {
            const mode_t mode = static_cast<mode_t>((*m.posix_mode & 0777) & ~mask);
            if (::fchmod(fd, mode) != 0)
                diffs.push_back("permissions not restored");
        } else {
            const mode_t mode = static_cast<mode_t>(0666 & ~mask);
            if (::fchmod(fd, mode) != 0)
                diffs.push_back("default permissions not applied");
        }
    }
    if (policy.timestamps && (m.mtime_ns || m.atime_ns)) {
        struct timespec ts[2];
        ts[0].tv_nsec = UTIME_OMIT;
        ts[1].tv_nsec = UTIME_OMIT;
        if (m.atime_ns)
            ts[0] = ns_to_timespec(*m.atime_ns);
        if (m.mtime_ns)
            ts[1] = ns_to_timespec(*m.mtime_ns);
        if (::futimens(fd, ts) != 0)
            diffs.push_back("timestamps not restored");
    }
    return true;
}

Status write_named_stream(const std::filesystem::path& file, std::string_view,
                          const std::function<Status(const ByteSinkFn&)>&) {
    return make_error(ErrorCode::unsupported, "alternate data streams are not supported on this platform ('" +
                                                  os::display(file) + "')");
}

Status create_link(const std::filesystem::path& at, const std::string& target, archive::LinkKind) {
    if (symlink(target.c_str(), at.c_str()) != 0)
        return os::last_error("cannot create symbolic link", at);
    return {};
}

Status create_hard_link(const std::filesystem::path& at, const std::filesystem::path& existing) {
    if (link(existing.c_str(), at.c_str()) != 0)
        return os::last_error("cannot create hard link", at);
    return {};
}

#endif

} // namespace packer::fs
