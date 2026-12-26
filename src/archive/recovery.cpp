#include "archive/recovery.hpp"

#include "archive/codec.hpp"
#include "core/erasure_code.hpp"
#include "core/serialize.hpp"
#include "transforms/batch_pool.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <span>
#include <utility>

namespace packer::archive {
namespace {

using erasure::Word;
using transforms::BatchPool;

constexpr std::size_t kSectorWords = kSectorSize / sizeof(Word);
constexpr std::uint64_t kMaxSegmentParity = 16384; // bounds the buffers of a coder to 64 MiB each
// Control sector: 24 bytes of fields, the segment's digest, the trailer, the
// checksums (or parity of checksums), and the sector's own checksum.
constexpr std::size_t kControlFields = 24;
constexpr std::size_t kControlPayload = kControlFields + sizeof(Digest256) + kTrailerSize;
constexpr std::size_t kControlWords = 496;
static_assert(kControlPayload + (kControlWords + 1) * sizeof(Word) == kSectorSize);
// Sectors read at once, at least.
constexpr std::size_t kBatchSectors = 512;
// Segments that sectors which only look like control sectors may make the
// search lay out before it ends.
constexpr std::uint64_t kMaxSearchSegments = 1u << 20;

std::uint64_t div_up(std::uint64_t a, std::uint64_t b) noexcept {
    return a / b + (a % b != 0 ? 1 : 0);
}

MutableByteSpan bytes_of(std::span<Word> words) noexcept {
    return {reinterpret_cast<std::uint8_t*>(words.data()), words.size_bytes()};
}
ByteSpan bytes_of(std::span<const Word> words) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(words.data()), words.size_bytes()};
}

std::uint64_t seed_of(const TrailerBytes& trailer) noexcept {
    std::array<std::uint8_t, 16> uuid{};
    std::copy_n(trailer.begin() + 40, uuid.size(), uuid.begin());
    return uuid_seed(uuid);
}

// The code over rows of `words` words: `parity` rows for the rows of data that
// are handed over in groups of rows(). It holds rows() rows.
class Coder {
public:
    Coder(std::uint64_t parity, std::size_t words, BatchPool& pool)
        : log_(static_cast<unsigned>(std::bit_width(parity - 1))), words_(words), parity_(parity),
          sum_((std::size_t{1} << log_) * words), pool_(pool) {}

    [[nodiscard]] std::size_t rows() const noexcept { return std::size_t{1} << log_; }
    [[nodiscard]] std::span<Word> row(std::size_t r) noexcept {
        return std::span(sum_).subspan(r * words_, words_);
    }

    // Adds `groups` groups that lie in `data` one after the other; overwrites them.
    void add(std::span<Word> data, std::uint64_t first_group, std::size_t groups) {
        columns([&](std::size_t from, std::size_t n) {
            for (std::size_t g = 0; g < groups; ++g) {
                Word* const group = data.data() + g * rows() * words_ + from;
                erasure::to_coefficients({group, words_, n, log_}, (first_group + g + 1) << log_);
                for (std::size_t r = 0; r < rows(); ++r)
                    erasure::add({sum_.data() + r * words_ + from, n}, {group + r * words_, n});
            }
        });
    }

    // Turns the sum of all groups into the parity rows.
    void finish() {
        columns([&](std::size_t from, std::size_t n) {
            erasure::to_values({sum_.data() + from, words_, n, log_}, 0);
        });
    }

    // After finish() on data whose lost rows were zero: takes the stored parity
    // (rows() rows, the lost ones zero) and what is lost, in ascending order.
    void prepare(std::span<const Word> stored, std::span<const std::uint64_t> lost_parity,
                 std::span<const std::uint64_t> lost_data) {
        std::vector<std::uint64_t> lost(lost_parity.begin(), lost_parity.end());
        for (std::uint64_t p = parity_; p < rows(); ++p)
            lost.push_back(p); // never stored
        for (const std::uint64_t d : lost_data)
            lost.push_back(rows() + d);
        lost_ = {lost_data.begin(), lost_data.end()};
        factors_ = erasure::erasure_factors(log_, lost);
        columns([&](std::size_t from, std::size_t n) {
            for (std::size_t r = 0; r < rows(); ++r) {
                const std::span<Word> part(sum_.data() + r * words_ + from, n);
                erasure::add(part, stored.subspan(r * words_ + from, n));
                erasure::scale(part, factors_.parity[r]);
            }
            erasure::to_coefficients({sum_.data() + from, words_, n, log_}, 0);
        });
    }

