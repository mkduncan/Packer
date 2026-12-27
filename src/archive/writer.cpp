#include "archive/writer.hpp"

#include "archive/codec.hpp"
#include "core/build_info.hpp"

#include <algorithm>
#include <sodium.h>

namespace packer::archive {

void finalize_index_metadata(Index& x) {
    std::vector<MethodRef> methods;
    std::uint64_t mand = 0;
    for (const auto& b : x.blocks) {
        for (const auto& st : b.stages)
            methods.push_back(st.method);
        if (!b.dependencies.empty())
            mand |= mandatory::block_dependencies;
    }
    std::vector<std::uint32_t> refs(x.chunks.size(), 0);
    for (const auto& s : x.streams) {
        if (s.kind == StreamKind::derived) {
            methods.push_back(s.method);
            mand |= mandatory::derived_streams;
            continue;
        }
        for (const auto& r : s.chunks)
            for (std::uint64_t c = r.first; c < r.first + r.count && c < refs.size(); ++c)
                if (++refs[static_cast<std::size_t>(c)] > 1)
                    mand |= mandatory::shared_chunks;
    }
    mand |= mandatory::compact_index;
    std::sort(methods.begin(), methods.end());
    methods.erase(std::unique(methods.begin(), methods.end()), methods.end());
    x.required_methods = std::move(methods);
    x.mandatory_features = mand;
}

Result<ArchiveWriter> ArchiveWriter::create(const std::filesystem::path& path, WriterOptions options) {
    ArchiveWriter w;
    PACKER_TRY_ASSIGN(w.out_, fs::OutputFile::create_temp_for(path));
    if (options.uuid) {
        w.header_.uuid = *options.uuid;
    } else {
        if (options.deterministic)
            return make_error(ErrorCode::invalid_argument,
                              "deterministic archives require a derived identifier");
        if (sodium_init() < 0)
            return make_error(ErrorCode::internal, "crypto library initialization failed");
        randombytes_buf(w.header_.uuid.data(), w.header_.uuid.size());
    }
    Bytes key_record;
    if (options.encryption) {
        if (options.deterministic)
            return make_error(ErrorCode::invalid_argument,
                              "an encrypted archive cannot be deterministic: its key and salt are random");
        EncryptionRecord rec;
        PACKER_TRY_ASSIGN(ArchiveKeys k,
                          ArchiveKeys::create(options.encryption->password, options.encryption->opslimit,
                                              options.encryption->memlimit, w.header_.uuid, rec));
        w.keys_.emplace(std::move(k));
        options.encryption->password = {};
        w.header_.mandatory_features = mandatory::encryption;
        key_record = encode_encryption_record(rec, uuid_seed(w.header_.uuid));
    }
    if (options.writer_name.empty())
        options.writer_name = std::string(build_info::product_name) + " " + build_info::version;
    w.options_ = std::move(options);
    w.index_.writer = w.options_.writer_name;
    // Header is rewritten in finish() once the feature bits are known.
    PACKER_TRY_STATUS(w.out_.write(encode_header(w.header_)));
    PACKER_TRY_STATUS(w.out_.write(key_record));
    return w;
}

std::uint64_t ArchiveWriter::seed() const noexcept {
    return uuid_seed(header_.uuid);
}

Result<std::uint64_t> ArchiveWriter::add_block(const EncodedBlock& block,
                                               std::vector<std::uint64_t> dependencies) {
    if (dependencies.size() > limits::max_dependencies)
        return make_error(ErrorCode::invalid_argument, "too many block dependencies");
    const std::uint64_t id = index_.blocks.size();
    const Bytes sealed = keys_ ? keys_->seal_block(id, block.payload) : Bytes{};
    const ByteSpan payload = keys_ ? ByteSpan(sealed) : ByteSpan(block.payload);
    BlockDesc d;
    d.offset = out_.position();
    d.stored_size = payload.size();
    d.raw_size = block.raw_size;
    d.decode_memory = block.decode_memory;
    d.payload_checksum = xxh3_64(payload, seed());
    d.stages = block.stages;
    d.dependencies = std::move(dependencies);
    BlockHeader bh;
    bh.block_id = id;
    bh.stored_size = d.stored_size;
    bh.raw_size = keys_ ? 0 : d.raw_size; // an encrypted archive keeps decoded sizes in its sealed index
    bh.payload_checksum = d.payload_checksum;
    PACKER_TRY_STATUS(out_.write(encode_block_header(bh, seed())));
    PACKER_TRY_STATUS(out_.write(payload));
    index_.blocks.push_back(std::move(d));
    if (options_.flush_interval_bytes && out_.position() >= flushed_pos_ &&
        out_.position() - flushed_pos_ >= options_.flush_interval_bytes) {
        // finish() reads all of it once more for a recovery record.
        PACKER_TRY_STATUS(options_.recovery_percent != 0 ? out_.flush_before(flushed_pos_, out_.position())
                                                         : out_.flush_written(flushed_pos_, out_.position()));
        flushed_pos_ = out_.position();
        ++flush_count_;
    }
    return bh.block_id;
}

Result<std::uint64_t> ArchiveWriter::finish(
    const std::function<Status(std::uint64_t, const std::filesystem::path&)>& before_commit) {
    finalize_index_metadata(index_);
    if (keys_)
        index_.mandatory_features |= mandatory::encryption;
    index_.optional_features = (options_.redundant_index ? optional_feature::redundant_index : 0) |
                               (options_.deterministic ? optional_feature::deterministic : 0) |
                               (options_.recovery_percent ? optional_feature::recovery_record : 0);
    const std::uint64_t data_end = out_.position();
    PACKER_TRY_STATUS(validate_index(index_, data_begin(index_.mandatory_features), data_end));
    PACKER_TRY_ASSIGN(const Bytes record, encode_index_record(index_, seed(), keys_ ? &*keys_ : nullptr));
    Trailer t;
    t.primary_index_offset = data_end;
    t.index_record_size = record.size();
    PACKER_TRY_STATUS(out_.write(record));
    if (options_.redundant_index) {
        t.secondary_index_offset = out_.position();
        PACKER_TRY_STATUS(out_.write(record));
    }
    std::optional<RecoveryLayout> recovery;
    if (options_.recovery_percent) {
        const std::uint64_t index_end = out_.position();
        PACKER_TRY_STATUS(out_.write(Bytes((kSectorSize - index_end % kSectorSize) % kSectorSize)));
        PACKER_TRY_ASSIGN(
            recovery,
            recovery_layout(out_.position(), recovery_parity(out_.position(), options_.recovery_percent)));
        recovery_bytes_ = recovery->archive_size - kTrailerSize - index_end;
        header_.format_minor = 2;
    }
    t.archive_size = recovery ? recovery->archive_size : out_.position() + kTrailerSize;
    t.uuid = header_.uuid;
    if (keys_)
        encryption_overhead_ = archive::encryption_overhead(index_, t, kSegmentLog);
    header_.mandatory_features = index_.mandatory_features;
    header_.optional_features = index_.optional_features;
    header_.min_reader_minor =
        (index_.mandatory_features & (mandatory::compact_index | mandatory::encryption)) ? 1 : 0;
    PACKER_TRY_STATUS(out_.write_at(0, encode_header(header_)));
    const Bytes trailer = encode_trailer(t);
    if (recovery) {
        TrailerBytes copy{};
        std::copy(trailer.begin(), trailer.end(), copy.begin());
        PACKER_TRY_ASSIGN(const fs::InputFile written, fs::InputFile::open(out_.temp_path()));
        PACKER_TRY_STATUS(write_recovery_record(
            written, *recovery, copy, options_.recovery_threads, [&](ByteSpan b) { return out_.write(b); },
            options_.recovery_step));
    }
    PACKER_TRY_STATUS(out_.write(trailer));
    // Keep the temporary file handle/lock open through before_commit verification and
    // commit() so no other process can modify or sweep the temp file before rename (D-03).
    PACKER_TRY_STATUS(out_.sync());
    if (before_commit)
        PACKER_TRY_STATUS(before_commit(t.archive_size, out_.temp_path()));
    PACKER_TRY_STATUS(out_.commit(options_.overwrite));
    return t.archive_size;
}

} // namespace packer::archive
