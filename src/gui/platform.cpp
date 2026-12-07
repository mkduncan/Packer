#include "gui/platform.hpp"

#include "core/unicode.hpp"

#include <SDL3/SDL.h>
#include <memory>

namespace packer::gui {

std::filesystem::path path_from_utf8(const char* s) {
#if defined(_WIN32)
    return std::filesystem::path(unicode::wtf8_to_wide(s));
#else
    return std::filesystem::path(s);
#endif
}

std::string utf8_from_path(const std::filesystem::path& p) {
#if defined(_WIN32)
    return unicode::wide_to_wtf8(p.native());
#else
    return p.native();
#endif
}

namespace {

void SDLCALL on_dialog(void* userdata, const char* const* files, int) {
    std::unique_ptr<PathsCallback> cb(static_cast<PathsCallback*>(userdata));
    std::vector<std::filesystem::path> out;
    if (files)
        for (auto f = files; *f; ++f)
            out.push_back(path_from_utf8(*f));
    (*cb)(std::move(out));
}

const SDL_DialogFileFilter kArchiveFilter[] = {{"Packer archives", "pkra"}, {"All files", "*"}};
const SDL_DialogFileFilter kProfileFilter[] = {{"Profiles", "json"}, {"All files", "*"}};
const SDL_DialogFileFilter kReportFilter[] = {{"Reports (JSON)", "json"}, {"All files", "*"}};
const SDL_DialogFileFilter kTableFilter[] = {
    {"Tables (CSV)", "csv"}, {"Reports (JSON)", "json"}, {"All files", "*"}};

} // namespace

void Platform::open_files(PathsCallback cb, bool archives_only) {
    auto* ud = new PathsCallback(std::move(cb));
    SDL_ShowOpenFileDialog(on_dialog, ud, window_, archives_only ? kArchiveFilter : nullptr,
                           archives_only ? 2 : 0, nullptr, !archives_only);
}

void Platform::open_folders(PathsCallback cb) {
    auto* ud = new PathsCallback(std::move(cb));
    SDL_ShowOpenFolderDialog(on_dialog, ud, window_, nullptr, true);
}

void Platform::save_archive(PathsCallback cb, const std::filesystem::path& suggestion) {
    auto* ud = new PathsCallback(std::move(cb));
    const std::string loc = utf8_from_path(suggestion);
    SDL_ShowSaveFileDialog(on_dialog, ud, window_, kArchiveFilter, 2, loc.empty() ? nullptr : loc.c_str());
}

void Platform::open_profile(PathsCallback cb) {
    auto* ud = new PathsCallback(std::move(cb));
    SDL_ShowOpenFileDialog(on_dialog, ud, window_, kProfileFilter, 2, nullptr, false);
}

void Platform::save_profile(PathsCallback cb, const std::filesystem::path& suggestion) {
    auto* ud = new PathsCallback(std::move(cb));
    const std::string loc = utf8_from_path(suggestion);
    SDL_ShowSaveFileDialog(on_dialog, ud, window_, kProfileFilter, 2, loc.empty() ? nullptr : loc.c_str());
}

void Platform::save_report(PathsCallback cb, const std::filesystem::path& suggestion) {
    auto* ud = new PathsCallback(std::move(cb));
    const std::string loc = utf8_from_path(suggestion);
    SDL_ShowSaveFileDialog(on_dialog, ud, window_, kReportFilter, 2, loc.empty() ? nullptr : loc.c_str());
}

void Platform::save_table(PathsCallback cb, const std::filesystem::path& suggestion) {
    auto* ud = new PathsCallback(std::move(cb));
    const std::string loc = utf8_from_path(suggestion);
    SDL_ShowSaveFileDialog(on_dialog, ud, window_, kTableFilter, 3, loc.empty() ? nullptr : loc.c_str());
}

void Platform::attention() {
    if (window_ && !(SDL_GetWindowFlags(window_) & SDL_WINDOW_INPUT_FOCUS))
        SDL_FlashWindow(window_, SDL_FLASH_UNTIL_FOCUSED);
}

void Platform::reveal(const std::filesystem::path& folder) {
    std::string url = "file:///" + utf8_from_path(folder);
    for (auto& c : url)
        if (c == '\\')
            c = '/';
    SDL_OpenURL(url.c_str());
}

} // namespace packer::gui
