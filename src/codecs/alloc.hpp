// Allocation accounting for codec libraries that accept custom allocators.
// Decoders get a cap equal to the decode memory recorded for the block, so a
// malformed payload cannot make a library allocate more than the archive
// declared (and the reader checked against its limit) before decoding.
// out_of_memory() tells an allocation the system refused from one over the cap.
#pragma once

#include "core/oom_inject.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace packer::codecs {

class CappedAllocator {
public:
    explicit CappedAllocator(std::uint64_t cap) noexcept : cap_(cap) {}

    void* allocate(std::size_t n) noexcept {
        if (n > cap_ || used_ > cap_ - n) {
            exceeded_ = true;
            return nullptr;
        }
        auto* p = ::packer::testing::should_inject_oom(::packer::testing::OomPoint::library_allocation, {}, n)
                      ? nullptr
                      : static_cast<unsigned char*>(std::malloc(n + kHeader));
        if (!p) {
            out_of_memory_ = true;
            return nullptr;
        }
        std::memcpy(p, &n, sizeof n);
        used_ += n;
        return p + kHeader;
    }
    void* allocate_zeroed(std::size_t count, std::size_t size) noexcept {
        if (size != 0 && count > SIZE_MAX / size)
            return nullptr;
        void* p = allocate(count * size);
        if (p)
            std::memset(p, 0, count * size);
        return p;
    }
    void release(void* q) noexcept {
        if (!q)
            return;
        auto* p = static_cast<unsigned char*>(q) - kHeader;
        std::size_t n = 0;
        std::memcpy(&n, p, sizeof n);
        used_ -= n;
        std::free(p);
    }
    [[nodiscard]] bool exceeded() const noexcept { return exceeded_; }
    [[nodiscard]] bool out_of_memory() const noexcept { return out_of_memory_; }

    // C callback shapes used by the libraries.
    static void* alloc_cb(void* self, std::size_t n) noexcept {
        return static_cast<CappedAllocator*>(self)->allocate(n);
    }
    static void* calloc_cb(void* self, std::size_t c, std::size_t n) noexcept {
        return static_cast<CappedAllocator*>(self)->allocate_zeroed(c, n);
    }
    static void free_cb(void* self, void* p) noexcept { static_cast<CappedAllocator*>(self)->release(p); }

private:
    static constexpr std::size_t kHeader = 16; // keeps 16-byte alignment
    std::uint64_t cap_;
    std::uint64_t used_ = 0;
    bool exceeded_ = false;
    bool out_of_memory_ = false;
};

} // namespace packer::codecs
