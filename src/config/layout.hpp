// Saved GUI window layout (Section 15.14): Dear ImGui's ini text after a
// version line. A missing file, or one that is damaged or from another
// layout version, gives the default layout; a damaged or other-version file
// is first preserved beside the original (preserve_unreadable).
#pragma once

#include "core/error.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace packer::config {

// Raised when the windows of the default layout change, so that older saved
// layouts are replaced instead of leaving new windows undocked.
inline constexpr std::string_view kLayoutHeader = "; packer-gui window layout 2";

// The ImGui ini text of a layout file's content, or why it cannot be used
// ("it was saved by another version", "it is damaged"). Well-formed text
// is UTF-8 without NUL bytes, every line blank, a "; comment", a
// "[Type][Name]" section, or "key=value", with a "[Docking][Data]" section.
Result<std::string> parse_layout(std::string_view file_text);

struct LayoutLoad {
    std::string ini;    // ImGui ini text; empty: build the default layout
    std::string notice; // why a saved layout was not used; empty when none was or there was none
};

LayoutLoad load_layout(const std::filesystem::path& file);
Status save_layout(const std::filesystem::path& file, std::string_view ini);

} // namespace packer::config