    // Calls take(row of data, its words) for each lost row; `work` has rows() rows.
    template <typename Take>
    Status rebuild(std::span<Word> work, Take&& take) {
        for (std::size_t k = 0; k < lost_.size();) {
            const std::uint64_t group = lost_[k] >> log_;
            std::size_t end = k;
            while (end < lost_.size() && lost_[end] >> log_ == group)
                ++end;
            columns([&](std::size_t from, std::size_t n) {
                for (std::size_t r = 0; r < rows(); ++r)
                    std::copy_n(sum_.data() + r * words_ + from, n, work.data() + r * words_ + from);
                erasure::to_values({work.data() + from, words_, n, log_}, (group + 1) << log_);
                for (std::size_t i = k; i < end; ++i)
                    erasure::scale({work.data() + in_group(lost_[i]) * words_ + from, n}, factors_.data[i]);
            });
            for (; k < end; ++k)
                PACKER_TRY_STATUS(take(lost_[k], work.subspan(in_group(lost_[k]) * words_, words_)));
        }
        return {};
    }

private:
    [[nodiscard]] std::size_t in_group(std::uint64_t row) const noexcept {
        return static_cast<std::size_t>(row & (rows() - 1));
    }
    // Runs fn(first column, columns) over all columns, in cache lines of 8 words.
    template <typename Fn>
    void columns(Fn&& fn) {
        constexpr std::size_t kColumns = 64;
        pool_.run(static_cast<std::size_t>(div_up(words_, kColumns)),
                  [&](std::size_t t) { fn(t * kColumns, std::min(kColumns, words_ - t * kColumns)); });
    }

    unsigned log_;
    std::size_t words_;
    std::uint64_t parity_;
    std::vector<Word> sum_;
    BatchPool& pool_;
    std::vector<std::uint64_t> lost_;
    erasure::ErasureFactors factors_;
};

// Sectors handed to the coder at once: a whole number of groups.
std::size_t batch_sectors(const Coder& coder) noexcept {
    return std::max(coder.rows(), kBatchSectors);
}

void checksum_sectors(std::span<const Word> sectors, std::span<Word> checksums, std::uint64_t seed,
                      BatchPool& pool, Blake3* digest) {
    constexpr std::size_t kShare = 64;
    const std::size_t shares = static_cast<std::size_t>(div_up(checksums.size(), kShare));
    pool.run(shares + (digest ? 1 : 0), [&](std::size_t t) {
        if (digest && t-- == 0) {
            digest->update(bytes_of(sectors));
            return;
        }
        for (std::size_t i = t * kShare; i < std::min(checksums.size(), (t + 1) * kShare); ++i)
            checksums[i] = xxh3_64(bytes_of(sectors.subspan(i * kSectorWords, kSectorWords)), seed);
    });
}

struct Control {
    std::uint32_t index = 0;
    std::uint64_t record_offset = 0;
    std::uint32_t parity = 0;
    std::uint32_t segment = 0;
    Digest256 digest{};
    TrailerBytes trailer{};
};

Bytes encode_control(const Control& c, std::span<const Word> payload) {
    Writer w;
    w.reserve(kSectorSize);
    w.u32(kControlMagic);
    w.u32(c.index);
    w.u64(c.record_offset);
    w.u32(c.parity);
    w.u32(c.segment);
    w.fixed(c.digest);
    w.fixed(c.trailer);
    w.raw(bytes_of(payload));
    w.u64(xxh3_64(w.data()));
    return w.take();
}

std::optional<Control> decode_control(ByteSpan sector) {
    Reader r(sector, "recovery record");
    if (const auto magic = r.u32(); !magic || *magic != kControlMagic)
        return std::nullopt;
    if (xxh3_64(sector.first(kSectorSize - sizeof(Word))) !=
        load_le64(sector.data() + kSectorSize - sizeof(Word)))
        return std::nullopt;
    const auto index = r.u32();
    const auto record_offset = r.u64();
    const auto parity = r.u32();
    const auto segment = r.u32();
    const auto digest = r.fixed<sizeof(Digest256)>();
    const auto trailer = r.fixed<kTrailerSize>();
    if (!index || !record_offset || !parity || !segment || !digest || !trailer)
        return std::nullopt;
    return Control{*index, *record_offset, *parity, *segment, *digest, *trailer};
}

