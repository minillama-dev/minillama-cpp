// MiniLlama C++20 Cross-Platform System Tray / Daemon Loop & Login Autostart
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#else
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <limits.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#include "minillama/tray.hpp"
#include "minillama/config.hpp"

#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace minillama::tray {

#ifdef _WIN32

namespace {

constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"MiniLlama";
constexpr wchar_t kTrayWindowClass[] = L"MiniLlamaCppTrayWindowClass";

constexpr UINT kTrayCallbackMsg = WM_APP + 101;
constexpr UINT kTrayIconId = 1;

constexpr UINT_PTR kCmdOpenDashboard = 1001;
constexpr UINT_PTR kCmdToggleAutostart = 1002;
constexpr UINT_PTR kCmdQuit = 1003;

std::wstring get_executable_path_w() {
    std::vector<wchar_t> buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            return std::wstring(buf.data(), len);
        }
        buf.resize(buf.size() * 2, L'\0');
    }
}

// Create a crisp 32x32 fallback green MiniLlama icon using GDI when minillama.ico is absent
HICON create_fallback_tray_icon() {
    constexpr int kSize = 32;

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = kSize;
    bi.bV5Height = -kSize; // top-down DIB
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc,
                                      reinterpret_cast<BITMAPINFO*>(&bi),
                                      DIB_RGB_COLORS,
                                      &bits,
                                      nullptr,
                                      0);
    ReleaseDC(nullptr, hdc);

    if (!hColor || !bits) {
        if (hColor) DeleteObject(hColor);
        return nullptr;
    }

    auto* pixels = static_cast<uint32_t*>(bits);
    const float cx = (kSize - 1) * 0.5f;
    const float cy = (kSize - 1) * 0.5f;
    const float radius = 14.5f;

    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            const float dx = static_cast<float>(x) - cx;
            const float dy = static_cast<float>(y) - cy;
            const float dist = std::sqrt(dx * dx + dy * dy);
            uint32_t bgra = 0x00000000;
            if (dist <= radius) {
                // Emerald green circle (#01A863) with clean white "M" glyph
                const bool in_left_stem = (x >= 8 && x <= 10 && y >= 9 && y <= 23);
                const bool in_right_stem = (x >= 21 && x <= 23 && y >= 9 && y <= 23);
                const bool in_left_diag = (x >= 10 && x <= 16 && y >= 9 && y <= 18 &&
                                           std::abs((y - 9) - (x - 10)) <= 1);
                const bool in_right_diag = (x >= 15 && x <= 21 && y >= 9 && y <= 18 &&
                                            std::abs((y - 9) - (21 - x)) <= 1);
                if (in_left_stem || in_right_stem || in_left_diag || in_right_diag) {
                    bgra = 0xFFFFFFFF; // White
                } else {
                    bgra = 0xFF01A863; // ARGB: A=FF, R=01, G=A8, B=63
                }
            }
            pixels[y * kSize + x] = bgra;
        }
    }

    HBITMAP hMask = CreateBitmap(kSize, kSize, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;

    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(hColor);
    if (hMask) DeleteObject(hMask);
    return icon;
}

