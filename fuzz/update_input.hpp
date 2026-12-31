// The large file of the update target: what is on the disk, and the version that the seeds' archives hold.
#pragma once

#include "config/profile.hpp"

#include <cstdint>
#include <string>

namespace packer::fuzz {

inline std::string update_text(bool old_version) {
    std::string s;
    for (std::uint32_t n = 0; n < 4000; ++n) {
        if (old_version && n == 2000)
            s += "a line that only the old version holds\n";
        s += "row " + std::to_string(n) + " value " + std::to_string((n * 2654435761u) >> 12) + "\n";
    }
    return s;
}

// Cuts files into pieces and refers to old versions, with codecs that are quick and need little memory.
inline config::Profile update_profile() {
    config::Profile p = *config::find_builtin("Balanced");
    p.codecs["lzma2"].enabled = false;
    p.codecs["zstd"].params["level"] = 1;
    p.codecs["zstd"].params["window_log"] = 20;
    p.resources.max_threads = 1;
    return p;
}

} // namespace packer::fuzz
