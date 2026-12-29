#include "cli/cli.hpp"
#include "core/unicode.hpp"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <new>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#if defined(_MSC_VER) && defined(_DEBUG)
#include <crtdbg.h>

namespace {
// Headless CLI: write Debug CRT errors and assertions to stderr and terminate
// with exit code 3 instead of blocking on a modal MessageBox or silently
// continuing past an assertion.
int __cdecl crt_report_hook(int report_type, wchar_t* message, int* /*return_value*/) noexcept {
    if (report_type != _CRT_ERROR && report_type != _CRT_ASSERT)
        return FALSE;
    const HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
    if (out != nullptr && out != INVALID_HANDLE_VALUE && message != nullptr) {
        char buf[2048];
        const int n = WideCharToMultiByte(CP_UTF8, 0, message, -1, buf, static_cast<int>(sizeof(buf) - 1),
                                          nullptr, nullptr);
        DWORD written = 0;
        if (n > 1) {
            buf[n - 1] = '\n';
            (void)WriteFile(out, buf, static_cast<DWORD>(n), &written, nullptr);
        }
    }
    TerminateProcess(GetCurrentProcess(), 3);
    return TRUE;
}

// The containers of the debug library allocate in noexcept functions, such as
// the move constructor of a vector. Without memory that ends here.
[[noreturn]] void __cdecl terminate_without_memory() noexcept {
    try {
        if (const std::exception_ptr e = std::current_exception())
            std::rethrow_exception(e);
    } catch (const std::bad_alloc&) {
        (void)std::fwrite("error: out of memory\n", 1, 21, stderr);
        TerminateProcess(GetCurrentProcess(), packer::cli::exit_resource);
    } catch (...) {
        std::abort();
    }
    std::abort();
}
} // namespace
#endif

// wmain receives the exact UTF-16 command line; converting to WTF-8 keeps
// names with unpaired surrogates intact.
int wmain(int argc, wchar_t** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
#if defined(_MSC_VER) && defined(_DEBUG)
    _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportHookW2(_CRT_RPTHOOK_INSTALL, &crt_report_hook);
    std::set_terminate(&terminate_without_memory);
#endif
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
