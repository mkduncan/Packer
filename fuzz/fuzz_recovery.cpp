// Fuzz target: a file whose control sectors claim anything. Their checksums are
// put right first, so that the fields behind them are reached. A repair ends with
// a result or a structured error, and what it writes needs no further repair.
#include "archive/codec.hpp"
#include "archive/recovery.hpp"
#include "core/hash.hpp"
#include "engine/repair.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

using namespace packer;
namespace stdfs = std::filesystem;

namespace {

struct Scratch {
    stdfs::path root;
    Scratch() {
        std::random_device rd;
        root = stdfs::temp_directory_path() /
               ("packer-fuzz-recovery-" + std::to_string(rd()) + "-" + std::to_string(rd()));
        stdfs::create_directories(root);
    }
    ~Scratch() {
        std::error_code ec;
        stdfs::remove_all(root, ec);
    }
} g_scratch;

void put_checksum(MutableByteSpan part) {
    const std::uint64_t sum = xxh3_64(part.first(part.size() - 8));
    std::memcpy(part.data() + part.size() - 8, &sum, 8);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    Bytes file(data, data + size);
    for (std::size_t at = 0; at + archive::kSectorSize <= file.size(); at += archive::kSectorSize) {
        const MutableByteSpan sector(file.data() + at, archive::kSectorSize);
        std::uint32_t magic = 0;
        std::memcpy(&magic, sector.data(), sizeof(magic));
        if (magic != archive::kControlMagic)
            continue;
        put_checksum(sector.subspan(56, archive::kTrailerSize));
        put_checksum(sector);
    }
    engine::RepairOptions o;
    o.archive = g_scratch.root / "in.pkra";
    o.output = g_scratch.root / "out.pkra";
    o.threads = 1;
    {
        std::ofstream f(o.archive, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    }
    std::error_code ec;
    stdfs::remove(o.output, ec);
    engine::Progress pr;
    const auto r = engine::repair_archive(o, pr);
    if (!r || !r->written) {
        if (stdfs::exists(o.output, ec))
            std::abort();
        return 0;
    }
    engine::RepairOptions again;
    again.archive = o.output;
    again.dry_run = true;
    again.threads = 1;
    const auto r2 = engine::repair_archive(again, pr);
    if (!r2 || r2->damaged() || stdfs::file_size(o.output) != r->archive_bytes)
        std::abort();
    return 0;
}
