// Thin platform adapters for the GUI (Section 15.1): native file dialogs,
// opening a folder in the system file manager, and process resource usage.
#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

struct SDL_Window;

namespace packer::gui {

// Dialog results arrive asynchronously, possibly on another thread; an empty
// vector means the user cancelled.
using PathsCallback = std::function<void(std::vector<std::filesystem::path>)>;

class Platform {
public:
    explicit Platform(SDL_Window* window) : window_(window) {}
    virtual ~Platform() = default;
    virtual void open_files(PathsCallback cb, bool archives_only);
    virtual void open_folders(PathsCallback cb);
    virtual void save_archive(PathsCallback cb, const std::filesystem::path& suggestion);
    virtual void open_profile(PathsCallback cb);
    virtual void save_profile(PathsCallback cb, const std::filesystem::path& suggestion);
    virtual void save_report(PathsCallback cb, const std::filesystem::path& suggestion);
    virtual void save_table(PathsCallback cb, const std::filesystem::path& suggestion); // CSV or JSON
    virtual void reveal(const std::filesystem::path& folder);
    // Asks for the user's attention (flashes the taskbar button) when the
    // window does not have the input focus.
    virtual void attention();

private:
    SDL_Window* window_;
};

struct ProcessUsage {
    std::uint64_t resident_bytes = 0;
    double cpu_percent = 0; // of all logical processors, since the previous sample
};
// Samples process memory and CPU use; call at most a few times per second.
ProcessUsage sample_process_usage();

std::filesystem::path path_from_utf8(const char* s);
std::string utf8_from_path(const std::filesystem::path& p);

} // namespace packer::gui