// Reads sectors; what the file does not have or cannot give reads as zeros.
void read_what_is_there(const fs::InputFile& in, std::uint64_t offset, std::span<Word> sectors) {
    const MutableByteSpan out = bytes_of(sectors);
    const auto part = [&](std::size_t from, std::size_t size) {
        const auto got = in.read_at(offset + from, out.subspan(from, size));
        std::ranges::fill(out.subspan(from + (got ? *got : 0), size - (got ? *got : 0)), std::uint8_t{0});
        return got.has_value();
    };
    if (!part(0, out.size()))
        for (std::size_t at = 0; at < out.size(); at += kSectorSize)
            part(at, kSectorSize);
}

} // namespace

std::uint64_t recovery_parity(std::uint64_t record_offset, unsigned percent) noexcept {
    return div_up(div_up(record_offset, kSectorSize) * percent, 100);
}

Result<RecoveryLayout> recovery_layout(std::uint64_t record_offset, std::uint64_t parity) {
    const std::uint64_t data = record_offset / kSectorSize;
    if (record_offset == 0 || record_offset % kSectorSize != 0 || record_offset >> 62 != 0)
        return make_error(ErrorCode::corrupt, "recovery record: its offset is not that of a sector");
    if (parity > UINT32_MAX || parity < div_up(data, 100 / kMinRecoveryPercent) ||
        parity > div_up(data, 100 / kMaxRecoveryPercent))
        return make_error(ErrorCode::corrupt,
                          std::format("recovery record: {} parity sectors for {} sectors", parity, data));
    RecoveryLayout l;
    l.record_offset = record_offset;
    l.parity = parity;
    const std::uint64_t segments = div_up(parity, kMaxSegmentParity);
    // `n` shared out among the segments: the first `n % segments` get one more.
    const auto share = [segments](std::uint64_t n, std::uint64_t g) {
        return n / segments + (g < n % segments ? 1 : 0);
    };
    std::uint64_t offset = record_offset, first = 0;
    l.segments.reserve(static_cast<std::size_t>(segments));
    for (std::uint64_t g = 0; g < segments; ++g) {
        RecoverySegment s;
        s.first = first;
        s.data = share(data, g);
        s.parity = share(parity, g);
        s.control = div_up(s.data + s.parity, kControlWords);
        s.control_parity = std::max(2 * s.control, std::min<std::uint64_t>(s.parity, 8));
        s.offset = offset;
        first += s.data;
        offset += (s.controls() + s.parity) * kSectorSize;
        l.segments.push_back(s);
    }
    l.archive_size = offset + kTrailerSize;
    return l;
}

Status write_recovery_record(const fs::InputFile& in, const RecoveryLayout& layout,
                             const TrailerBytes& trailer, unsigned threads,
                             const std::function<Status(ByteSpan)>& write, const RecoveryStep& step,
                             std::vector<Digest256>* digests) {
    BatchPool pool(threads);
    const std::uint64_t seed = seed_of(trailer);
    for (std::size_t g = 0; g < layout.segments.size(); ++g) {
        const RecoverySegment& s = layout.segments[g];
        std::vector<Word> checksums(static_cast<std::size_t>(s.control) * kControlWords);
        Coder coder(s.parity, kSectorWords, pool);
        Control c;
        c.record_offset = layout.record_offset;
        c.parity = static_cast<std::uint32_t>(layout.parity);
        c.segment = static_cast<std::uint32_t>(g);
        c.trailer = trailer;
        {
            Blake3 digest;
            const std::size_t batch = batch_sectors(coder);
            std::vector<Word> sectors(batch * kSectorWords);
            for (std::uint64_t at = 0; at < s.data; at += batch) {
                const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(batch, s.data - at));
                const auto filled = std::span(sectors).first(n * kSectorWords);
                PACKER_TRY_STATUS(in.read_exact_at((s.first + at) * kSectorSize, bytes_of(filled)));
                checksum_sectors(filled, std::span(checksums).subspan(static_cast<std::size_t>(at), n), seed,
                                 pool, &digest);
                const std::size_t groups = static_cast<std::size_t>(div_up(n, coder.rows()));
                std::ranges::fill(
                    std::span(sectors).first(groups * coder.rows() * kSectorWords).subspan(filled.size()),
                    Word{0});
                coder.add(sectors, at / coder.rows(), groups);
                PACKER_TRY_STATUS(step(filled.size_bytes()));
            }
            c.digest = digest.finalize();
        }
        if (digests)
            digests->push_back(c.digest);
        coder.finish();
        const auto parity =
            std::span<const Word>(coder.row(0).data(), static_cast<std::size_t>(s.parity) * kSectorWords);
        checksum_sectors(parity,
                         std::span(checksums).subspan(static_cast<std::size_t>(s.data),
                                                      static_cast<std::size_t>(s.parity)),
                         seed, pool, nullptr);

        Coder controls(s.control_parity, kControlWords, pool);
        {
            const auto groups = static_cast<std::size_t>(div_up(s.control, controls.rows()));
            std::vector<Word> copy = checksums;
            copy.resize(groups * controls.rows() * kControlWords);
            controls.add(copy, 0, groups);
            controls.finish();
        }
        for (std::uint64_t i = 0; i < s.controls(); ++i) {
            if (i == s.controls_before())
                PACKER_TRY_STATUS(write(bytes_of(parity)));
            c.index = static_cast<std::uint32_t>(i);
            const auto r = static_cast<std::size_t>(i < s.control ? i : i - s.control);
            PACKER_TRY_STATUS(write(encode_control(
                c, i < s.control ? std::span<const Word>(checksums).subspan(r * kControlWords, kControlWords)
                                 : std::span<const Word>(controls.row(r)))));
        }
    }
    return {};
}

