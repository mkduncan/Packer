// Passwords of encrypted archives (D-0067): typed on the console without
// echo, or read from standard input for scripts; never taken from the
// command line or a configuration file. Held in guarded memory that is
// zeroed when released.
#pragma once

#include "archive/crypto.hpp"
#include "core/error.hpp"

#include <string_view>

namespace packer::cli {

using archive::kMaxPassword;

// Prompts on stderr and reads one line from the console with echo off.
// Fails with invalid_argument when standard input is not a console.
Result<archive::SecretBytes> read_console_password(std::string_view prompt);

// Reads standard input up to the first line end (CR LF or LF) or its end.
Result<archive::SecretBytes> read_stdin_password();

} // namespace packer::cli