HICON load_tray_icon(bool& owned_out) {
    owned_out = false;
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    HICON hResIcon = static_cast<HICON>(LoadImageW(
        hinst, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (hResIcon) {
        owned_out = true;
        return hResIcon;
    }
    std::error_code ec;
    const auto ico_path = config::assets_dir() / "minillama.ico";
    if (std::filesystem::is_regular_file(ico_path, ec)) {
        const std::wstring wpath = ico_path.wstring();
        HICON hIcon = static_cast<HICON>(LoadImageW(nullptr,
                                                    wpath.c_str(),
                                                    IMAGE_ICON,
                                                    0,
                                                    0,
                                                    LR_LOADFROMFILE | LR_DEFAULTSIZE));
        if (hIcon) {
            owned_out = true;
            return hIcon;
        }
    }
    HICON fallback = create_fallback_tray_icon();
    if (fallback) {
        owned_out = true;
        return fallback;
    }
    return LoadIconW(nullptr, MAKEINTRESOURCEW(32512)); // IDI_APPLICATION (wide)
}

struct TrayState {
    int port = 11434;
    std::function<void()> on_quit;
    NOTIFYICONDATAW nid{};
    UINT taskbar_created_msg = 0;
    bool icon_added = false;
    bool quit_notified = false;
};

void show_context_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }

    AppendMenuW(menu, MF_STRING, kCmdOpenDashboard, L"Open Dashboard");
    SetMenuDefaultItem(menu, static_cast<UINT>(kCmdOpenDashboard), FALSE);

    const UINT autostart_flags = MF_STRING | (is_autostart_enabled() ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(menu, autostart_flags, kCmdToggleAutostart, L"Autostart on Login");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdQuit, L"Quit MiniLlama");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu,
                   TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_BOTTOMALIGN,
                   pt.x,
                   pt.y,
                   0,
                   hwnd,
                   nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    auto* state = reinterpret_cast<TrayState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lparam);
        state = static_cast<TrayState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    if (state && state->taskbar_created_msg != 0 && msg == state->taskbar_created_msg) {
        if (Shell_NotifyIconW(NIM_ADD, &state->nid)) {
            state->icon_added = true;
        }
        return 0;
    }

    switch (msg) {
    case kTrayCallbackMsg: {
        const UINT event = static_cast<UINT>(lparam & 0xFFFF);
        if (event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK) {
            if (state) {
                open_dashboard_in_app(state->port);
            }
        } else if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU) {
            show_context_menu(hwnd);
        }
        return 0;
    }

    case WM_COMMAND: {
        const UINT_PTR cmd = LOWORD(wparam);
        if (cmd == kCmdOpenDashboard) {
            if (state) {
                open_dashboard_in_app(state->port);
            }
        } else if (cmd == kCmdToggleAutostart) {
            const bool next = !is_autostart_enabled();
            if (!set_autostart(next)) {
                config::log_warn("tray", "Failed to update Windows login autostart registry value");
            }
        } else if (cmd == kCmdQuit) {
            DestroyWindow(hwnd);
        }
        return 0;
    }

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (state) {
            if (state->icon_added) {
                Shell_NotifyIconW(NIM_DELETE, &state->nid);
                state->icon_added = false;
            }
            if (!state->quit_notified) {
                state->quit_notified = true;
                if (state->on_quit) {
                    state->on_quit();
                }
            }
        }
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

} // namespace

bool is_autostart_enabled() {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    const LONG rc = RegQueryValueExW(hkey, kRunValueName, nullptr, &type, nullptr, &cb);
    RegCloseKey(hkey);
    return (rc == ERROR_SUCCESS) &&
           (type == REG_SZ || type == REG_EXPAND_SZ) &&
           (cb > sizeof(wchar_t));
}

bool set_autostart(bool enable) {
    // Clean up any legacy Startup folder .lnk to avoid duplicate launches on login
    wchar_t appdata_buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, appdata_buf))) {
        std::error_code ec;
        std::filesystem::remove(
            std::filesystem::path(appdata_buf) / L"Microsoft" / L"Windows" / L"Start Menu" / L"Programs" / L"Startup" / L"MiniLlama.lnk",
            ec);
    }

    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
                        kRunKeyPath,
                        0,
                        nullptr,
                        0,
                        KEY_SET_VALUE,
                        nullptr,
                        &hkey,
                        nullptr) != ERROR_SUCCESS) {
        return false;
    }

    bool ok = false;
    if (enable) {
        const std::wstring exe = get_executable_path_w();
        if (!exe.empty()) {
            std::error_code ec;
            const auto app_exe = std::filesystem::path(exe).parent_path() / L"minillama-app.exe";
            const std::wstring cmd = std::filesystem::is_regular_file(app_exe, ec)
                ? (L"\"" + app_exe.wstring() + L"\" --daemon")
                : (L"\"" + exe + L"\" daemon --tray");
            const DWORD bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
            const LONG rc = RegSetValueExW(hkey,
                                           kRunValueName,
                                           0,
                                           REG_SZ,
                                           reinterpret_cast<const BYTE*>(cmd.c_str()),
                                           bytes);
            ok = (rc == ERROR_SUCCESS);
        }
    } else {
        const LONG rc = RegDeleteValueW(hkey, kRunValueName);
        ok = (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
    }

    RegCloseKey(hkey);
    return ok;
}

