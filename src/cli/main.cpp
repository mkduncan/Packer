#include "cli/cli.hpp"
#include "core/unicode.hpp"

#include <cstdio>
#include <new>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <windows.h>

// wmain receives the exact UTF-16 command line; converting to WTF-8 keeps
// names with unpaired surrogates intact.
int wmain(int argc, wchar_t** argv) {
    try {
        SetConsoleOutputCP(CP_UTF8);
        std::vector<std::string> args;
        args.reserve(static_cast<std::size_t>(argc));
        for (int i = 0; i < argc; ++i)
            args.push_back(packer::unicode::wide_to_wtf8(argv[i]));
        return packer::cli::run(args);
    } catch (const std::bad_alloc&) {
        (void)std::fwrite("error: out of memory\n", 1, 21, stderr);
        return packer::cli::exit_resource;
    } catch (const std::system_error& e) {
        if (e.code() == std::errc::not_enough_memory ||
            e.code() == std::errc::resource_unavailable_try_again) {
            (void)std::fwrite("error: out of memory\n", 1, 21, stderr);
            return packer::cli::exit_resource;
        }
        throw;
    }
}
#else
int main(int argc, char** argv) {
    try {
        std::vector<std::string> args(argv, argv + argc);
        return packer::cli::run(args);
    } catch (const std::bad_alloc&) {
        (void)std::fwrite("error: out of memory\n", 1, 21, stderr);
        return packer::cli::exit_resource;
    } catch (const std::system_error& e) {
        if (e.code() == std::errc::not_enough_memory ||
            e.code() == std::errc::resource_unavailable_try_again) {
            (void)std::fwrite("error: out of memory\n", 1, 21, stderr);
            return packer::cli::exit_resource;
        }
        throw;
    }
}
#endif
