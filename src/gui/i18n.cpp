#include "gui/i18n.hpp"

#include "core/bytes.hpp"
#include "filesystem/file.hpp"

#include <nlohmann/json.hpp>
#include <string_view>
#include <unordered_map>

namespace packer::gui {
namespace {

std::unordered_map<std::string_view, std::string>& catalog() {
    static std::unordered_map<std::string_view, std::string> c;
    return c;
}
std::unordered_map<std::string, std::string>& keys() {
    static std::unordered_map<std::string, std::string> k;
    return k;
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
    catalog().clear();
    for (auto it = j.begin(); it != j.end(); ++it)
        if (it.value().is_string())
            keys()[it.key()] = it.value().get<std::string>();
    return true;
}

const char* T(const char* english) {
    if (keys().empty())
        return english;
    auto& c = catalog();
    if (auto it = c.find(english); it != c.end())
        return it->second.c_str();
    auto k = keys().find(english);
    if (k == keys().end())
        return english;
    return c.emplace(std::string_view(english), k->second).first->second.c_str();
}

} // namespace packer::gui
