// Fuzz target: CLI command routing, per-command option scoping, numeric/limit
// parsing, --set profile overrides, codec specs, and policy rule evaluation.
// Runs side-effect-free (no stdout/stderr, no disk I/O, no signal handlers).
#include "cli/cli.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0)
        return 0;
    const std::size_t bounded = std::min<std::size_t>(size, 8192);
    std::vector<std::string> args;
    args.emplace_back("packer");
    std::size_t pos = 0;
    while (pos < bounded && args.size() < 32) {
        std::size_t end = pos;
        while (end < bounded && data[end] != 0)
            ++end;
        args.emplace_back(reinterpret_cast<const char*>(data + pos), end - pos);
        pos = end + 1;
    }
    (void)packer::cli::fuzz_parse_args(args);
    return 0;
}