void open_dashboard_in_browser(int port) {
    const int effective_port = (port > 0) ? port : 11434;
    const std::wstring url = L"http://127.0.0.1:" + std::to_wstring(effective_port) + L"/";
    ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

bool launch_desktop_app_host(int port, bool daemon_only) {
    const int effective_port = (port > 0) ? port : 11434;
    const std::wstring exe = get_executable_path_w();
    if (exe.empty()) return false;
    std::error_code ec;
    const auto app_exe = std::filesystem::path(exe).parent_path() / L"minillama-app.exe";
    if (!std::filesystem::is_regular_file(app_exe, ec)) {
        return false;
    }
    std::wstring cmd = L"\"" + app_exe.wstring() + L"\" --port " + std::to_wstring(effective_port);
    if (daemon_only) {
        cmd += L" --daemon";
    }
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        app_exe.c_str(),
        cmd_buf.data(),
        nullptr,
        nullptr,
        FALSE,
        DETACHED_PROCESS,
        nullptr,
        app_exe.parent_path().c_str(),
        &si,
        &pi);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

bool stop_desktop_app_host(int port) {
    const int effective_port = (port > 0) ? port : 11434;
    const std::wstring exe = get_executable_path_w();
    if (!exe.empty()) {
        std::error_code ec;
        const auto app_exe = std::filesystem::path(exe).parent_path() / L"minillama-app.exe";
        if (std::filesystem::is_regular_file(app_exe, ec)) {
            std::wstring cmd = L"\"" + app_exe.wstring() + L"\" --quit --port " + std::to_wstring(effective_port);
            std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
            cmd_buf.push_back(L'\0');
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(app_exe.c_str(), cmd_buf.data(), nullptr, nullptr, FALSE,
                               CREATE_NO_WINDOW, nullptr, app_exe.parent_path().c_str(), &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 3000);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
                return true;
            }
        }
    }
    return false;
}

void open_dashboard_in_app(int port) {
    if (launch_desktop_app_host(port, false)) {
        return;
    }
    open_dashboard_in_browser(port);
}

int run_tray_loop(int http_port, std::function<void()> on_quit) {
    HINSTANCE hinst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = tray_wnd_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = kTrayWindowClass;

    // Ignore ERROR_CLASS_ALREADY_EXISTS if invoked more than once
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        config::log_error("tray", "Failed to register Win32 tray window class");
        if (on_quit) on_quit();
        return 1;
    }

    TrayState state;
    state.port = (http_port > 0) ? http_port : 11434;
    state.on_quit = std::move(on_quit);
    state.taskbar_created_msg = RegisterWindowMessageW(L"TaskbarCreated");

    HWND hwnd = CreateWindowExW(0,
                                kTrayWindowClass,
                                L"MiniLlama",
                                WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT,
                                CW_USEDEFAULT,
                                CW_USEDEFAULT,
                                CW_USEDEFAULT,
                                nullptr,
                                nullptr,
                                hinst,
                                &state);
    if (!hwnd) {
        config::log_error("tray", "Failed to create Win32 tray window");
        if (state.on_quit) state.on_quit();
        UnregisterClassW(kTrayWindowClass, hinst);
        return 1;
    }

    bool icon_owned = false;
    HICON hIcon = load_tray_icon(icon_owned);

    state.nid.cbSize = sizeof(NOTIFYICONDATAW);
    state.nid.hWnd = hwnd;
    state.nid.uID = kTrayIconId;
    state.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    state.nid.uCallbackMessage = kTrayCallbackMsg;
    state.nid.hIcon = hIcon;

    const std::wstring tip = L"MiniLlama C++ (http://127.0.0.1:" + std::to_wstring(state.port) + L")";
    std::wcsncpy(state.nid.szTip, tip.c_str(), (sizeof(state.nid.szTip) / sizeof(wchar_t)) - 1);
    state.nid.szTip[(sizeof(state.nid.szTip) / sizeof(wchar_t)) - 1] = L'\0';

    if (Shell_NotifyIconW(NIM_ADD, &state.nid)) {
        state.icon_added = true;
    } else {
        config::log_warn("tray", "Shell_NotifyIconW(NIM_ADD) failed");
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (state.icon_added) {
        Shell_NotifyIconW(NIM_DELETE, &state.nid);
        state.icon_added = false;
    }
    if (icon_owned && hIcon) {
        DestroyIcon(hIcon);
    }
    UnregisterClassW(kTrayWindowClass, hinst);

    return static_cast<int>(msg.wParam);
}

