#include "gui/diagnostic_log.hpp"

#include <algorithm>
#include <ctime>
#include <format>
#include <string>

namespace packer::gui {

namespace {

// UTC through the C runtime: std::chrono time zones would load the system
// ICU DLL, which the static-link policy does not allow.
std::string utc_stamp(std::chrono::system_clock::time_point when) {
    using namespace std::chrono;
    const auto ms = duration_cast<milliseconds>(when.time_since_epoch()).count();
    const std::time_t t = static_cast<std::time_t>(ms / 1000);
    std::tm tm{};
#if defined(_WIN32)
    if (gmtime_s(&tm, &t) != 0)
        return "-";
#else
    if (!gmtime_r(&t, &tm))
        return "-";
#endif
    char buf[32]{};
    const std::size_t n = std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
    if (!n)
        return "-";
    return std::format("{}.{:03}Z", std::string_view(buf, n), ms % 1000);
}

} // namespace

DiagnosticLog::DiagnosticLog(std::filesystem::path dir, std::uint64_t max_bytes, unsigned max_files)
    : dir_(std::move(dir)), max_bytes_(max_bytes), max_files_(std::max(1u, max_files)) {}

void DiagnosticLog::set_limits(std::uint64_t max_bytes, unsigned max_files) {
    max_bytes_ = max_bytes;
    max_files_ = std::max(1u, max_files);
}

std::filesystem::path DiagnosticLog::file(unsigned n) const {
    return dir_ / (n ? std::format("packer-gui.{}.log", n) : std::string("packer-gui.log"));
}

Status DiagnosticLog::open() {
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    const auto f = file();
    size_ = std::filesystem::exists(f, ec) ? std::filesystem::file_size(f, ec) : 0;
    if (ec)
        size_ = 0;
    out_.open(f, std::ios::binary | std::ios::app);
    if (!out_)
        return make_error(ErrorCode::io, "cannot open the diagnostic log " + f.string());
    return {};
}

Status DiagnosticLog::rotate() {
    out_.close();
    std::error_code ec;
    if (max_files_ > 1) {
        std::filesystem::remove(file(max_files_ - 1), ec);
        for (unsigned n = max_files_ - 1; n-- > 1;)
            if (std::filesystem::exists(file(n), ec))
                std::filesystem::rename(file(n), file(n + 1), ec);
        std::filesystem::rename(file(), file(1), ec);
    } else {
        std::filesystem::remove(file(), ec);
    }
    if (ec)
        return make_error(ErrorCode::io, "cannot rotate the diagnostic log: " + ec.message());
    // Files beyond the limit (from a larger earlier setting) are removed.
    for (unsigned n = max_files_; std::filesystem::exists(file(n), ec); ++n)
        std::filesystem::remove(file(n), ec);
    return open();
}

Status DiagnosticLog::write(std::string_view level, std::chrono::system_clock::time_point when,
                            std::string_view text) {
    std::string line = std::format("{} {:<7} ", utc_stamp(when), level);
    for (const char c : text)
        line += (c == '\n' || c == '\r') ? ' ' : c;
    line += '\n';
    if (!out_.is_open())
        PACKER_TRY_STATUS(open());
    if (size_ > 0 && size_ + line.size() > max_bytes_)
        PACKER_TRY_STATUS(rotate());
    out_.write(line.data(), static_cast<std::streamsize>(line.size()));
    out_.flush();
    if (!out_)
        return make_error(ErrorCode::io, "cannot write the diagnostic log " + file().string());
    size_ += line.size();
    return {};
}

} // namespace packer::gui
