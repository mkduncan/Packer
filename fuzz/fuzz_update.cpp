// Fuzz target: incremental update of a damaged or crafted old archive.
// Byte 0 selects flags (check_content, keep_deleted, dry_run, encrypted
// password) and the remaining bytes are written as the old archive file.
// Invariants:
//  - never crashes, leaks, hangs, or exceeds the configured read limits;
//  - if update reports success and wrote a new archive, the new archive passes
//    full verification;
//  - if update fails or runs in dry-run mode, the old archive file is unchanged
//    byte for byte and no temporary file remains.
#include "archive/crypto.hpp"
#include "config/profile.hpp"
#include "engine/update.hpp"
#include "engine/verify.hpp"
#include "filesystem/file.hpp"

#include <cstdint>
#include <cstdlib>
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
    }
    ~FuzzDir() {
        std::error_code ec;
        stdfs::remove_all(root, ec);
    }
};

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2 || size > (256u << 10))
        return 0;
    static const FuzzDir env;
    const std::uint8_t mode = data[0];
    const ByteSpan raw(data + 1, size - 1);

    const stdfs::path arc = env.root / "old.pkra";
    {
        std::ofstream f(arc, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    }

    engine::UpdateOptions o;
    o.archive = arc;
    o.inputs = {env.input};
    o.profile = *config::find_builtin("Quick");
    o.profile.resources.max_threads = 1;
    o.threads = 1;
    o.check_content = (mode & 1u) != 0;
    o.keep_deleted = (mode & 2u) != 0;
    o.dry_run = (mode & 4u) != 0;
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
    }
    return 0;
}
