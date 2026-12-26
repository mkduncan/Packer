// The recovery record of format 1.2 (docs/format/format-v1.md Section 14):
// parity from which damaged sectors of an archive are computed. It covers the
// bytes as they are stored, so an encrypted archive needs no password here.
#pragma once

#include "archive/format.hpp"
#include "core/bytes.hpp"
#include "core/error.hpp"
#include "core/hash.hpp"
#include "filesystem/file.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace packer::archive {

inline constexpr std::size_t kSectorSize = 4096;
inline constexpr std::uint32_t kControlMagic = 0x31524B50; // "PKR1"
inline constexpr unsigned kMinRecoveryPercent = 1;
inline constexpr unsigned kMaxRecoveryPercent = 50;

using TrailerBytes = std::array<std::uint8_t, kTrailerSize>;

// A part of the archive with parity of its own, and its part of the record:
// control sectors, parity sectors, and the other half of the control sectors.
struct RecoverySegment {
    std::uint64_t first = 0;          // number of its first data sector in the archive
    std::uint64_t data = 0;           // data sectors
    std::uint64_t parity = 0;         // parity sectors: as many lost sectors can be rebuilt
    std::uint64_t control = 0;        // control sectors with the checksums of the others
    std::uint64_t control_parity = 0; // control sectors with parity of those
    std::uint64_t offset = 0;         // of its part of the record, in the archive

    [[nodiscard]] std::uint64_t controls() const noexcept { return control + control_parity; }
    [[nodiscard]] std::uint64_t controls_before() const noexcept { return (controls() + 1) / 2; }
    [[nodiscard]] std::uint64_t control_offset(std::uint64_t i) const noexcept {
        return offset + (i < controls_before() ? i : i + parity) * kSectorSize;
    }
    [[nodiscard]] std::uint64_t parity_offset() const noexcept {
        return offset + controls_before() * kSectorSize;
    }
};

struct RecoveryLayout {
    std::uint64_t record_offset = 0; // the record protects everything before it
    std::uint64_t parity = 0;        // parity sectors of all segments
    std::uint64_t archive_size = 0;  // with the record and the trailer
    std::vector<RecoverySegment> segments;
};

// Where everything lies when `parity` sectors protect the bytes before
// `record_offset`; *corrupt* when no writer makes such a record.
Result<RecoveryLayout> recovery_layout(std::uint64_t record_offset, std::uint64_t parity);
// Parity sectors for `percent` of the sectors before `record_offset`.
std::uint64_t recovery_parity(std::uint64_t record_offset, unsigned percent) noexcept;

// Called with the bytes read since the last call; an error ends the work.
using RecoveryStep = std::function<Status(std::uint64_t bytes)>;

// Computes the record from the bytes before `layout.record_offset` and hands it
// to `write` in order. Appends the BLAKE3-256 of each segment's data to `digests`.
Status write_recovery_record(const fs::InputFile& in, const RecoveryLayout& layout,
                             const TrailerBytes& trailer, unsigned threads,
                             const std::function<Status(ByteSpan)>& write, const RecoveryStep& step,
                             std::vector<Digest256>* digests = nullptr);

struct RecoveryRecord {
    RecoveryLayout layout;
    TrailerBytes trailer{}; // the archive's, as every control sector repeats it
};

// Looks for a control sector from the end of the file on; no value when there is none.
Result<std::optional<RecoveryRecord>> find_recovery_record(const fs::InputFile& in, std::uint64_t file_size,
                                                           const RecoveryStep& step);

struct SegmentState {
    bool readable = false; // enough control sectors are intact to know the checksums
    std::uint64_t lost_controls = 0;
    std::vector<std::uint64_t> lost_data;   // sectors counted from the segment's first
    std::vector<std::uint64_t> lost_parity; // likewise
    Digest256 digest{};

    [[nodiscard]] std::uint64_t lost() const noexcept { return lost_data.size() + lost_parity.size(); }
    [[nodiscard]] bool intact() const noexcept { return readable && lost_controls == 0 && lost() == 0; }
};

// Compares a segment with its checksums. Without `with_data` only the record is read.
Result<SegmentState> examine_segment(const fs::InputFile& in, const RecoveryRecord& record,
                                     std::size_t segment, bool with_data, unsigned threads,
                                     const RecoveryStep& step);

// Copies a segment's data to the same place in `out`, with the lost sectors
// rebuilt. The caller compares the result with `state.digest`.
Status restore_segment(const fs::InputFile& in, const RecoverySegment& segment, const SegmentState& state,
                       unsigned threads, fs::OutputFile& out, const RecoveryStep& step);

} // namespace packer::archive
