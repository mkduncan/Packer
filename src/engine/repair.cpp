#include "engine/repair.hpp"

#include "archive/format.hpp"
#include "archive/recovery.hpp"
#include "core/bytes.hpp"
#include "filesystem/file.hpp"
#include "filesystem/os.hpp"

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace packer::engine {

using namespace archive;

Result<RepairReport> repair_archive(const RepairOptions& o, Progress& pr, const std::stop_token& stop) {
    RepairReport rep;
    rep.archive = o.archive;
    rep.output = o.output;
    if (rep.output.empty()) {
        rep.output = o.archive;
        rep.output.replace_extension(std::string(".repaired") + std::string(kFileExtension));
    }
    pr.reset(JobPhase::verifying);
    std::error_code ec;
    if (std::filesystem::equivalent(rep.output, o.archive, ec))
        return make_error(ErrorCode::invalid_argument,
                          "the repaired archive needs a name of its own: the damaged file is kept");
    if (!o.dry_run && !o.overwrite && std::filesystem::exists(rep.output, ec))
        return make_error(ErrorCode::already_exists,
                          "'" + fs::os::display(rep.output) +
                              "' already exists and replacing it was not requested");
    PACKER_TRY_ASSIGN(const fs::InputFile in, fs::InputFile::open(o.archive));
    PACKER_TRY_ASSIGN(const fs::FileStamp stamp, in.stamp());
    rep.file_bytes = stamp.size;
    const unsigned threads = o.threads ? o.threads : std::max(1u, std::thread::hardware_concurrency());
    const RecoveryStep step = [&](std::uint64_t bytes) -> Status {
        pr.done_bytes += bytes;
        pr.pause_point(stop);
        if (stop.stop_requested())
            return make_error(ErrorCode::cancelled, "cancelled");
        return {};
    };
    PACKER_TRY_ASSIGN(const std::optional<RecoveryRecord> record,
                      find_recovery_record(in, rep.file_bytes, step));
    if (!record)
        return make_error(ErrorCode::not_found,
                          "'" + fs::os::display(o.archive) +
                              "' has no recovery record (an archive gets one with create --recovery)");
    const RecoveryLayout& layout = record->layout;
    rep.archive_bytes = layout.archive_size;
    rep.data_sectors = layout.record_offset / kSectorSize;
    rep.parity_sectors = layout.parity;
    const auto finish = [&] {
        rep.seconds = pr.elapsed_seconds();
        pr.phase = rep.unrepairable.empty() ? JobPhase::finished : JobPhase::failed;
        return rep;
    };

    // A record that claims more than the file can hold must not cost more than the file.
    if (const std::uint64_t present = std::min(rep.file_bytes / kSectorSize, rep.data_sectors);
        rep.data_sectors - present > layout.parity) {
        rep.damaged_data = rep.data_sectors - present;
        rep.unrepairable = std::format("the file ends {} sectors early, and {} can be repaired",
                                       rep.damaged_data, layout.parity);
        return finish();
    }
    pr.total_bytes = pr.done_bytes + layout.archive_size * (o.dry_run ? 1 : 3);
    std::vector<SegmentState> states;
    states.reserve(layout.segments.size());
    for (std::size_t g = 0; g < layout.segments.size(); ++g) {
        const RecoverySegment& s = layout.segments[g];
        PACKER_TRY_ASSIGN(SegmentState state, examine_segment(in, *record, g, true, threads, step));
        rep.damaged_data += state.lost_data.size();
        rep.damaged_parity += state.lost_parity.size();
        rep.damaged_controls += state.lost_controls;
        const std::string where = layout.segments.size() == 1
                                      ? std::string()
                                      : std::format(" in part {} of {}", g + 1, layout.segments.size());
        if (rep.unrepairable.empty() && !state.readable)
            rep.unrepairable = std::format("{} of the {} sectors with checksums are damaged{}, and {} can be",
                                           state.lost_controls, s.controls(), where, s.control_parity);
        else if (rep.unrepairable.empty() && state.lost() > s.parity)
            rep.unrepairable = std::format("{} sectors are damaged{}, and {} can be repaired", state.lost(),
                                           where, s.parity);
        states.push_back(std::move(state));
    }
    TrailerBytes end{};
    const auto got = in.read_at(layout.archive_size - kTrailerSize, end);
    rep.end_damaged =
        rep.file_bytes != layout.archive_size || !got || *got != end.size() || end != record->trailer;
    if (!rep.unrepairable.empty() || !rep.damaged() || o.dry_run)
        return finish();

    pr.phase = JobPhase::writing;
    PACKER_TRY_ASSIGN(fs::OutputFile out, fs::OutputFile::create_temp_for(rep.output));
    for (std::size_t g = 0; g < layout.segments.size(); ++g)
        PACKER_TRY_STATUS(restore_segment(in, layout.segments[g], states[g], threads, out, step));
    {
        PACKER_TRY_ASSIGN(const fs::InputFile restored, fs::InputFile::open(out.temp_path()));
        std::uint64_t offset = layout.record_offset;
        std::vector<Digest256> digests;
        PACKER_TRY_STATUS(write_recovery_record(
            restored, layout, record->trailer, threads,
            [&](ByteSpan b) {
                const std::uint64_t at = std::exchange(offset, offset + b.size());
                return out.write_at(at, b);
            },
            step, &digests));
        for (std::size_t g = 0; g < digests.size(); ++g)
            if (digests[g] != states[g].digest)
                return make_error(ErrorCode::verification_failed,
                                  "the repaired archive does not match the digest in its recovery record; "
                                  "nothing was written");
        PACKER_TRY_STATUS(out.write_at(offset, record->trailer));
    }
    PACKER_TRY_STATUS(out.commit(o.overwrite));
    rep.written = true;
    pr.output_bytes = layout.archive_size;
    return finish();
}

} // namespace packer::engine