#elif defined(__APPLE__)

namespace {

volatile std::sig_atomic_t g_tray_stop_requested = 0;

void tray_signal_handler(int /*sig*/) {
    g_tray_stop_requested = 1;
}

std::filesystem::path launch_agent_plist_path() {
    const char* home = std::getenv("HOME");
    if (!home || !*home) {
        return {};
    }
    return std::filesystem::path(home) / "Library" / "LaunchAgents" / "com.minillama.daemon.plist";
}

std::string get_executable_path_macos() {
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size == 0) {
        return {};
    }
    std::vector<char> buf(size, '\0');
    if (_NSGetExecutablePath(buf.data(), &size) != 0) {
        return {};
    }
    std::error_code ec;
    auto resolved = std::filesystem::weakly_canonical(std::filesystem::path(buf.data()), ec);
    return ec ? std::string(buf.data()) : resolved.string();
}

std::string xml_escape(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        switch (c) {
        case '&':  out += "&amp;";  break;
        case '<':  out += "&lt;";   break;
        case '>':  out += "&gt;";   break;
        case '"':  out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:   out.push_back(c); break;
        }
    }
    return out;
}

void spawn_browser_detached(const char* prog, const std::string& url) {
    pid_t pid = ::fork();
    if (pid < 0) {
        return;
    }
    if (pid == 0) {
        ::setsid();
        pid_t gpid = ::fork();
        if (gpid == 0) {
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) {
                    ::close(devnull);
                }
            }
            std::string prog_copy(prog);
            std::string url_copy(url);
            char* argv[] = {prog_copy.data(), url_copy.data(), nullptr};
            ::execvp(prog, argv);
            ::_exit(127);
        }
        ::_exit(0);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

} // namespace

bool is_autostart_enabled() {
    const auto path = launch_agent_plist_path();
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

bool set_autostart(bool enable) {
    const auto path = launch_agent_plist_path();
    if (path.empty()) {
        return false;
    }

    std::error_code ec;
    if (!enable) {
        if (!std::filesystem::exists(path, ec)) {
            return true;
        }
        std::filesystem::remove(path, ec);
        return !ec;
    }

    const std::string exe = get_executable_path_macos();
    if (exe.empty()) {
        return false;
    }

    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }

    const std::string log_path = (config::logs_dir() / "minillama-launchd.log").string();
    std::ofstream ofs(path, std::ios::out | std::ios::trunc);
    if (!ofs) {
        return false;
    }

    ofs << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        << "<plist version=\"1.0\">\n"
        << "<dict>\n"
        << "    <key>Label</key>\n"
        << "    <string>com.minillama.daemon</string>\n"
        << "    <key>ProgramArguments</key>\n"
        << "    <array>\n"
        << "        <string>" << xml_escape(exe) << "</string>\n"
        << "        <string>daemon</string>\n"
        << "        <string>--tray</string>\n"
        << "    </array>\n"
        << "    <key>RunAtLoad</key>\n"
        << "    <true/>\n"
        << "    <key>KeepAlive</key>\n"
        << "    <false/>\n"
        << "    <key>StandardOutPath</key>\n"
        << "    <string>" << xml_escape(log_path) << "</string>\n"
        << "    <key>StandardErrorPath</key>\n"
        << "    <string>" << xml_escape(log_path) << "</string>\n"
        << "</dict>\n"
        << "</plist>\n";

    ofs.flush();
    return ofs.good();
}

void open_dashboard_in_browser(int port) {
    const int effective_port = (port > 0) ? port : 11434;
    const std::string url = "http://127.0.0.1:" + std::to_string(effective_port) + "/";
    spawn_browser_detached("open", url);
}

void open_dashboard_in_app(int port) {
    const int effective_port = (port > 0) ? port : 11434;
    const std::string app_arg = "--app=http://127.0.0.1:" + std::to_string(effective_port) + "/";
    const char* browsers[] = {
        "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
        "/Applications/Brave Browser.app/Contents/MacOS/Brave Browser",
        "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
        "/Applications/Chromium.app/Contents/MacOS/Chromium",
    };
    std::error_code ec;
    for (const char* b : browsers) {
        if (std::filesystem::is_regular_file(b, ec)) {
            spawn_browser_detached(b, app_arg);
            return;
        }
    }
    open_dashboard_in_browser(effective_port);
}

