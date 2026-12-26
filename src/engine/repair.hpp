// Repair of a damaged archive from its recovery record (format 1.2). The
// damaged file is only read; the repaired archive is a new file.
#pragma once

#include "core/error.hpp"
#include "engine/progress.hpp"

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>

namespace packer::engine {

struct RepairOptions {
    std::filesystem::path archive;
    std::filesystem::path output; // empty: "<name>.repaired.pkra" beside the archive
    bool overwrite = false;
    bool dry_run = false;
    unsigned threads = 0; // 0 = all logical processors
};

struct RepairReport {
    std::filesystem::path archive;
    std::filesystem::path output;
    std::uint64_t file_bytes = 0;    // of the damaged file
    std::uint64_t archive_bytes = 0; // of the archive as it was created
    std::uint64_t data_sectors = 0;
    std::uint64_t parity_sectors = 0; // as many damaged data and parity sectors can be repaired
    std::uint64_t damaged_data = 0;
    std::uint64_t damaged_parity = 0;
    std::uint64_t damaged_controls = 0;
    bool end_damaged = false; // the trailer, or the length of the file
    std::string unrepairable; // why nothing can be repaired; empty when it can
    bool written = false;
    double seconds = 0.0;

    [[nodiscard]] bool damaged() const noexcept {
        return damaged_data || damaged_parity || damaged_controls || end_damaged || !unrepairable.empty();
    }
};

// Fails with not_found when the file has no recovery record. Damage beyond the
// record is a report with `unrepairable`, and nothing is written.
Result<RepairReport> repair_archive(const RepairOptions& options, Progress& progress,
                                    const std::stop_token& stop = {});

} // namespace packer::engine