Result<std::optional<RecoveryRecord>> find_recovery_record(const fs::InputFile& in, std::uint64_t file_size,
                                                           const RecoveryStep& step) {
    std::vector<Word> sectors(kBatchSectors * kSectorWords);
    RecoveryRecord record;
    std::uint64_t searched = 0;
    for (std::uint64_t end = file_size / kSectorSize; end != 0;) {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(end, kBatchSectors));
        const std::uint64_t first = end - n;
        const auto read = std::span(sectors).first(n * kSectorWords);
        read_what_is_there(in, first * kSectorSize, read);
        for (std::size_t i = n; i-- != 0;) {
            const auto c = decode_control(bytes_of(read.subspan(i * kSectorWords, kSectorWords)));
            if (!c)
                continue;
            RecoveryLayout& l = record.layout;
            if (l.record_offset != c->record_offset || l.parity != c->parity) {
                auto other = recovery_layout(c->record_offset, c->parity);
                if (!other)
                    continue;
                l = std::move(*other);
                searched += l.segments.size();
                if (searched > kMaxSearchSegments)
                    return make_error(ErrorCode::corrupt, "recovery record: too many parts that contradict "
                                                          "each other");
            }
            // Only at its own place: an archive stored in this one has a record too.
            if (c->segment >= l.segments.size() || c->index >= l.segments[c->segment].controls() ||
                l.segments[c->segment].control_offset(c->index) != (first + i) * kSectorSize)
                continue;
            const auto t = decode_trailer(c->trailer);
            if (!t || t->archive_size != l.archive_size)
                continue;
            record.trailer = c->trailer;
            return record;
        }
        PACKER_TRY_STATUS(step(read.size_bytes()));
        end = first;
    }
    return std::nullopt;
}