bool launch_desktop_app_host(int port, bool daemon_only) {
    const std::string exe = get_executable_path_macos();
    if (exe.empty()) return false;
    const int effective_port = (port > 0) ? port : 11434;
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        pid_t gpid = ::fork();
        if (gpid == 0) {
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) ::close(devnull);
            }
            std::string p_str = std::to_string(effective_port);
            std::string arg1 = "daemon";
            std::string arg2 = "--port";
            std::string exe_copy = exe;
            char* argv[] = {exe_copy.data(), arg1.data(), arg2.data(), p_str.data(), nullptr};
            ::execv(exe.c_str(), argv);
            ::_exit(127);
        }
        ::_exit(0);
    }
    if (pid > 0) {
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
    if (!daemon_only) {
        struct timespec ts{0, 400 * 1000 * 1000};
        ::nanosleep(&ts, nullptr);
        open_dashboard_in_app(effective_port);
    }
    return true;
}

bool stop_desktop_app_host(int /*port*/) {
    return false;
}

int run_tray_loop(int http_port, std::function<void()> on_quit) {
    g_tray_stop_requested = 0;

    struct sigaction sa{};
    sa.sa_handler = tray_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    struct sigaction prev_int{};
    struct sigaction prev_term{};
    const bool has_prev_int = (::sigaction(SIGINT, &sa, &prev_int) == 0);
    const bool has_prev_term = (::sigaction(SIGTERM, &sa, &prev_term) == 0);

    const int effective_port = (http_port > 0) ? http_port : 11434;
    config::log_info("tray",
                     "Running macOS daemon signal loop for http://127.0.0.1:" +
                         std::to_string(effective_port) + "/ (SIGINT/SIGTERM to quit)");

    while (g_tray_stop_requested == 0) {
        struct timespec ts{};
        ts.tv_sec = 0;
        ts.tv_nsec = 200 * 1000 * 1000;
        ::nanosleep(&ts, nullptr);
    }

    if (has_prev_int) {
        ::sigaction(SIGINT, &prev_int, nullptr);
    }
    if (has_prev_term) {
        ::sigaction(SIGTERM, &prev_term, nullptr);
    }

    if (on_quit) {
        on_quit();
    }
    return 0;
}

#else

namespace {

volatile std::sig_atomic_t g_tray_stop_requested = 0;

void tray_signal_handler(int /*sig*/) {
    g_tray_stop_requested = 1;
}

std::filesystem::path desktop_autostart_path() {
    const char* home = std::getenv("HOME");
    if (!home || !*home) {
        return {};
    }
    return std::filesystem::path(home) / ".config" / "autostart" / "minillama.desktop";
}

std::string get_executable_path_linux() {
#ifdef PATH_MAX
    size_t buf_size = static_cast<size_t>(PATH_MAX);
#else
    size_t buf_size = 4096;
#endif
    std::vector<char> buf(buf_size, '\0');
    for (;;) {
        const ssize_t len = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
        if (len < 0) {
            return {};
        }
        if (static_cast<size_t>(len) < buf.size() - 1) {
            buf[static_cast<size_t>(len)] = '\0';
            return std::string(buf.data(), static_cast<size_t>(len));
        }
        buf.resize(buf.size() * 2, '\0');
    }
}

std::string escape_desktop_exec_arg(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 2);
    out.push_back('"');
    for (char c : input) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

void spawn_browser_detached(const char* prog, const std::string& url) {
    pid_t pid = ::fork();
    if (pid < 0) {
        return;
    }
    if (pid == 0) {
        ::setsid();
        pid_t gpid = ::fork();
        if (gpid == 0) {
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) {
                    ::close(devnull);
                }
            }
            std::string prog_copy(prog);
            std::string url_copy(url);
            char* argv[] = {prog_copy.data(), url_copy.data(), nullptr};
            ::execvp(prog, argv);
            ::_exit(127);
        }
        ::_exit(0);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
}

} // namespace

