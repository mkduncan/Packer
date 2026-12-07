// Fuzz target: end-to-end extraction of arbitrary .pkra archives into a
// confined temporary directory under varied name/collision/link/existing
// policies. Any outcome other than success or a structured error — or any
// extracted file/symlink escaping the destination root — is a defect.
#include "engine/extract.hpp"
#include "filesystem/file.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

using namespace packer;
using namespace packer::engine;
namespace stdfs = std::filesystem;

namespace {

struct Scratch {
    stdfs::path root;
    stdfs::path archive_path;
    stdfs::path dest_root;
    Scratch() {
        std::random_device rd;
        const std::string tag = "packer-fuzz-extract-" + std::to_string(rd()) + "-" + std::to_string(rd());
        root = stdfs::temp_directory_path() / tag;
        std::error_code ec;
        stdfs::create_directories(root, ec);
        archive_path = root / "in.pkra";
        dest_root = root / "out";
    }
    ~Scratch() {
        std::error_code ec;
        stdfs::remove_all(root, ec);
    }
} g_scratch;

void verify_confined(const stdfs::path& dest_root) {
    std::error_code ec;
    if (!stdfs::exists(dest_root, ec))
        return;
    const stdfs::path canon_root = stdfs::weakly_canonical(dest_root, ec);
    if (ec)
        return;
    const auto opts = stdfs::directory_options::skip_permission_denied;
    for (stdfs::recursive_directory_iterator it(dest_root, opts, ec), end; !ec && it != end;
         it.increment(ec)) {
        const stdfs::path p = it->path();
        const stdfs::path parent_canon = stdfs::weakly_canonical(p.parent_path(), ec);
        if (ec)
            continue;
        const auto rel = parent_canon.lexically_relative(canon_root);
        if (rel.empty() || rel.native().starts_with(stdfs::path("..").native()))
            std::abort();
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size < 2)
        return 0;
    const std::uint8_t mode = data[0];
    {
        std::ofstream f(g_scratch.archive_path, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data + 1), static_cast<std::streamsize>(size - 1));
        if (!f)
            return 0;
    }

    std::error_code ec;
    stdfs::remove_all(g_scratch.dest_root, ec);
    stdfs::create_directories(g_scratch.dest_root, ec);

    ExtractOptions o;
    o.archive = g_scratch.archive_path;
    o.destination = g_scratch.dest_root;
    o.names = (mode & 0x01) ? NamePolicy::map : NamePolicy::reject;
    o.collisions = (mode & 0x02) ? CollisionPolicy::rename : CollisionPolicy::reject;
    o.links = (mode & 0x04) ? LinkPolicy::restore : LinkPolicy::skip;
    o.continue_on_error = (mode & 0x08) != 0;
    o.dry_run = (mode & 0x10) != 0;
    switch ((mode >> 5) & 0x03) {
    case 0:
        o.existing = ExistingPolicy::fail;
        break;
    case 1:
        o.existing = ExistingPolicy::skip;
        break;
    case 2:
        o.existing = ExistingPolicy::overwrite;
        break;
    default:
        o.existing = ExistingPolicy::resume;
        break;
    }
    o.metadata.security = false;
    o.metadata.special_bits = false;
    o.check_free_space = false;
    o.max_output_bytes = 2ull << 20;
    o.threads = 1;
    o.decode_ahead_bytes = 4ull << 20;
    o.limits.max_index_raw = 4ull << 20;
    o.limits.max_block_memory = 16ull << 20;
    o.limits.max_whole_stream = 8ull << 20;
    o.limits.block_cache_bytes = 4ull << 20;
    o.limits.max_kdf_memory = 1ull << 16;
    o.password = [] { return archive::SecretBytes::copy("fuzz"); };

    Progress pr;
    (void)extract_archive(o, pr);
    verify_confined(g_scratch.dest_root);
    stdfs::remove_all(g_scratch.dest_root, ec);
    return 0;
}
