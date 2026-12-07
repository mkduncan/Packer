#include "filesystem/os.hpp"

#include "core/unicode.hpp"

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <string.h>
#endif

namespace packer::fs::os {

std::string display(const std::filesystem::path& p) {
#if defined(_WIN32)
    return unicode::to_display_utf8(unicode::wide_to_wtf8(p.native()));
#else
    return unicode::to_display_utf8(p.native());
#endif
}

#if defined(_WIN32)
namespace {
std::string error_text(DWORD err) {
    wchar_t* msg = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, err, 0, reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::string s = n ? unicode::wide_to_wtf8(std::wstring_view(msg, n)) : "error " + std::to_string(err);
    if (msg)
        LocalFree(msg);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.'))
        s.pop_back();
    return s;
}

ErrorCode map_error(DWORD err) {
    switch (err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_NETPATH:
        return ErrorCode::not_found;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_PRIVILEGE_NOT_HELD:
        return ErrorCode::access_denied;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return ErrorCode::already_exists;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return ErrorCode::out_of_memory;
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_FUNCTION:
        return ErrorCode::unsupported;
    default:
        return ErrorCode::io;
    }
}
} // namespace

std::unexpected<Error> last_error(std::string_view what, const std::filesystem::path& p) {
    const DWORD err = GetLastError();
    return make_error(map_error(err), std::string(what) + " '" + display(p) + "': " + error_text(err));
}

std::int64_t filetime_to_unix_ns(std::uint64_t ft) noexcept {
    return (static_cast<std::int64_t>(ft) - 116444736000000000LL) * 100;
}

std::uint64_t unix_ns_to_filetime(std::int64_t ns) noexcept {
    // Floor division keeps pre-1970 times exact to 100 ns.
    std::int64_t q = ns / 100;
    if (ns % 100 < 0)
        --q;
    return static_cast<std::uint64_t>(q + 116444736000000000LL);
}
#else
namespace {
// Overload resolution selects the GNU (`char*`) or XSI (`int`) `strerror_r`
// form without instantiating the unused branch on macOS or musl.
[[maybe_unused]] std::string format_strerror(const char* r, const char*, int e) {
    return r ? std::string(r) : "error " + std::to_string(e);
}
[[maybe_unused]] std::string format_strerror(int r, const char* buf, int e) {
    return r == 0 ? std::string(buf) : "error " + std::to_string(e);
}
std::string errno_text(int e) {
    char buf[256]{};
    return format_strerror(::strerror_r(e, buf, sizeof(buf)), buf, e);
}
} // namespace

std::unexpected<Error> last_error(std::string_view what, const std::filesystem::path& p) {
    const int e = errno;
    ErrorCode c = ErrorCode::io;
    if (e == ENOENT || e == ENOTDIR)
        c = ErrorCode::not_found;
    else if (e == EACCES || e == EPERM)
        c = ErrorCode::access_denied;
    else if (e == EEXIST)
        c = ErrorCode::already_exists;
    else if (e == ENOMEM)
        c = ErrorCode::out_of_memory;
    else if (e == ENOTSUP || e == EOPNOTSUPP)
        c = ErrorCode::unsupported;
    return make_error(c, std::string(what) + " '" + display(p) + "': " + errno_text(e));
}
#endif

} // namespace packer::fs::os