Result<SegmentState> examine_segment(const fs::InputFile& in, const RecoveryRecord& record,
                                     std::size_t segment, bool with_data, unsigned threads,
                                     const RecoveryStep& step) {
    const RecoverySegment& s = record.layout.segments[segment];
    BatchPool pool(threads);
    SegmentState state;
    std::vector<Word> controls; // the payloads, the lost ones zero
    std::vector<std::uint64_t> lost_control, lost_control_parity;
    {
        std::vector<Word> sector(kSectorWords);
        bool first = true;
        for (std::uint64_t i = 0; i < s.controls(); ++i) {
            read_what_is_there(in, s.control_offset(i), sector);
            PACKER_TRY_STATUS(step(kSectorSize));
            const auto c = decode_control(bytes_of(std::span<const Word>(sector)));
            if (!c || c->index != i || c->segment != segment ||
                c->record_offset != record.layout.record_offset || c->parity != record.layout.parity ||
                c->trailer != record.trailer || (!first && c->digest != state.digest)) {
                (i < s.control ? lost_control : lost_control_parity)
                    .push_back(i < s.control ? i : i - s.control);
                continue;
            }
            state.digest = c->digest;
            first = false;
            controls.resize(static_cast<std::size_t>(s.controls()) * kControlWords);
            std::copy_n(sector.begin() + kControlPayload / sizeof(Word), kControlWords,
                        controls.begin() + static_cast<std::ptrdiff_t>(i * kControlWords));
        }
    }
    state.lost_controls = lost_control.size() + lost_control_parity.size();
    if (state.lost_controls > s.control_parity)
        return state;
    const std::size_t table = static_cast<std::size_t>(s.control) * kControlWords;
    if (!lost_control.empty()) {
        Coder coder(s.control_parity, kControlWords, pool);
        const auto groups = static_cast<std::size_t>(div_up(s.control, coder.rows()));
        std::vector<Word> work(groups * coder.rows() * kControlWords);
        std::copy_n(controls.begin(), table, work.begin());
        coder.add(work, 0, groups);
        coder.finish();
        std::ranges::fill(work, Word{0});
        work.resize(coder.rows() * kControlWords);
        std::copy(controls.begin() + static_cast<std::ptrdiff_t>(table), controls.end(), work.begin());
        coder.prepare(work, lost_control_parity, lost_control);
        PACKER_TRY_STATUS(coder.rebuild(work, [&](std::uint64_t r, std::span<const Word> words) -> Status {
            std::ranges::copy(words, controls.begin() + static_cast<std::ptrdiff_t>(r * kControlWords));
            return {};
        }));
    }
    state.readable = true;

    const std::uint64_t seed = seed_of(record.trailer);
    std::vector<Word> sectors(kBatchSectors * kSectorWords), found(kBatchSectors);
    const auto compare = [&](std::uint64_t offset, std::uint64_t count, std::uint64_t first_checksum,
                             std::vector<std::uint64_t>& lost) -> Status {
        for (std::uint64_t at = 0; at < count; at += kBatchSectors) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(kBatchSectors, count - at));
            const auto read = std::span(sectors).first(n * kSectorWords);
            read_what_is_there(in, offset + at * kSectorSize, read);
            checksum_sectors(read, std::span(found).first(n), seed, pool, nullptr);
            for (std::size_t i = 0; i < n; ++i)
                if (found[i] != controls[static_cast<std::size_t>(first_checksum + at) + i])
                    lost.push_back(at + i);
            PACKER_TRY_STATUS(step(read.size_bytes()));
        }
        return {};
    };
    if (with_data)
        PACKER_TRY_STATUS(compare(s.first * kSectorSize, s.data, 0, state.lost_data));
    PACKER_TRY_STATUS(compare(s.parity_offset(), s.parity, s.data, state.lost_parity));
    return state;
}

Status restore_segment(const fs::InputFile& in, const RecoverySegment& s, const SegmentState& state,
                       unsigned threads, fs::OutputFile& out, const RecoveryStep& step) {
    if (!state.readable || state.lost() > s.parity)
        return make_error(ErrorCode::internal, "recovery record: more is lost than can be rebuilt");
    BatchPool pool(threads);
    const bool rebuild = !state.lost_data.empty();
    Coder coder(rebuild ? s.parity : 1, kSectorWords, pool);
    const std::size_t batch = batch_sectors(coder);
    std::vector<Word> sectors(batch * kSectorWords);
    auto lost = state.lost_data.begin();
    for (std::uint64_t at = 0; at < s.data; at += batch) {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(batch, s.data - at));
        const auto filled = std::span(sectors).first(n * kSectorWords);
        read_what_is_there(in, (s.first + at) * kSectorSize, filled);
        for (; lost != state.lost_data.end() && *lost < at + n; ++lost)
            std::ranges::fill(
                filled.subspan(static_cast<std::size_t>(*lost - at) * kSectorWords, kSectorWords), Word{0});
        PACKER_TRY_STATUS(out.write_at((s.first + at) * kSectorSize, bytes_of(filled)));
        if (rebuild) {
            const auto groups = static_cast<std::size_t>(div_up(n, coder.rows()));
            std::ranges::fill(
                std::span(sectors).first(groups * coder.rows() * kSectorWords).subspan(filled.size()),
                Word{0});
            coder.add(sectors, at / coder.rows(), groups);
        }
        PACKER_TRY_STATUS(step(filled.size_bytes()));
    }
    if (!rebuild)
        return {};
    coder.finish();
    const auto stored = std::span(sectors).first(coder.rows() * kSectorWords);
    std::ranges::fill(stored, Word{0});
    read_what_is_there(in, s.parity_offset(),
                       stored.first(static_cast<std::size_t>(s.parity) * kSectorWords));
    for (const std::uint64_t p : state.lost_parity)
        std::ranges::fill(stored.subspan(static_cast<std::size_t>(p) * kSectorWords, kSectorWords), Word{0});
    coder.prepare(stored, state.lost_parity, state.lost_data);
    return coder.rebuild(stored, [&](std::uint64_t r, std::span<const Word> words) -> Status {
        PACKER_TRY_STATUS(out.write_at((s.first + r) * kSectorSize, bytes_of(words)));
        return step(0);
    });
}

} // namespace packer::archive
