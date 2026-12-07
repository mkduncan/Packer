// Shared helpers for unit tests: scoped temporary directory and
// architecture-independent synthetic inputs.
#pragma once

#include "core/bytes.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <string_view>

namespace packer::testsupport {

class TempDir {
public:
    explicit TempDir(std::string_view prefix = "packer-test-") {
        static std::atomic<std::uint64_t> seq{0};
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                (std::string(prefix) + std::to_string(rd()) + "-" +
                 std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    std::filesystem::path operator/(const std::filesystem::path& p) const { return path_ / p; }
    std::filesystem::path operator/(const char* s) const { return path_ / s; }
    std::filesystem::path operator/(std::string_view s) const { return path_ / s; }

private:
    std::filesystem::path path_;
};

// Builds a deterministic PE32+ x86-64 executable whose code section contains
// realistic x86-64 function prologues/epilogues with frequent relative E8
// calls and E9 jumps targeting a fixed set of in-image helper addresses.
// Architecture-independent so x86 BCJ / BCJ2 tests work on ARM64 hosts too.
inline Bytes synthetic_x86_pe(std::size_t size = 1u << 20, std::uint32_t seed = 0x583634u) {
    if (size < 4096)
        size = 4096;
    Bytes b(size, 0);
    auto put16 = [&](std::size_t off, std::uint16_t v) {
        b[off] = static_cast<std::uint8_t>(v);
        b[off + 1] = static_cast<std::uint8_t>(v >> 8);
    };
    auto put32 = [&](std::size_t off, std::uint32_t v) {
        for (int k = 0; k < 4; ++k)
            b[off + k] = static_cast<std::uint8_t>(v >> (8 * k));
    };
    // DOS header ("MZ") with e_lfanew = 0x80.
    b[0] = 'M';
    b[1] = 'Z';
    put32(0x3C, 0x80);
    // PE\0\0 + COFF header (Machine = 0x8664 AMD64).
    std::memcpy(b.data() + 0x80, "PE\0\0", 4);
    put16(0x84, 0x8664); // AMD64
    put16(0x86, 1);      // NumberOfSections
    put16(0x94, 0xF0);   // SizeOfOptionalHeader (PE32+)
    put16(0x96, 0x0022); // EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    put16(0x98, 0x020B); // PE32+ magic
    // Section header ".text" at 0x188.
    std::memcpy(b.data() + 0x188, ".text\0\0\0", 8);
    put32(0x190, static_cast<std::uint32_t>(size - 0x200));
    put32(0x194, 0x1000);
    put32(0x198, static_cast<std::uint32_t>(size - 0x200));
    put32(0x19C, 0x200);
    put32(0x1AC, 0x60000020); // CODE | EXECUTE | READ

    // 16 fixed callee targets spaced across the code region.
    std::uint32_t targets[16]{};
    for (int i = 0; i < 16; ++i)
        targets[i] =
            static_cast<std::uint32_t>(0x400u + static_cast<std::size_t>(i) * ((size - 0x800u) / 16u));

    std::mt19937 g(seed);
    std::size_t pos = 0x200;
    while (pos + 16 <= size) {
        // Common x86-64 prologue/operand bytes + E8 call / E9 jmp with rel32 to one of 16 targets.
        const std::uint32_t r = static_cast<std::uint32_t>(g());
        b[pos + 0] = 0x48;
        b[pos + 1] = (r & 1u) ? 0x89u : 0x8Bu;
        b[pos + 2] = static_cast<std::uint8_t>(0xC0u | ((r >> 1) & 0x3Fu));
        b[pos + 3] = (r & 4u) ? 0xE8u : 0xE9u; // CALL / JMP rel32
        const std::uint32_t target = targets[(r >> 8) & 15u];
        const std::uint32_t next_ip = static_cast<std::uint32_t>(pos + 8);
        put32(pos + 4, target - next_ip);
        b[pos + 8] = 0x48;
        b[pos + 9] = 0x83;
        b[pos + 10] = 0xC4;
        b[pos + 11] = static_cast<std::uint8_t>((r >> 16) & 0x38u);
        b[pos + 12] = 0x85;
        b[pos + 13] = 0xC0;
        b[pos + 14] = (r & 8u) ? 0x90u : 0xC3u;
        b[pos + 15] = 0x90;
        pos += 16;
    }
    return b;
}

} // namespace packer::testsupport
