#include "core/notices.hpp"

namespace packer::notices {
namespace {

constexpr unsigned char kNotices[] = {
#include "core/notices_data.inc"
};

} // namespace

std::string_view third_party_notices() noexcept {
    return {reinterpret_cast<const char*>(kNotices), sizeof kNotices};
}

} // namespace packer::notices
