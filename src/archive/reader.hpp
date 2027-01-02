// Archive reader and reconstruction model. Every size,
// offset, reference, and dependency in the index is validated before use.
// Streams are reconstructed by decoding the blocks that hold their chunks
// (stored streams) or by inverting a stream transform over earlier streams
// (derived streams); derived outputs are checked against their recorded
// BLAKE3 digest before any byte is released.
#pragma once

#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "archive/graph.hpp"
#include "core/error.hpp"
#include "filesystem/file.hpp"

#include <compare>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <set>
#include <span>
#include <stop_token>
#include <unordered_map>
#include <unordered_set>

namespace packer::archive {

struct ReadLimits {
    std::uint64_t max_index_raw = 1ull << 30;            // decoded index size
    std::uint64_t max_block_memory = 4ull << 30;         // per-block decode memory
    std::uint64_t max_whole_stream = 2ull << 30;         // bytes held at once to reconstruct a derived stream
    std::uint64_t max_reconstruction_bytes = 8ull << 30; // bytes inverse transforms produce for one stream
    std::uint64_t block_cache_bytes = 256ull << 20;      // decoded-block cache
    std::uint64_t max_chunk_references = 1ull << 28;     // chunk references the index implies (D-0064)
    std::uint64_t max_kdf_memory = 1ull << 30;           // Argon2id memory an encrypted archive may ask for
};

// Supplies the password of an encrypted archive; called once, when such an
// archive is opened.
using PasswordSource = std::function<Result<SecretBytes>()>;

using ByteSink = std::function<Status(ByteSpan)>;

class BlockPrefetcher;   // decodes planned blocks ahead of use (reader.cpp)
class DerivedPrefetcher; // reconstructs planned derived streams ahead of use (reader.cpp)

// Earliest (block, offset) in `x` that each stream reads (through derived
// inputs when needed); {0, 0} for empty streams (D-0084). Streams rebuilt from
// many times their size come after all others, so that nothing decoded ahead
// for another file is in memory beside them (D-0094).
[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> stream_positions(const Index& x);

class ArchiveReader {
public:
    // An encrypted archive needs `password`; a wrong password fails with
    // ErrorCode::authentication_failed.
    static Result<ArchiveReader> open(const std::filesystem::path& path, const ReadLimits& limits = {},
                                      const PasswordSource& password = {});

    // Constructs a reader from a pre-validated index (used by `packer salvage`
    // when opening an archive whose header, trailer, or file length is damaged).
    static Result<ArchiveReader> open_salvaged(fs::InputFile file, Header header, Trailer trailer,
                                               Index index, std::shared_ptr<const ArchiveKeys> keys,
                                               const ReadLimits& limits = {}, std::string index_warning = {});

    ArchiveReader(ArchiveReader&&) noexcept;
    ArchiveReader& operator=(ArchiveReader&&) noexcept;
    ~ArchiveReader();

    [[nodiscard]] const Header& header() const noexcept { return header_; }
    [[nodiscard]] const Trailer& trailer() const noexcept { return trailer_; }
    [[nodiscard]] const Index& index() const noexcept { return *index_; }
    [[nodiscard]] const StreamGraph& graph() const noexcept { return graph_; }
    [[nodiscard]] std::uint64_t archive_size() const noexcept { return trailer_.archive_size; }
    [[nodiscard]] bool encrypted() const noexcept { return keys_ != nullptr; }
    // Encryption parameters of an encrypted archive (for carrying over KDF cost).
    [[nodiscard]] const std::optional<EncryptionRecord>& encryption_record() const noexcept {
        return encryption_record_;
    }
    // Key record and authentication tags of an encrypted archive; 0 otherwise.
    [[nodiscard]] std::uint64_t encryption_overhead() const noexcept { return encryption_overhead_; }
    // Set when the primary index was unusable and the secondary copy was used.
    [[nodiscard]] const std::string& index_warning() const noexcept { return index_warning_; }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return file_.path(); }
    [[nodiscard]] Result<fs::FileStamp> file_stamp() const { return file_.stamp(); }

    // Reads one block, checks its header and payload checksum, and decodes it.
    Result<std::shared_ptr<const Bytes>> block(std::uint64_t id, std::stop_token stop = {});
    // Reads one block's payload, checks its header and payload checksum, and
    // opens it if the archive is encrypted, without decoding its stages.
    Result<Bytes> read_block_payload(std::uint64_t id) const;
    // The first bytes of a block's payload as they are in the file, unchecked:
    // for what the program shows, not for decoding. None when it is encrypted.
    Result<Bytes> peek_block_payload(std::uint64_t id, std::uint64_t bytes) const;
    // Checks a block's header against the index.
    Status check_block(std::uint64_t id);
    // Checks the header and the payload checksum without decoding.
    Status check_block_payload(std::uint64_t id);
    // For verification: fails when the secondary index record is not a
    // byte-identical copy of the primary one (docs/format/format-v1.md), so lost
    // redundancy is reported. Ok without a copy, or when the copy is in use.
    Status check_index_copy() const;

    // Delivers the reconstructed bytes of a stream to `sink` in order.
    Status read_stream(std::uint64_t id, const ByteSink& sink, const std::stop_token& stop = {});
    // Reconstructs a whole stream in memory. Refused before any work when the
    // graph's accounting exceeds max_whole_stream (peak memory) or
    // max_reconstruction_bytes (inverse output).
    Result<Bytes> stream_bytes(std::uint64_t id, const std::stop_token& stop = {});
    // That accounting check alone.
    [[nodiscard]] Status check_reconstruction(std::uint64_t id) const;

    // Methods required by the archive that this build cannot decode.
    [[nodiscard]] std::vector<MethodRef> missing_methods() const;

    // The blocks that reading these streams in order decodes, each at its
    // first use. A block that reads streams as dependencies follows the
    // blocks those streams come from and is itself left out: it is decoded
    // on demand.
    [[nodiscard]] std::vector<std::uint64_t> read_order(std::span<const std::uint64_t> streams) const {
        return blocks_read(streams, false);
    }
    // The same with the blocks that read streams as dependencies.
    [[nodiscard]] std::vector<std::uint64_t> blocks_read(std::span<const std::uint64_t> streams,
                                                         bool dependent = true) const;
    // Decodes `blocks` (as read_order lists them) ahead of use on `threads`
    // worker threads while the decode memory of the blocks decoded ahead
    // and not yet used stays within `budget` bytes (one block at a time when
    // a block alone needs more). block() then takes a block decoded ahead
    // instead of decoding it; a block not decoded ahead, or passed over by a
    // later one, is decoded on the caller's thread. Checks, results, and
    // errors are the same either way (D-0046).
    void decode_ahead(const std::vector<std::uint64_t>& blocks, unsigned threads, std::uint64_t budget,
                      const std::stop_token& stop = {});
    // Rebuilds derived streams (e.g. deflate-rebuild / png-unfilter) ahead of use
    // on `threads` workers, in a window that moves along `streams` (as given to
    // plan_streams) with set_stream_step and holds `budget` bytes of them. The
    // blocks under them take up to four times as much, and rebuilding them three
    // times (D-0114).
    void prefetch_derived(std::span<const std::uint64_t> streams, unsigned threads, std::uint64_t budget,
                          const std::stop_token& stop = {});
    // That budget for an archive whose blocks are decoded ahead within `decode_ahead` bytes.
    [[nodiscard]] static std::uint64_t rebuild_ahead(std::uint64_t decode_ahead) {
        return std::min<std::uint64_t>(decode_ahead / 16, 32ull << 20);
    }
    // Called as a block begins to be decoded and when it is, from any thread. Before anything is read.
    using DecodeWatch = std::function<void(std::uint64_t block, bool done)>;
    void watch_decoding(DecodeWatch watch) { watch_ = std::move(watch); }
    // Records the planned sequence of stream reads, so the cache drops blocks
    // that no remaining stream needs (D-0084). A derived stream rebuilt from
    // far more bytes than its own is read a block at a time: its blocks are
    // not decoded ahead and leave the cache after their last use (D-0094).
    void plan_streams(std::span<const std::uint64_t> streams);
    // With a plan: whether a planned stream is rebuilt from pictures or a block at a time.
    [[nodiscard]] bool plans_large_buffers() const noexcept { return large_buffers_; }
    void set_stream_step(std::size_t step);

    // Blocks decoded since open() (cache misses served by decode_ahead or load_block).
    [[nodiscard]] std::uint64_t blocks_decoded() const noexcept { return blocks_decoded_; }
    // Streams that prefetch_derived() has served.
    [[nodiscard]] std::uint64_t streams_ahead() const noexcept { return streams_ahead_; }
    // Raw bytes of the decoded blocks held now.
    [[nodiscard]] std::uint64_t cached_bytes() const noexcept { return cache_used_; }
    // How often a held block was looked at to find those to drop or to evict.
    [[nodiscard]] std::uint64_t expiry_checks() const noexcept { return expiry_checks_; }
    // Inputs of derived streams that other threads rebuilt for the caller's.
    [[nodiscard]] std::uint64_t inputs_shared() const noexcept { return inputs_shared_; }
    // How often read_stream looked at a chunk of a stored stream.
    [[nodiscard]] std::uint64_t chunk_lookups() const noexcept { return chunk_lookups_; }

private:
    ArchiveReader() = default;
    Result<std::shared_ptr<const Bytes>> load_block(std::uint64_t id, std::stop_token stop);
    void cache_put(std::uint64_t id, std::shared_ptr<const Bytes> data);
    void cache_drop(std::uint64_t id);
    [[nodiscard]] std::uint64_t cache_victim();
    Result<std::shared_ptr<const Bytes>> take_derived(std::uint64_t id);
    void move_window();
    Result<Bytes> rebuild(std::uint64_t id, const std::stop_token& stop);
    bool count_readers(std::uint64_t stream, std::unordered_set<std::uint64_t>& seen);
    void done_reading(std::uint64_t block);
    class InputParts;

    fs::InputFile file_;
    Header header_;
    Trailer trailer_;
    std::shared_ptr<const Index> index_;
    StreamGraph graph_;
    ReadLimits limits_;
    std::string index_warning_;
    std::uint64_t seed_ = 0;
    std::shared_ptr<const ArchiveKeys> keys_; // encrypted archives
    DecodeWatch watch_;
    std::optional<EncryptionRecord> encryption_record_;
    std::uint64_t encryption_overhead_ = 0;

    struct HeldBlock {
        std::shared_ptr<const Bytes> data;
        std::list<std::uint64_t>::iterator recent; // in lru_
        std::uint64_t used = 0;                    // when it was last used, by use_clock_
    };
    std::list<std::uint64_t> lru_; // most recent first
    std::unordered_map<std::uint64_t, HeldBlock> cache_;
    std::uint64_t use_clock_ = 0;
    std::uint64_t cache_used_ = 0;
    std::uint64_t blocks_decoded_ = 0;
    std::uint64_t streams_ahead_ = 0;
    std::uint64_t expiry_checks_ = 0;
    std::uint64_t chunk_lookups_ = 0;
    std::uint64_t inputs_shared_ = 0;
    // Per block: 1 + last planned stream step reading it (0 = never); empty without a plan.
    std::vector<std::size_t> last_step_;
    std::size_t cur_step_ = 0;
    // With a plan, every held block: by its last step, and within a step the longest unused first.
    struct Expiry {
        std::size_t last_step = 0;
        std::uint64_t used = 0;
        std::uint64_t block = 0;
        friend auto operator<=>(const Expiry&, const Expiry&) = default;
    };
    std::set<Expiry> expiry_;
    std::vector<bool> bulky_; // with a plan, per stream: rebuilt from many times its size
    std::unordered_set<std::uint64_t> bulk_streams_; // planned derived streams read a block at a time
    bool large_buffers_ = false;
    std::vector<bool> on_demand_; // per block: read by one of those, not decoded ahead
    // While one of them is read: how many of its stored inputs still read a block.
    std::unordered_map<std::uint64_t, std::uint32_t> readers_;
    unsigned rebuild_threads_ = 1;     // for a stream that the caller's thread rebuilds
    std::uint64_t rebuild_budget_ = 0; // bytes that the inputs it rebuilds side by side may take
    std::unique_ptr<BlockPrefetcher> ahead_;
    std::unique_ptr<DerivedPrefetcher> derived_ahead_;
};

} // namespace packer::archive
