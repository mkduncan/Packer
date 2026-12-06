#include "config/layout.hpp"

#include "config/settings.hpp"
#include "core/unicode.hpp"
#include "filesystem/file.hpp"

namespace packer::config {
namespace {

bool well_formed(std::string_view text) {
    if (!unicode::is_valid_utf8(text) || text.find('\0') != std::string_view::npos)
        return false;
    bool docking = false;
    while (!text.empty()) {
        const auto end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        if (line.empty() || line.front() == ';')
            continue;
        if (line.front() == '[') {
            if (line.back() != ']')
                return false;
            docking = docking || line == "[Docking][Data]";
            continue;
        }
        if (line.find('=') == std::string_view::npos)
            return false;
    }
    return docking;
}

} // namespace

Result<std::string> parse_layout(std::string_view text) {
    const auto eol = text.find('\n');
    std::string_view first = text.substr(0, eol);
    if (!first.empty() && first.back() == '\r')
        first.remove_suffix(1);
    if (first != kLayoutHeader)
        return make_error(ErrorCode::unsupported, "it was saved by another version");
    text = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 1);
    if (!well_formed(text))
        return make_error(ErrorCode::corrupt, "it is damaged");
    return std::string(text);
}

LayoutLoad load_layout(const std::filesystem::path& file) {
    LayoutLoad r;
    std::error_code ec;
    if (!std::filesystem::exists(file, ec))
        return r;
    Bytes data;
    std::string problem;
    if (auto s = fs::read_whole_file(file, data, 1u << 20); !s)
        problem = "it could not be read (" + s.error().message + ")";
    else if (auto ini = parse_layout(as_string_view(data)); !ini)
        problem = ini.error().message;
    else
        r.ini = std::move(*ini);
    if (!problem.empty()) {
        r.notice =
            "The saved window layout was not used because " + problem + "; the default layout is shown";
        if (const auto kept = preserve_unreadable(file); !kept.empty())
            r.notice += " (the file was preserved as " + kept.filename().string() + ")";
        r.notice += ".";
    }
    return r;
}

Status save_layout(const std::filesystem::path& file, std::string_view ini) {
    std::string text(kLayoutHeader);
    text += '\n';
    text += ini;
    return fs::write_file_atomic(file, as_bytes(text), true);
}

} // namespace packer::config
