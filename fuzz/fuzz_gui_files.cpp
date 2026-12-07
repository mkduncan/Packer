// Fuzz target: GUI configuration and state file parsers (settings.json,
// layout.ini, language.json translation catalog, and history.json).
// Byte 0 selects which parser receives the remaining payload.
#include "config/layout.hpp"
#include "config/settings.hpp"
#include "gui/i18n.hpp"
#include "gui/model.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

struct Scratch {
    stdfs::path root;
    Scratch() {
        std::random_device rd;
        root = stdfs::temp_directory_path() /
               ("packer-fuzz-gui-files-" + std::to_string(rd()) + "-" + std::to_string(rd()));
        std::error_code ec;
        stdfs::create_directories(root, ec);
    }
    ~Scratch() {
        std::error_code ec;
        stdfs::remove_all(root, ec);
    }
} g_scratch;

void write_bytes(const stdfs::path& p, const std::uint8_t* data, std::size_t size) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2)
        return 0;
    const std::uint8_t kind = data[0] % 4;
    const std::size_t n = std::min<std::size_t>(size - 1, 256u << 10);
    const std::string_view sv(reinterpret_cast<const char*>(data + 1), n);

    if (kind == 0) {
        const auto lr = config::parse_settings(sv);
        (void)config::validate_settings(lr.settings);
        return 0;
    }
    if (kind == 1) {
        (void)config::parse_layout(sv);
        return 0;
    }
    if (kind == 2) {
        const stdfs::path lang = g_scratch.root / "language.json";
        write_bytes(lang, data + 1, n);
        (void)gui::load_catalog(lang);
        (void)gui::T("Create archive");
        (void)gui::T("%d of %d items (%s)");
        gui::clear_catalog();
        return 0;
    }
    // kind == 3: history.json + settings.json inside a fresh config directory
    std::error_code ec;
    const stdfs::path cfg = g_scratch.root / "cfg";
    stdfs::remove_all(cfg, ec);
    stdfs::create_directories(cfg, ec);
    write_bytes(cfg / "history.json", data + 1, n);
    {
        gui::Model m(cfg);
        (void)m.jobs();
    }
    stdfs::remove_all(cfg, ec);
    return 0;
}
