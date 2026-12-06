// Fuzz target: configuration files - profile and settings JSON parsing and
// validation, and the saved window layout. A profile that parses must
// serialize and re-parse to an equal profile; accepted layout text is
// returned unchanged after the version line.
#include "config/layout.hpp"
#include "config/profile.hpp"
#include "config/settings.hpp"

#include <cmath>
#include <cstdlib>
#include <string_view>

using namespace packer;
using namespace packer::config;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    (void)parse_settings(text);
    if (auto ini = parse_layout(text)) {
        const auto eol = text.find('\n');
        const auto body = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 1);
        if (*ini != body)
            std::abort();
    }
    auto p = parse_profile(text);
    if (!p)
        return 0;
    (void)validate_profile(p->profile);
    auto again = parse_profile(profile_to_json(p->profile));
    if (!again)
        std::abort();
    Profile a = p->profile, b = again->profile;
    a.builtin = b.builtin = false;
    // JSON cannot represent non-finite numbers; validation reports them.
    if (a.optimization.target_archive_ratio && !std::isfinite(*a.optimization.target_archive_ratio))
        return 0;
    if (!(a == b))
        std::abort();
    return 0;
}
