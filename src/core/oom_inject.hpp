// Test-only out-of-memory fault injection hooks. Zero overhead in production:
// a single relaxed/acquire atomic bool load returning false when no hook is set.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string_view>

namespace packer::testing {

enum class OomPoint : std::uint8_t {
    block_encode,
    block_decode,
    estimate_encode,
    filter_probe,
    lz4_probe,
    delta_estimate,
    transform_forward,
    transform_inverse,
    transform_guard,
    dictionary_train,
    create_buffer,
    library_allocation, // one that a library makes through CappedAllocator
};

using OomInjectHook = std::function<bool(OomPoint point, std::string_view key, std::size_t input_size)>;

void set_oom_inject_hook(OomInjectHook hook); // an empty hook removes it
bool should_inject_oom(OomPoint point, std::string_view key, std::size_t input_size = 0);

} // namespace packer::testing
