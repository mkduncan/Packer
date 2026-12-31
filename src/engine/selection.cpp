#include "engine/selection.hpp"

#include "filesystem/scan.hpp"

#include <algorithm>
#include <cstddef>

namespace packer::engine {
namespace {

using namespace archive;

std::vector<std::string> split_path(std::string_view s) {
    std::vector<std::string> parts;
    for (std::size_t i = 0; i <= s.size();) {
        const std::size_t j = std::min(s.find_first_of("/\\", i), s.size());
        if (const auto part = s.substr(i, j - i); !part.empty() && part != ".")
            parts.emplace_back(part);
        i = j + 1;
    }
    return parts;
}

// `f(i, path)` for every entry, with its path from the top.
template <class F>
void for_each_path(const Index& x, F&& f) {
    std::vector<std::string_view> path;
    for (std::size_t i = 0; i < x.entries.size(); ++i) {
        path.clear();
        for (std::uint64_t at = i + 1; at != 0; at = x.entries[static_cast<std::size_t>(at - 1)].parent)
            path.push_back(x.entries[static_cast<std::size_t>(at - 1)].name);
        std::reverse(path.begin(), path.end());
        f(i, std::span<const std::string_view>(path));
    }
}

// What is below a chosen entry is chosen too (parents precede children).
void add_descendants(const Index& x, std::vector<bool>& chosen) {
    for (std::size_t i = 0; i < chosen.size(); ++i)
        if (const std::uint64_t parent = x.entries[i].parent; parent != 0)
            chosen[i] = chosen[i] || chosen[static_cast<std::size_t>(parent - 1)];
}

} // namespace

EntryPattern::EntryPattern(std::string_view text, Kind kind)
    : parts_(split_path(text)),
      pattern_(kind == Kind::pattern ||
               (kind == Kind::name_or_pattern && text.find_first_of("*?") != std::string_view::npos)),
      any_folder_(pattern_ && parts_.size() == 1 && text.find_first_of("/\\") == std::string_view::npos) {
    // "docs/**" is what is in docs, not docs.
    if (pattern_ && parts_.size() > 1 && parts_.back() == "**")
        parts_.emplace_back("*");
}

bool EntryPattern::matches(std::span<const std::string_view> path) const {
    if (!pattern_)
        return std::equal(parts_.begin(), parts_.end(), path.begin(), path.end());
    if (any_folder_)
        return !path.empty() && fs::glob_match(parts_.front(), path.back());
    // As in glob_match, with folders for characters.
    std::size_t pi = 0, si = 0, stars = parts_.size(), mark = 0;
    while (si < path.size()) {
        if (pi < parts_.size() && parts_[pi] == "**") {
            stars = pi++;
            mark = si;
        } else if (pi < parts_.size() && fs::glob_match(parts_[pi], path[si])) {
            ++pi;
            ++si;
        } else if (stars != parts_.size()) {
            pi = stars + 1;
            si = ++mark;
        } else {
            return false;
        }
    }
    while (pi < parts_.size() && parts_[pi] == "**")
        ++pi;
    return pi == parts_.size();
}

Result<std::vector<bool>> choose_entries(const Index& x, const Selection& s) {
    const std::size_t n = x.entries.size();
    std::vector<bool> chosen(n, s.select.empty());
    if (!s.select.empty()) {
        std::vector<EntryPattern> patterns;
        patterns.reserve(s.select.size());
        for (const auto& text : s.select)
            patterns.emplace_back(text,
                                  s.literal ? EntryPattern::Kind::name : EntryPattern::Kind::name_or_pattern);
        std::vector<bool> used(patterns.size());
        for (std::size_t k = 0; k < patterns.size(); ++k)
            if (patterns[k].everything()) {
                used[k] = true;
                chosen.assign(n, true);
            }
        for_each_path(x, [&](std::size_t i, std::span<const std::string_view> path) {
            for (std::size_t k = 0; k < patterns.size(); ++k)
                if (!(chosen[i] && used[k]) && patterns[k].matches(path)) {
                    chosen[i] = true;
                    used[k] = true;
                }
        });
        for (std::size_t k = 0; k < patterns.size(); ++k)
            if (!used[k])
                return make_error(ErrorCode::not_found, "no archive entry matches '" + s.select[k] + "'");
        add_descendants(x, chosen);
    }
    if (!s.exclude.empty()) {
        std::vector<EntryPattern> patterns;
        patterns.reserve(s.exclude.size());
        for (const auto& text : s.exclude)
            patterns.emplace_back(text, EntryPattern::Kind::pattern);
        std::vector<bool> left_out(n, false);
        for_each_path(x, [&](std::size_t i, std::span<const std::string_view> path) {
            left_out[i] = std::any_of(patterns.begin(), patterns.end(), [&](const EntryPattern& p) {
                return !p.everything() && p.matches(path);
            });
        });
        add_descendants(x, left_out);
        for (std::size_t i = 0; i < n; ++i)
            chosen[i] = chosen[i] && !left_out[i];
    }
    return chosen;
}

} // namespace packer::engine
