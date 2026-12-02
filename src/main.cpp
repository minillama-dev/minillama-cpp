// MiniLlama C++20 Entry Point
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <csignal>
#endif

#include "minillama/cli.hpp"
#include "minillama/config.hpp"

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    // Enable ANSI virtual terminal sequences on stdout when attached to a console
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut != INVALID_HANDLE_VALUE && hOut != nullptr) {
        DWORD mode = 0;
        if (GetConsoleMode(hOut, &mode)) {
            SetConsoleMode(hOut, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        }
    }
#else
    // Ignore SIGPIPE so disconnected HTTP/SSE clients never terminate the daemon
    std::signal(SIGPIPE, SIG_IGN);
#endif

    minillama::config::ensure_directories();
    return minillama::cli::run_cli(argc, argv);
}
