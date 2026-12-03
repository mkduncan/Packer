#include "core/version.hpp"

#include "core/build_info.hpp"
#include "core/platform.hpp"

#include <format>

namespace packer {

std::string build_description() {
    return std::format("{} {} ({} {} {}, C++{}, {} distribution, {}-{})", build_info::product_name,
                       build_info::version, build_info::compiler_id, build_info::compiler_version,
#if defined(NDEBUG)
                       "release",
#else
                       "debug",
#endif
                       build_info::cxx_standard, build_info::distribution, build_info::system_name,
                       build_info::system_processor);
}

} // namespace packer
