#include "gui/i18n.hpp"

#include "core/bytes.hpp"
#include "filesystem/file.hpp"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace packer::gui {
namespace {

struct StringHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
    std::size_t operator()(const std::string& s) const noexcept { return std::hash<std::string_view>{}(s); }
};

std::unordered_map<std::string, std::string, StringHash, std::equal_to<>>& keys() {
    static std::unordered_map<std::string, std::string, StringHash, std::equal_to<>> k;
    return k;
}

// Extracts the ordered printf conversion specifiers (length + type, plus '*'
// dynamic width/precision markers). Returns nullopt if a '%' directive is
// malformed or uses an unsupported specifier.
std::optional<std::vector<std::string>> printf_specifiers(std::string_view s) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%')
            continue;
        ++i;
        if (i >= s.size())
            return std::nullopt;
        if (s[i] == '%')
            continue;
        // Flags
        while (i < s.size() && (s[i] == '-' || s[i] == '+' || s[i] == ' ' || s[i] == '#' || s[i] == '0'))
            ++i;
        // Width
        if (i < s.size() && s[i] == '*') {
            out.emplace_back("*");
            ++i;
        } else {
            while (i < s.size() && s[i] >= '0' && s[i] <= '9')
                ++i;
        }
        // Precision
        if (i < s.size() && s[i] == '.') {
            ++i;
            if (i < s.size() && s[i] == '*') {
                out.emplace_back("*");
                ++i;
            } else {
                while (i < s.size() && s[i] >= '0' && s[i] <= '9')
                    ++i;
            }
        }
        // Length modifier
        std::string spec;
        if (i + 1 < s.size() && ((s[i] == 'h' && s[i + 1] == 'h') || (s[i] == 'l' && s[i + 1] == 'l'))) {
            spec.append(s.substr(i, 2));
            i += 2;
        } else if (i < s.size() &&
                   (s[i] == 'h' || s[i] == 'l' || s[i] == 'j' || s[i] == 'z' || s[i] == 't' || s[i] == 'L')) {
            spec.push_back(s[i]);
            ++i;
        }
        if (i >= s.size())
            return std::nullopt;
        const char conv = s[i];
        switch (conv) {
        case 'd':
        case 'i':
        case 'u':
        case 'o':
        case 'x':
        case 'X':
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
        case 'a':
        case 'A':
        case 'c':
        case 's':
        case 'p':
            spec.push_back(conv);
            out.push_back(std::move(spec));
            break;
        default:
            // Reject %n and unknown conversion specifiers.
            return std::nullopt;
        }
    }
    return out;
}

} // namespace

bool load_catalog(const std::filesystem::path& file) {
    Bytes data;
    if (!fs::read_whole_file(file, data, 16u << 20))
        return false;
    auto j = nlohmann::json::parse(data.begin(), data.end(), nullptr, false);
    if (!j.is_object())
        return false;
    keys().clear();
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!it.value().is_string())
            continue;
        const std::string& key = it.key();
        const std::string val = it.value().get<std::string>();
        const auto kspec = printf_specifiers(key);
        const auto vspec = printf_specifiers(val);
        if (!kspec || !vspec || *kspec != *vspec)
            continue;
        keys()[key] = val;
    }
    return true;
}

void clear_catalog() {
    keys().clear();
}

const char* T(const char* english) {
    if (!english)
        return "";
    const auto& k = keys();
    if (k.empty())
        return english;
    const auto it = k.find(std::string_view(english));
    return it == k.end() ? english : it->second.c_str();
}

} // namespace packer::gui
