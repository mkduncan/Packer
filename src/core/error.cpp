#include "core/error.hpp"

namespace packer {

std::string_view error_code_name(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::ok:
        return "ok";
    case ErrorCode::invalid_argument:
        return "invalid_argument";
    case ErrorCode::io:
        return "io";
    case ErrorCode::not_found:
        return "not_found";
    case ErrorCode::already_exists:
        return "already_exists";
    case ErrorCode::access_denied:
        return "access_denied";
    case ErrorCode::corrupt:
        return "corrupt";
    case ErrorCode::unsupported:
        return "unsupported";
    case ErrorCode::limit_exceeded:
        return "limit_exceeded";
    case ErrorCode::cancelled:
        return "cancelled";
    case ErrorCode::verification_failed:
        return "verification_failed";
    case ErrorCode::changed_during_read:
        return "changed_during_read";
    case ErrorCode::out_of_memory:
        return "out_of_memory";
    case ErrorCode::internal:
        return "internal";
    case ErrorCode::authentication_failed:
        return "authentication_failed";
    }
    return "unknown";
}

} // namespace packer
