// Persistent, rotating diagnostic log (Section 15.14). Lines are appended to
// "<dir>/packer-gui.log"; when a line would take the file past its size
// limit, the file becomes "packer-gui.1.log" (older files shift up by one)
// and a new file is started, keeping at most `max_files` files.
#pragma once

#include "core/error.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace packer::gui {

class DiagnosticLog {
public:
    DiagnosticLog(std::filesystem::path dir, std::uint64_t max_bytes, unsigned max_files);
    void set_limits(std::uint64_t max_bytes, unsigned max_files);
    // Appends "<UTC time> <LEVEL> <text>" as one line (line breaks in the
    // text become spaces).
    Status write(std::string_view level, std::chrono::system_clock::time_point when, std::string_view text);
    [[nodiscard]] const std::filesystem::path& dir() const noexcept { return dir_; }
    [[nodiscard]] std::filesystem::path file(unsigned n = 0) const; // n > 0: the n-th older file

private:
    Status open();
    Status rotate();

    std::filesystem::path dir_;
    std::uint64_t max_bytes_;
    unsigned max_files_;
    std::ofstream out_;
    std::uint64_t size_ = 0;
};

} // namespace packer::gui
