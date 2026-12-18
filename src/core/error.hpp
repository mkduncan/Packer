// Structured error propagation: every fallible engine operation
// returns Result<T>; no exception crosses a C ABI or thread boundary.
#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace packer {

enum class ErrorCode : std::uint8_t {
    ok = 0,
    invalid_argument,    // caller supplied an invalid value
    io,                  // operating-system I/O failure
    not_found,           // file, entry, or capability does not exist
    already_exists,      // refusing to overwrite without consent
    access_denied,       // permission or lock failure
    corrupt,             // archive or stream fails validation
    unsupported,         // feature, version, or method not available in this build
    limit_exceeded,      // configured or format resource limit reached
    cancelled,           // stop requested
    verification_failed, // decoded bytes or digest do not match
    changed_during_read, // source file changed while being archived
    out_of_memory,
    internal,              // invariant violation
    authentication_failed, // wrong password, or an encryption key record altered
};

std::string_view error_code_name(ErrorCode code) noexcept;

struct Error {
    ErrorCode code = ErrorCode::internal;
    std::string message;

    Error() = default;
    Error(ErrorCode c, std::string m) : code(c), message(std::move(m)) {}
};

template <typename T>
using Result = std::expected<T, Error>;
using Status = std::expected<void, Error>;

inline std::unexpected<Error> make_error(ErrorCode code, std::string message) {
    return std::unexpected<Error>(Error{code, std::move(message)});
}

} // namespace packer

// Propagates an error from an expression yielding Result<T>/Status.
#define PACKER_TRY_STATUS(expr)                                                                              \
    do {                                                                                                     \
        auto&& _packer_r = (expr);                                                                           \
        if (!_packer_r)                                                                                      \
            return std::unexpected(std::move(_packer_r).error());                                            \
    } while (0)

#define PACKER_CONCAT_INNER(a, b) a##b
#define PACKER_CONCAT(a, b) PACKER_CONCAT_INNER(a, b)
// NOLINTBEGIN(bugprone-macro-parentheses): tmp/lhs are declaration tokens, not expressions
#define PACKER_TRY_ASSIGN_IMPL(tmp, lhs, expr)                                                               \
    auto tmp = (expr);                                                                                       \
    if (!(tmp))                                                                                              \
        return std::unexpected(std::move(tmp).error());                                                      \
    lhs = std::move(*(tmp))
// NOLINTEND(bugprone-macro-parentheses)
// PACKER_TRY_ASSIGN(auto x, f()); declares x from a successful Result.
#define PACKER_TRY_ASSIGN(lhs, expr) PACKER_TRY_ASSIGN_IMPL(PACKER_CONCAT(_packer_t_, __LINE__), lhs, expr)
