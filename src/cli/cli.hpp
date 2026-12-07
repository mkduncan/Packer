// Command-line interface. Arguments arrive as UTF-8 (WTF-8 on
// Windows, so unpaired surrogates in file names survive). Results go to
// stdout, diagnostics to stderr.
#pragma once

#include <string>
#include <vector>

namespace packer::cli {

// Stable, documented exit codes (docs/cli.md).
enum ExitCode : int {
    exit_success = 0,
    exit_warnings = 1,     // completed, with warnings
    exit_usage = 2,        // invalid command line or configuration
    exit_input = 3,        // input file, archive, or I/O error
    exit_verification = 4, // decoded data or digest mismatch
    exit_resource = 5,     // resource limit reached or cancelled
    exit_internal = 6,     // internal error
};

int run(const std::vector<std::string>& args);

// Side-effect-free parser/validator entry point for fuzzing (no stdout/stderr,
// no disk I/O, no signal handlers). Exercises command routing, per-command
// option sets, --set overrides, codec/ablation/policy specs, and read limits.
int fuzz_parse_args(const std::vector<std::string>& args);

} // namespace packer::cli
