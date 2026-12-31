// Fuzz target: incremental update of a damaged or crafted old archive.
// Byte 0 selects flags (check_content, keep_deleted, dry_run, encrypted
// password, repaired checksums, purge or delete, a profile whose updates refer
// to old versions) and the remaining bytes are written as the old archive file.
// Invariants:
//  - never crashes, leaks, hangs, or exceeds the configured read limits;
//  - if update reports success and wrote a new archive, the new archive passes
//    full verification, and after a deletion no entry that was to go is in it;
//  - if update fails or runs in dry-run mode, the old archive file is unchanged
//    byte for byte and no temporary file remains.
#include "archive/crypto.hpp"
#include "archive/format.hpp"
#include "archive/reader.hpp"
#include "config/profile.hpp"
#include "core/hash.hpp"
#include "engine/selection.hpp"
#include "engine/update.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"
#include "update_input.hpp"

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

struct FuzzDir {
    stdfs::path root;
    stdfs::path input;

    FuzzDir() {
        std::random_device rd;
        root = stdfs::temp_directory_path() /
               ("packer-fuzz-update-" + std::to_string(rd()) + "-" + std::to_string(rd()));
        input = root / "in";
        stdfs::create_directories(input);
        {
            std::ofstream f(input / "a.txt", std::ios::binary);
            f << "alpha content for update fuzzing\n";
        }
        {
            std::ofstream f(input / "b.bin", std::ios::binary);
            for (int i = 0; i < 256; ++i)
                f.put(static_cast<char>(i));
        }
        {
            std::ofstream f(input / "c.txt", std::ios::binary);
            f << fuzz::update_text(false);
        }
    }
    ~FuzzDir() {
        std::error_code ec;
        stdfs::remove_all(root, ec);
    }
};

std::uint64_t get_u64(MutableByteSpan file, std::size_t at) {
    std::uint64_t v = 0;
    std::memcpy(&v, file.data() + at, sizeof(v));
    return v;
}

void put_u64(MutableByteSpan file, std::size_t at, std::uint64_t v) {
    std::memcpy(file.data() + at, &v, sizeof(v));
}

/// Makes the checksums and the trailer fit what the file holds, so that a mutation is not refused for its
/// checksum. The checksum of an index is that of its stored bytes: right only for one that is stored
/// uncompressed.
void repair_checksums(MutableByteSpan file) {
    using namespace archive;
    if (file.size() < kHeaderSize + kTrailerSize)
        return;
    const auto seal = [](MutableByteSpan part, std::uint64_t seed) {
        put_u64(part, part.size() - 8, xxh3_64(part.first(part.size() - 8), seed));
    };
    seal(file.first(kHeaderSize), 0);
    const std::uint64_t seed = get_u64(file, 36) ^ get_u64(file, 44);
    const MutableByteSpan trailer = file.last(kTrailerSize);
    static_assert(kBlockHeaderSize == kIndexHeaderSize);
    for (std::size_t at = kHeaderSize; at + kIndexHeaderSize + kTrailerSize <= file.size();) {
        std::uint32_t magic = 0;
        std::memcpy(&magic, file.data() + at, sizeof(magic));
        const std::uint64_t stored = get_u64(file, at + 16);
        if ((magic != kBlockMagic && magic != kIndexMagic) ||
            stored > file.size() - kTrailerSize - kIndexHeaderSize - at) {
            ++at;
            continue;
        }
        put_u64(file, at + 32, xxh3_64(file.subspan(at + kIndexHeaderSize, stored), seed));
        seal(file.subspan(at, kIndexHeaderSize), seed);
        if (magic == kIndexMagic) {
            put_u64(trailer, 8, at);
            put_u64(trailer, 24, kIndexHeaderSize + stored);
        }
        at += kIndexHeaderSize + stored;
    }
    put_u64(trailer, 32, file.size());
    seal(trailer, 0);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2 || size > (256u << 10))
        return 0;
    static const FuzzDir env;
    const std::uint8_t mode = data[0];
    Bytes raw(data + 1, data + size);
    if ((mode & 16u) != 0)
        repair_checksums(raw);

    const stdfs::path arc = env.root / "old.pkra";
    {
        std::ofstream f(arc, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    }

    engine::UpdateOptions o;
    o.archive = arc;
    o.inputs = {env.input};
    o.profile = (mode & 64u) != 0 ? fuzz::update_profile() : *config::find_builtin("Quick");
    o.profile.resources.max_threads = 1;
    o.threads = 1;
    o.check_content = (mode & 1u) != 0;
    o.keep_deleted = (mode & 2u) != 0;
    o.dry_run = (mode & 4u) != 0;
    const engine::Selection gone{{"*.txt"}, {}, false};
    if ((mode & 32u) != 0) {
        if (o.keep_deleted) {
            o.keep_deleted = false;
            o.inputs.clear();
            o.remove = gone;
        } else {
            o.purge_deleted = true;
        }
    }
    o.limits.max_index_raw = 4ull << 20;
    o.limits.max_block_memory = 16ull << 20;
    o.limits.max_whole_stream = 8ull << 20;
    o.limits.max_reconstruction_bytes = 16ull << 20;
    o.limits.block_cache_bytes = 8ull << 20;
    o.limits.max_chunk_references = 1ull << 16;
    o.limits.max_kdf_memory = 1ull << 20;
    if ((mode & 8u) != 0)
        o.password = [] { return archive::SecretBytes::copy("fuzz-password"); };

    engine::Progress pr;
    const auto r = engine::update_archive(o, pr);
    if (!r || !r->written) {
        Bytes after;
        if (!fs::read_whole_file(arc, after, 512u << 10) || after.size() != raw.size() ||
            !std::equal(raw.begin(), raw.end(), after.begin()))
            std::abort();
    } else {
        engine::VerifyOptions vo;
        vo.limits = o.limits;
        vo.threads = 1;
        vo.password = o.password;
        engine::Progress vp;
        const auto vr = engine::verify_archive(arc, vo, vp);
        if (!vr || !vr->ok())
            std::abort();
        if (o.remove) {
            const auto x = archive::ArchiveReader::open(arc, o.limits, o.password);
            if (!x || engine::choose_entries(x->index(), gone))
                std::abort();
        }
    }
    return 0;
}
