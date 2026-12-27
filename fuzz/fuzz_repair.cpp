// Fuzz target: repair of a damaged archive. The input says which sectors of a
// valid archive to overwrite and where to cut it off. With no more damage than
// the record can repair the result must be the archive to the byte; otherwise
// nothing may be written.
#include "archive/recovery.hpp"
#include "config/profile.hpp"
#include "engine/create.hpp"
#include "engine/repair.hpp"
#include "filesystem/file.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

constexpr std::size_t kSector = archive::kSectorSize;

struct Archive {
    stdfs::path root;
    Bytes bytes;
    std::uint64_t data = 0, parity = 0;

    Archive() {
        std::random_device rd;
        root = stdfs::temp_directory_path() /
               ("packer-fuzz-repair-" + std::to_string(rd()) + "-" + std::to_string(rd()));
        stdfs::create_directories(root / "in");
        {
            std::mt19937 g(1);
            std::ofstream f(root / "in" / "noise.bin", std::ios::binary);
            for (int i = 0; i < 120'000; ++i)
                f.put(static_cast<char>(g()));
        }
        engine::CreateOptions o;
        o.inputs = {root / "in"};
        o.output = root / "whole.pkra";
        o.profile = *config::find_builtin("Quick");
        o.deterministic = true;
        o.threads = 1;
        o.recovery_percent = 20;
        engine::Progress pr;
        engine::RepairOptions check;
        check.archive = o.output;
        check.dry_run = true;
        if (!engine::create_archive(o, pr) || !fs::read_whole_file(o.output, bytes, 1u << 20))
            std::abort();
        const auto r = engine::repair_archive(check, pr);
        if (!r || r->damaged())
            std::abort();
        data = r->data_sectors;
        parity = r->parity_sectors;
    }
    ~Archive() {
        std::error_code ec;
        stdfs::remove_all(root, ec);
    }
};

} // namespace

// The first two bytes: bytes to cut off the end. Then pairs: sector, and the
// value to add to its bytes.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const Archive whole;
    if (size < 2)
        return 0;
    Bytes bad = whole.bytes;
    std::set<std::size_t> hit;
    for (std::size_t i = 2; i + 2 <= size; i += 2) {
        const std::size_t at = data[i] * kSector;
        if (at >= bad.size() || data[i + 1] == 0 || !hit.insert(data[i]).second)
            continue;
        for (std::size_t b = at; b < std::min(bad.size(), at + kSector); ++b)
            bad[b] = static_cast<std::uint8_t>(bad[b] + data[i + 1]);
    }
    const std::size_t cut = std::min<std::size_t>((data[0] | (data[1] << 8)) * 2, bad.size());
    bad.resize(bad.size() - cut);
    for (std::size_t s = bad.size() / kSector; cut != 0 && s * kSector < whole.bytes.size(); ++s)
        hit.insert(s);
    // The last 64 bytes, the trailer, come from the control sectors.
    hit.erase(whole.bytes.size() / kSector);

    engine::RepairOptions o;
    o.archive = whole.root / "bad.pkra";
    o.output = whole.root / "good.pkra";
    o.threads = 1;
    {
        std::ofstream f(o.archive, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bad.data()), static_cast<std::streamsize>(bad.size()));
    }
    std::error_code ec;
    stdfs::remove(o.output, ec);
    engine::Progress pr;
    const auto r = engine::repair_archive(o, pr);
    const bool written = stdfs::exists(o.output, ec);
    if (written) {
        Bytes good;
        if (!r || !r->written || !fs::read_whole_file(o.output, good, 1u << 20) || good != whole.bytes)
            std::abort();
    } else if (hit.size() <= std::min<std::uint64_t>(whole.parity, 8) && bad != whole.bytes) {
        std::abort(); // so little damage never reaches the checksums' parity
    }
    return 0;
}
