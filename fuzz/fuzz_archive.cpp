// Fuzz target: opening an arbitrary file as an archive and reconstructing
// every stream under tight resource limits. Any outcome other than success or
// a structured error (crash, hang, unbounded allocation) is a defect.
// Encrypted archives are opened with the password of the encrypted seeds.
#include "archive/reader.hpp"
#include "filesystem/file.hpp"

#include <filesystem>
#include <fstream>
#include <random>
#include <string>

using namespace packer;
using namespace packer::archive;

namespace {
// Per-process scratch file, removed at exit.
struct Scratch {
    std::filesystem::path path;
    Scratch() {
        std::random_device rd;
        path = std::filesystem::temp_directory_path() /
               ("packer-fuzz-archive-" + std::to_string(rd()) + std::to_string(rd()) + ".pkra");
    }
    ~Scratch() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
} g_scratch;
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const auto& path = g_scratch.path;
    {
        // Scratch file: plain truncating write (no sync) keeps executions fast.
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
        if (!f)
            return 0;
    }
    ReadLimits lim;
    lim.max_index_raw = 1u << 22;
    lim.max_block_memory = 1u << 24;
    lim.max_whole_stream = 1u << 24;
    lim.block_cache_bytes = 1u << 22;
    lim.max_kdf_memory = 1u << 16; // Argon2id within milliseconds
    auto r = ArchiveReader::open(path, lim, [] { return SecretBytes::copy("fuzz"); });
    if (r) {
        std::uint64_t budget = 1u << 26; // total bytes reconstructed per input
        for (std::uint64_t s = 0; s < r->index().streams.size() && budget > 0; ++s) {
            (void)r->read_stream(s, [&](ByteSpan b) -> Status {
                if (b.size() > budget)
                    return make_error(ErrorCode::limit_exceeded, "fuzz budget");
                budget -= b.size();
                return {};
            });
        }
        for (std::uint64_t b = 0; b < r->index().blocks.size(); ++b)
            (void)r->check_block(b);
    }
    return 0;
}
