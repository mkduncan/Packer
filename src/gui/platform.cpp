#include "gui/platform.hpp"

#include "core/unicode.hpp"

#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>

#if defined(_WIN32)
// clang-format off
#include <windows.h>
#include <psapi.h>
// clang-format on
#endif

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

ProcessUsage sample_process_usage() {
    ProcessUsage u;
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        u.resident_bytes = pmc.WorkingSetSize;
    static ULONGLONG last_cpu = 0;
    static auto last_wall = std::chrono::steady_clock::now();
    FILETIME c, e, k, us;
    if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &us)) {
        const ULONGLONG cpu = ((static_cast<ULONGLONG>(k.dwHighDateTime) << 32) | k.dwLowDateTime) +
                              ((static_cast<ULONGLONG>(us.dwHighDateTime) << 32) | us.dwLowDateTime);
        const auto now = std::chrono::steady_clock::now();
        const double wall = std::chrono::duration<double>(now - last_wall).count();
        static const unsigned cpus = std::max(1u, std::thread::hardware_concurrency());
        if (last_cpu && wall > 0)
            u.cpu_percent = 100.0 * (static_cast<double>(cpu - last_cpu) / 1e7) / wall / cpus;
        last_cpu = cpu;
        last_wall = now;
    }
#endif
    return u;
}

} // namespace packer::gui