bool is_autostart_enabled() {
    const auto path = desktop_autostart_path();
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

bool set_autostart(bool enable) {
    const auto path = desktop_autostart_path();
    if (path.empty()) {
        return false;
    }

    std::error_code ec;
    if (!enable) {
        if (!std::filesystem::exists(path, ec)) {
            return true;
        }
        std::filesystem::remove(path, ec);
        return !ec;
    }

    const std::string exe = get_executable_path_linux();
    if (exe.empty()) {
        return false;
    }

    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }

    std::ofstream ofs(path, std::ios::out | std::ios::trunc);
    if (!ofs) {
        return false;
    }

    ofs << "[Desktop Entry]\n"
        << "Type=Application\n"
        << "Version=1.0\n"
        << "Name=MiniLlama\n"
        << "Comment=MiniLlama Local AI Daemon\n"
        << "Exec=" << escape_desktop_exec_arg(exe) << " daemon --tray\n"
        << "Terminal=false\n"
        << "Categories=Utility;Development;\n"
        << "X-GNOME-Autostart-enabled=true\n";

    ofs.flush();
    return ofs.good();
}

void open_dashboard_in_browser(int port) {
    const int effective_port = (port > 0) ? port : 11434;
    const std::string url = "http://127.0.0.1:" + std::to_string(effective_port) + "/";
    spawn_browser_detached("xdg-open", url);
}

void open_dashboard_in_app(int port) {
    const int effective_port = (port > 0) ? port : 11434;
    const std::string app_arg = "--app=http://127.0.0.1:" + std::to_string(effective_port) + "/";
    const char* browsers[] = {
        "/usr/bin/google-chrome",
        "/usr/bin/google-chrome-stable",
        "/usr/bin/chromium",
        "/usr/bin/chromium-browser",
        "/usr/bin/brave-browser",
        "/usr/bin/microsoft-edge",
    };
    std::error_code ec;
    for (const char* b : browsers) {
        if (std::filesystem::is_regular_file(b, ec)) {
            spawn_browser_detached(b, app_arg);
            return;
        }
    }
    open_dashboard_in_browser(effective_port);
}

bool launch_desktop_app_host(int port, bool daemon_only) {
    const std::string exe = get_executable_path_linux();
    if (exe.empty()) return false;
    const int effective_port = (port > 0) ? port : 11434;
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        pid_t gpid = ::fork();
        if (gpid == 0) {
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) ::close(devnull);
            }
            std::string p_str = std::to_string(effective_port);
            std::string arg1 = "daemon";
            std::string arg2 = "--port";
            std::string exe_copy = exe;
            char* argv[] = {exe_copy.data(), arg1.data(), arg2.data(), p_str.data(), nullptr};
            ::execv(exe.c_str(), argv);
            ::_exit(127);
        }
        ::_exit(0);
    }
    if (pid > 0) {
        int st = 0;
        while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
    if (!daemon_only) {
        struct timespec ts{0, 400 * 1000 * 1000};
        ::nanosleep(&ts, nullptr);
        open_dashboard_in_app(effective_port);
    }
    return true;
}

bool stop_desktop_app_host(int /*port*/) {
    return false;
}

int run_tray_loop(int http_port, std::function<void()> on_quit) {
    g_tray_stop_requested = 0;

    struct sigaction sa{};
    sa.sa_handler = tray_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    struct sigaction prev_int{};
    struct sigaction prev_term{};
    const bool has_prev_int = (::sigaction(SIGINT, &sa, &prev_int) == 0);
    const bool has_prev_term = (::sigaction(SIGTERM, &sa, &prev_term) == 0);

    const int effective_port = (http_port > 0) ? http_port : 11434;
    config::log_info("tray",
                     "Running Linux daemon signal loop for http://127.0.0.1:" +
                         std::to_string(effective_port) + "/ (SIGINT/SIGTERM to quit)");

    while (g_tray_stop_requested == 0) {
        struct timespec ts{};
        ts.tv_sec = 0;
        ts.tv_nsec = 200 * 1000 * 1000;
        ::nanosleep(&ts, nullptr);
    }

    if (has_prev_int) {
        ::sigaction(SIGINT, &prev_int, nullptr);
    }
    if (has_prev_term) {
        ::sigaction(SIGTERM, &prev_term, nullptr);
    }

    if (on_quit) {
        on_quit();
    }
    return 0;
}

#endif

} // namespace minillama::tray
