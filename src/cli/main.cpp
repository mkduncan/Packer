#include "cli/cli.hpp"
#include "core/unicode.hpp"

#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>

// wmain receives the exact UTF-16 command line; converting to WTF-8 keeps
// names with unpaired surrogates intact.
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) args.push_back(packer::unicode::wide_to_wtf8(argv[i]));
    return packer::cli::run(args);
}
#else
int main(int argc, char** argv) {
    std::vector<std::string> args(argv, argv + argc);
    return packer::cli::run(args);
}
#endif
