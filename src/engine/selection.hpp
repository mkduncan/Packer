// Which entries of an archive a command works on: those that names and patterns choose.
#pragma once

#include "archive/format.hpp"
#include "core/error.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace packer::engine {

// A name of an entry, or a pattern.
//  - A name is the path of one entry from the top, compared exactly.
//  - A pattern without a slash applies to the name of an entry in any folder: "*.txt".
//  - A pattern with a slash applies to the path from the top, folder by folder. "**" stands for any number of
//    folders: "docs/**" is everything below docs, "**/test/*.c" the C files in every folder named test.
//  - '*' stands for any characters of a name, '?' for one. Case of A to Z does not matter, as for the names
//  that
//    `create --exclude` takes.
// Both kinds of slash separate folders, on every system.
class EntryPattern {
public:
    enum class Kind : std::uint8_t {
        name_or_pattern, // a pattern when it holds '*' or '?'
        name,
        pattern, // also without them: "build" is any entry of that name, as for `create --exclude`
    };
    EntryPattern(std::string_view text, Kind kind);

    // Whether the entry with this path is meant itself, not only a folder above it. `path` goes from the top
    // to the entry's name.
    [[nodiscard]] bool matches(std::span<const std::string_view> path) const;
    // Nothing is left of the text without its slashes: the archive as a whole.
    [[nodiscard]] bool everything() const noexcept { return parts_.empty(); }
    [[nodiscard]] bool is_pattern() const noexcept { return pattern_; }

private:
    std::vector<std::string> parts_;
    bool pattern_ = false;
    bool any_folder_ = false;
};

struct Selection {
    std::vector<std::string> select;  // names and patterns; none: every entry
    std::vector<std::string> exclude; // patterns of what is left out of that
    bool literal = false;             // `select` holds names only
};

// For each entry whether `s` chooses it: what a name or pattern means, and everything below it. The folders
// above are not chosen with it. not_found when one of `select` means nothing in the archive.
Result<std::vector<bool>> choose_entries(const archive::Index& x, const Selection& s);

} // namespace packer::engine
