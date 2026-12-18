#include "cli/password.hpp"

#include <cstdio>
#include <format>

#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <termios.h>
#include <unistd.h>
#endif

namespace packer::cli {
namespace {

void say(std::string_view s) {
    (void)std::fwrite(s.data(), 1, s.size(), stderr);
}

Error too_long() {
    return Error{ErrorCode::invalid_argument,
                 std::format("the password is longer than {} bytes", kMaxPassword)};
}

Error no_console() {
    return Error{
        ErrorCode::invalid_argument,
        "standard input is not a console: type the password on a console, or give it on standard input "
        "with --password-stdin"};
}

int read_byte(char& c) {
#if defined(_WIN32)
    return _read(0, &c, 1);
#else
    return static_cast<int>(::read(STDIN_FILENO, &c, 1));
#endif
}

#if !defined(_WIN32)
volatile sig_atomic_t g_tty_active = 0;
volatile sig_atomic_t g_tty_signal = 0;
termios g_saved_termios{};

void restore_tty_on_signal(int sig) {
    if (g_tty_active) {
        ::tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_termios);
        g_tty_active = 0;
        const char nl = '\n';
        const auto ignored = ::write(STDERR_FILENO, &nl, 1);
        (void)ignored;
    }
    g_tty_signal = sig;
}
#endif

// One line of standard input, unbuffered so no copy stays behind in a
// stream buffer; a trailing CR is dropped.
Result<archive::SecretBytes> read_line() {
    PACKER_TRY_ASSIGN(archive::SecretBytes buf, archive::SecretBytes::allocate(kMaxPassword + 1));
    std::size_t n = 0;
    for (char c = 0;;) {
        const int got = read_byte(c);
        if (got < 0) {
#if !defined(_WIN32)
            if (errno == EINTR)
                return make_error(ErrorCode::cancelled, "cancelled");
#endif
            return make_error(ErrorCode::io, "cannot read the password from standard input");
        }
        if (got == 0 || c == '\n')
            break;
        if (n == kMaxPassword + 1)
            return std::unexpected(too_long());
        buf.data()[n++] = static_cast<std::uint8_t>(c);
        c = 0;
    }
    if (n > 0 && buf.data()[n - 1] == '\r')
        --n;
    if (n > kMaxPassword)
        return std::unexpected(too_long());
    return archive::SecretBytes::copy(buf.view().substr(0, n));
}

} // namespace

Result<archive::SecretBytes> read_console_password(std::string_view prompt) {
#if defined(_WIN32)
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (in == INVALID_HANDLE_VALUE || !GetConsoleMode(in, &mode))
        return std::unexpected(no_console());
    constexpr DWORD kChars = kMaxPassword + 2; // room for CR LF
    PACKER_TRY_ASSIGN(archive::SecretBytes wide, archive::SecretBytes::allocate(kChars * sizeof(wchar_t)));
    say(prompt);
    SetConsoleMode(in, (mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT)) | ENABLE_LINE_INPUT |
                           ENABLE_PROCESSED_INPUT);
    DWORD n = 0;
    const BOOL ok = ReadConsoleW(in, wide.data(), kChars, &n, nullptr);
    SetConsoleMode(in, mode);
    say("\n");
    auto* w = reinterpret_cast<wchar_t*>(wide.data());
    if (!ok)
        return make_error(ErrorCode::io, "cannot read the password from the console");
    if (n == 0 || w[n - 1] != L'\n') {
        if (n < kChars)
            return make_error(ErrorCode::cancelled, "no password was entered");
        FlushConsoleInputBuffer(in);
        return std::unexpected(too_long());
    }
    while (n > 0 && (w[n - 1] == L'\n' || w[n - 1] == L'\r'))
        --n;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    if (n > 0 && bytes <= 0)
        return make_error(ErrorCode::invalid_argument, "the password is not valid text");
    if (static_cast<std::size_t>(bytes) > kMaxPassword)
        return std::unexpected(too_long());
    PACKER_TRY_ASSIGN(archive::SecretBytes pw,
                      archive::SecretBytes::allocate(static_cast<std::size_t>(bytes)));
    if (bytes > 0)
        WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), reinterpret_cast<char*>(pw.data()), bytes,
                            nullptr, nullptr);
    return pw;
#else
    termios old{};
    if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &old) != 0)
        return std::unexpected(no_console());
    g_saved_termios = old;
    g_tty_signal = 0;
    struct sigaction sa{};
    sa.sa_handler = restore_tty_on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // no SA_RESTART so read() returns EINTR cleanly on interrupt
    struct sigaction prev_int{}, prev_term{}, prev_hup{};
    const bool has_int = ::sigaction(SIGINT, nullptr, &prev_int) == 0 && prev_int.sa_handler != SIG_IGN &&
                         ::sigaction(SIGINT, &sa, nullptr) == 0;
    const bool has_term = ::sigaction(SIGTERM, nullptr, &prev_term) == 0 && prev_term.sa_handler != SIG_IGN &&
                          ::sigaction(SIGTERM, &sa, nullptr) == 0;
    const bool has_hup = ::sigaction(SIGHUP, nullptr, &prev_hup) == 0 && prev_hup.sa_handler != SIG_IGN &&
                         ::sigaction(SIGHUP, &sa, nullptr) == 0;
    say(prompt);
    termios quiet = old;
    quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
    g_tty_active = 1;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &quiet);
    auto pw = read_line();
    const bool was_active = g_tty_active != 0;
    g_tty_active = 0;
    if (was_active) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &old);
        say("\n");
    }
    if (has_int)
        ::sigaction(SIGINT, &prev_int, nullptr);
    if (has_term)
        ::sigaction(SIGTERM, &prev_term, nullptr);
    if (has_hup)
        ::sigaction(SIGHUP, &prev_hup, nullptr);
    if (g_tty_signal != 0) {
        // Restore default disposition and re-raise so parent shells/supervisors observe
        // signal termination rather than a normal exit status (D-08), even when
        // InterruptGuard installed a process-wide cancellation handler beforehand.
        const int sig = static_cast<int>(g_tty_signal);
        g_tty_signal = 0;
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        (void)::sigaction(sig, &dfl, nullptr);
        (void)::raise(sig);
        return make_error(ErrorCode::cancelled, "cancelled");
    }
    return pw;
#endif
}

Result<archive::SecretBytes> read_stdin_password() {
    return read_line();
}

} // namespace packer::cli
