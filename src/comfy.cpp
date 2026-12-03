#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "httplib.h"

#include "minillama/comfy.hpp"
#include "minillama/config.hpp"
#include "minillama/embedded_python.hpp"
#include "minillama/hw.hpp"
#include "minillama/net.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace minillama::comfy {

namespace {

constexpr int kComfyPort = 8188;
constexpr const char* kComfyZipUrl =
    "https://github.com/comfyanonymous/ComfyUI/archive/refs/heads/master.zip";
constexpr uint64_t kSdxlSizeThresholdBytes = 3500000000ULL; // >3.5 GB defaults to sdxl

#ifdef _WIN32
std::once_flag g_wsa_once;
void ensure_winsock() {
    std::call_once(g_wsa_once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}
#endif

std::string path_to_utf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

fs::path utf8_to_path(const std::string& s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}
#endif

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trim(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

#ifdef _WIN32
std::wstring quote_win_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out;
    out.push_back(L'"');
    for (auto it = arg.begin();; ++it) {
        size_t num_backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++num_backslashes;
        }
        if (it == arg.end()) {
            out.append(num_backslashes * 2, L'\\');
            break;
        } else if (*it == L'"') {
            out.append(num_backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(num_backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}

std::string escape_ps_single_quoted(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\'') {
            out += "''";
        } else {
            out.push_back(c);
        }
    }
    return out;
}
#endif

std::string sanitize_filename(const std::string& raw) {
    std::string s = raw;
    // Strip any directory component
    size_t slash = s.find_last_of("/\\");
    if (slash != std::string::npos) {
        s = s.substr(slash + 1);
    }
    // Strip query / fragment if any
    size_t q = s.find_first_of("?#");
    if (q != std::string::npos) {
        s = s.substr(0, q);
    }
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c < 32 || c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out = trim(out);
    while (!out.empty() && (out.front() == '.' || out.front() == ' ')) {
        out.erase(out.begin());
    }
    if (out.empty() || out == "." || out == "..") {
        return "model.safetensors";
    }
    return out;
}

std::string format_bytes(uint64_t n) {
    std::ostringstream oss;
    oss.setf(std::ios::fixed);
    if (n >= (1ULL << 30)) {
        oss.precision(2);
        oss << (static_cast<double>(n) / static_cast<double>(1ULL << 30)) << " GB";
    } else if (n >= (1ULL << 20)) {
        oss.precision(1);
        oss << (static_cast<double>(n) / static_cast<double>(1ULL << 20)) << " MB";
    } else if (n >= (1ULL << 10)) {
        oss.precision(0);
        oss << (static_cast<double>(n) / static_cast<double>(1ULL << 10)) << " KB";
    } else {
        oss << n << " B";
    }
    return oss.str();
}

#ifdef _WIN32
int run_powershell(const std::string& command, const fs::path& cwd, std::string* output_out) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;

    HANDLE h_read = nullptr;
    HANDLE h_write = nullptr;
    if (!CreatePipe(&h_read, &h_write, &sa, 0)) {
        if (output_out) *output_out = "CreatePipe failed";
        return -1;
    }
    SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

    std::error_code ec;
    fs::path ps_exe = "C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (!fs::is_regular_file(ps_exe, ec)) {
        ps_exe = "powershell.exe";
    }

    std::vector<std::string> args = {
        "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", command
    };
    std::wstring cmdline = quote_win_arg(ps_exe.wstring());
    for (const auto& a : args) {
        cmdline.push_back(L' ');
        cmdline += quote_win_arg(utf8_to_wide(a));
    }

    STARTUPINFOW si{};
    si.cb = sizeof(STARTUPINFOW);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = h_write;
    si.hStdError = h_write;
    si.hStdInput = INVALID_HANDLE_VALUE;

    PROCESS_INFORMATION pi{};
    std::wstring cwd_w = cwd.empty() ? L"" : cwd.wstring();
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    BOOL ok = CreateProcessW(
        ps_exe.c_str(),
        cmd_buf.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        cwd_w.empty() ? nullptr : cwd_w.c_str(),
        &si,
        &pi);

    CloseHandle(h_write);
    if (!ok) {
        CloseHandle(h_read);
        if (output_out) *output_out = "Failed to start powershell.exe";
        return -1;
    }

    std::string out;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(h_read, buf, sizeof(buf), &n, nullptr) && n > 0) {
        out.append(buf, n);
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(h_read);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (output_out) *output_out = std::move(out);
    return static_cast<int>(exit_code);
}
#else
int run_cmd_posix(const std::vector<std::string>& argv_in, const fs::path& cwd, std::string* output_out) {
    if (argv_in.empty()) {
        if (output_out) *output_out = "Empty command";
        return -1;
    }
    int pipefd[2] = {-1, -1};
    if (::pipe(pipefd) != 0) {
        if (output_out) *output_out = "pipe() failed: " + std::string(std::strerror(errno));
        return -1;
    }

    std::vector<std::string> storage = argv_in;
    std::vector<char*> c_argv;
    c_argv.reserve(storage.size() + 1);
    for (auto& s : storage) {
        c_argv.push_back(s.data());
    }
    c_argv.push_back(nullptr);
    const std::string cwd_str = cwd.empty() ? std::string() : path_to_utf8(cwd);

    pid_t pid = ::fork();
    if (pid < 0) {
        const std::string err = std::strerror(errno);
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        if (output_out) *output_out = "fork() failed: " + err;
        return -1;
    }
    if (pid == 0) {
        ::close(pipefd[0]);
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        if (pipefd[1] > STDERR_FILENO) ::close(pipefd[1]);
        if (!cwd_str.empty()) {
            (void)::chdir(cwd_str.c_str());
        }
        ::execvp(c_argv[0], c_argv.data());
        _exit(127);
    }

    ::close(pipefd[1]);
    std::string out;
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    ::close(pipefd[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (output_out) *output_out = std::move(out);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
}
#endif

bool probe_localhost_port(int port, int timeout_ms = 250) {
#ifdef _WIN32
    ensure_winsock();
    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        return false;
    }

    u_long non_blocking = 1;
    ioctlsocket(sock, FIONBIO, &non_blocking);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    int rc = connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    bool open = false;
    if (rc == 0) {
        open = true;
    } else {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
            fd_set write_fds;
            FD_ZERO(&write_fds);
            FD_SET(sock, &write_fds);
            timeval tv{};
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            int sel = select(0, nullptr, &write_fds, nullptr, &tv);
            if (sel > 0 && FD_ISSET(sock, &write_fds)) {
                int so_err = 0;
                int len = sizeof(so_err);
                if (getsockopt(sock, SOL_SOCKET, SO_ERROR,
                               reinterpret_cast<char*>(&so_err), &len) == 0 && so_err == 0) {
                    open = true;
                }
            }
        }
    }

    closesocket(sock);
    return open;
#else
    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return false;
    }

    int flags = ::fcntl(sock, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(sock, F_SETFL, flags | O_NONBLOCK);
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    int rc = ::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    bool open = false;
    if (rc == 0) {
        open = true;
    } else if (errno == EINPROGRESS) {
        fd_set write_fds;
        FD_ZERO(&write_fds);
        FD_SET(sock, &write_fds);
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        int sel = ::select(sock + 1, nullptr, &write_fds, nullptr, &tv);
        if (sel > 0 && FD_ISSET(sock, &write_fds)) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                open = true;
            }
        }
    }

    ::close(sock);
    return open;
#endif
}

fs::path find_comfy_python(const fs::path& comfy_root) {
    std::error_code ec;
#ifdef _WIN32
    // 1. Portable ComfyUI's own python_embeded (has PyTorch + CUDA preinstalled!)
    fs::path portable = comfy_root.parent_path() / "python_embeded" / "python.exe";
    if (fs::is_regular_file(portable, ec)) {
        return portable;
    }
    fs::path portable_self = comfy_root / "python_embeded" / "python.exe";
    if (fs::is_regular_file(portable_self, ec)) {
        return portable_self;
    }
    // 2. Local venv inside ComfyUI
    fs::path venv = comfy_root / "venv" / "Scripts" / "python.exe";
    if (fs::is_regular_file(venv, ec)) {
        return venv;
    }
    fs::path dot_venv = comfy_root / ".venv" / "Scripts" / "python.exe";
    if (fs::is_regular_file(dot_venv, ec)) {
        return dot_venv;
    }
    // 3. MiniLlama C++ embedded Python runtime
    fs::path emb = config::embedded_python_dir() / "python.exe";
    if (fs::is_regular_file(emb, ec)) {
        return emb;
    }
    return portable;
#else
    fs::path venv = comfy_root / "venv" / "bin" / "python";
    if (fs::is_regular_file(venv, ec)) return venv;
    fs::path venv3 = comfy_root / "venv" / "bin" / "python3";
    if (fs::is_regular_file(venv3, ec)) return venv3;
    fs::path dot_venv = comfy_root / ".venv" / "bin" / "python";
    if (fs::is_regular_file(dot_venv, ec)) return dot_venv;
    auto py_st = embedded_python::status();
    if (!py_st.python_exe.empty() && fs::is_regular_file(py_st.python_exe, ec)) {
        return py_st.python_exe;
    }
    fs::path emb = config::embedded_python_dir() / "bin" / "python3";
    if (fs::is_regular_file(emb, ec)) {
        return emb;
    }
    return !py_st.python_exe.empty() ? py_st.python_exe : emb;
#endif
}

fs::path find_comfy_root() {
    std::error_code ec;
    // Prefer portable/configured ComfyUI installs that already have Python + extra_model_paths / models
    const std::vector<fs::path> candidates = {
        config::data_dir() / "engines" / "ComfyUI_windows_portable" / "ComfyUI",
        config::data_dir() / "engines" / "ComfyUI",
        config::comfy_dir() / "ComfyUI",
        config::comfy_dir(),
        config::data_dir() / "comfyui",
    };
    fs::path first_main;
    for (const auto& c : candidates) {
        if (!fs::is_regular_file(c / "main.py", ec)) continue;
        if (first_main.empty()) first_main = c;
        fs::path py = find_comfy_python(c);
        if (!py.empty() && fs::is_regular_file(py, ec)) {
            return c;
        }
    }
    if (!first_main.empty()) return first_main;
    fs::path portable_dir = config::data_dir() / "engines" / "ComfyUI_windows_portable" / "ComfyUI";
    if (fs::is_directory(portable_dir.parent_path(), ec)) return portable_dir;
    return config::comfy_dir();
}

std::string classify_sd_family(const std::string& filename_lower, uint64_t size_bytes) {
    if (filename_lower.find("illustrious") != std::string::npos ||
        filename_lower.find("noobai") != std::string::npos ||
        filename_lower.find("ilxl") != std::string::npos) {
        return "illustrious";
    }
    if (filename_lower.find("flux") != std::string::npos) {
        return "flux";
    }
    if (filename_lower.find("sd3") != std::string::npos ||
        filename_lower.find("sd_3") != std::string::npos ||
        filename_lower.find("sd-3") != std::string::npos ||
        filename_lower.find("stable-diffusion-3") != std::string::npos) {
        return "sd3";
    }
    if (filename_lower.find("sdxl") != std::string::npos ||
        filename_lower.find("pony") != std::string::npos ||
        filename_lower.find("_xl") != std::string::npos ||
        filename_lower.find("-xl") != std::string::npos ||
        filename_lower.find("xl_") != std::string::npos ||
        filename_lower.find("xl-") != std::string::npos ||
        filename_lower.find("xl.") != std::string::npos ||
        filename_lower.find("animagine") != std::string::npos) {
        return "sdxl";
    }
    if (filename_lower.find("sd10") != std::string::npos ||
        filename_lower.find("sd1.0") != std::string::npos ||
        filename_lower.find("sd_1_0") != std::string::npos ||
        filename_lower.find("sd-1-0") != std::string::npos ||
        filename_lower.find("v1-0") != std::string::npos) {
        return "sd10";
    }
    if (filename_lower.find("sd15") != std::string::npos ||
        filename_lower.find("sd1.5") != std::string::npos ||
        filename_lower.find("sd_1_5") != std::string::npos ||
        filename_lower.find("sd-1-5") != std::string::npos ||
        filename_lower.find("v1-5") != std::string::npos ||
        filename_lower.find("sd_15") != std::string::npos ||
        filename_lower.find("sd-15") != std::string::npos) {
        return "sd15";
    }
    return (size_bytes > kSdxlSizeThresholdBytes) ? "sdxl" : "sd15";
}

std::string normalize_target_folder(const std::string& target_type) {
    std::string tt = to_lower(trim(target_type));
    if (tt.empty() || tt == "auto" || tt == "checkpoint" || tt == "checkpoints") {
        return "checkpoints";
    }
    if (tt == "lora" || tt == "loras" || tt == "locon" || tt == "dora") {
        return "loras";
    }
    if (tt == "diffusion_model" || tt == "diffusion_models" || tt == "unet") {
        return "diffusion_models";
    }
    if (tt == "vae") {
        return "vae";
    }
    if (tt == "text_encoder" || tt == "text_encoders" || tt == "clip") {
        return "text_encoders";
    }
    if (tt == "upscaler" || tt == "upscale_models") {
        return "upscale_models";
    }
    if (tt == "audio_encoder" || tt == "audio_encoders") {
        return "audio_encoders";
    }
    if (tt == "controlnet") {
        return "controlnet";
    }
    // Allow clean alphanumeric/underscore subfolder names safely
    std::string safe;
    for (char c : tt) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') {
            safe.push_back(c);
        }
    }
    return safe.empty() ? "checkpoints" : safe;
}

// ComfyUI process & install state
std::mutex g_proc_mutex;
#ifdef _WIN32
HANDLE g_comfy_process = nullptr;
DWORD g_comfy_pid = 0;
#else
pid_t g_comfy_pid = 0;
#endif

struct ComfyInstallState {
    bool installing = false;
    std::string state = "idle"; // idle | installing | done | error
    int progress = 0;
    std::string message;
    std::string error;
};
std::mutex g_install_mutex;
ComfyInstallState g_install_state;

// Media pull state
struct MediaPullState {
    bool running = false;
    std::string state = "idle"; // idle | running | done | error
    std::string source;
    std::string target_type;
    std::string filename;
    int progress = 0;
    uint64_t downloaded = 0;
    uint64_t total = 0;
    std::string message;
    std::string path;
    std::string error;
};
std::mutex g_pull_mutex;
MediaPullState g_pull_state;

void set_install_progress(int pct, const std::string& msg) {
    std::lock_guard<std::mutex> lk(g_install_mutex);
    g_install_state.progress = std::clamp(pct, 0, 100);
    g_install_state.message = msg;
}

void merge_directory_contents(const fs::path& src, const fs::path& dst, std::error_code& ec) {
    fs::create_directories(dst, ec);
    if (ec) return;
    for (const auto& entry : fs::directory_iterator(src, ec)) {
        if (ec) break;
        fs::path target = dst / entry.path().filename();
        if (entry.is_directory(ec)) {
            merge_directory_contents(entry.path(), target, ec);
        } else {
            fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing, ec);
        }
    }
}

void run_comfy_install_worker() {
    auto fail = [](const std::string& err) {
        config::log_error("comfy", err);
        std::lock_guard<std::mutex> lk(g_install_mutex);
        g_install_state.installing = false;
        g_install_state.state = "error";
        g_install_state.progress = 0;
        g_install_state.message = "ComfyUI install failed";
        g_install_state.error = err;
    };

    // 1. Ensure Embedded Python + pip is ready
    auto py = embedded_python::status();
    if (!py.installed || !py.pip_ready) {
        set_install_progress(10, "Installing Embedded Python 3.11.9 runtime...");
        std::string py_err;
        if (!embedded_python::start_install(true, &py_err)) {
            fail("Embedded Python installation failed: " + py_err);
            return;
        }
    }

    // 2. Download ComfyUI archive from GitHub
    const fs::path comfy_root = config::comfy_dir();
    std::error_code ec;
    fs::create_directories(comfy_root, ec);
    if (ec) {
        fail("Failed to create ComfyUI directory: " + ec.message());
        return;
    }

    fs::path zip_path = comfy_root.parent_path() / "ComfyUI-master.zip";
    fs::path staging = comfy_root.parent_path() / "ComfyUI-extract-tmp";
    fs::remove_all(staging, ec);
    fs::remove(zip_path, ec);

    set_install_progress(25, "Downloading ComfyUI from GitHub...");
    config::log_info("comfy", std::string("Downloading ComfyUI from ") + kComfyZipUrl);
    std::string dl_err;
    bool dl_ok = net::download_file(
        kComfyZipUrl,
        zip_path,
        {},
        [](uint64_t downloaded, uint64_t total, const std::string&) {
            int pct = 25;
            if (total > 0) {
                pct = 25 + static_cast<int>((downloaded * 25ULL) / total);
                pct = std::clamp(pct, 25, 50);
            }
            set_install_progress(pct, "Downloading ComfyUI (" + format_bytes(downloaded) + ")...");
        },
        &dl_err);
    if (!dl_ok) {
        fail("Failed to download ComfyUI archive: " + dl_err);
        return;
    }

    // 3. Extract archive
    set_install_progress(55, "Extracting ComfyUI archive...");
    std::string ex_out;
#ifdef _WIN32
    std::string ps_cmd = "Expand-Archive -LiteralPath '" +
                         escape_ps_single_quoted(path_to_utf8(zip_path)) +
                         "' -DestinationPath '" +
                         escape_ps_single_quoted(path_to_utf8(staging)) +
                         "' -Force";
    int rc = run_powershell(ps_cmd, comfy_root.parent_path(), &ex_out);
#else
    fs::create_directories(staging, ec);
    int rc = run_cmd_posix(
        {"unzip", "-o", "-q", path_to_utf8(zip_path), "-d", path_to_utf8(staging)},
        comfy_root.parent_path(),
        &ex_out);
#endif
    fs::remove(zip_path, ec);
    if (rc != 0) {
        fs::remove_all(staging, ec);
        fail("Failed to extract ComfyUI archive (exit " + std::to_string(rc) + "): " + ex_out);
        return;
    }

    // Locate extracted ComfyUI-master folder
    fs::path extracted_src = staging / "ComfyUI-master";
    if (!fs::is_directory(extracted_src, ec)) {
        // Fallback: pick first directory inside staging
        for (const auto& entry : fs::directory_iterator(staging, ec)) {
            if (entry.is_directory(ec)) {
                extracted_src = entry.path();
                break;
            }
        }
    }
    if (!fs::is_regular_file(extracted_src / "main.py", ec)) {
        fs::remove_all(staging, ec);
        fail("Extracted ComfyUI archive did not contain main.py");
        return;
    }

    set_install_progress(65, "Copying ComfyUI files into " + path_to_utf8(comfy_root) + "...");
    ec.clear();
    merge_directory_contents(extracted_src, comfy_root, ec);
    fs::remove_all(staging, ec);
    if (!fs::is_regular_file(comfy_root / "main.py", ec)) {
        fail("Failed to install ComfyUI files into " + path_to_utf8(comfy_root));
        return;
    }

    // Ensure standard model directories exist
    for (const char* sub : {"checkpoints", "loras", "vae", "diffusion_models",
                            "text_encoders", "upscale_models", "controlnet", "audio_encoders"}) {
        fs::create_directories(comfy_root / "models" / sub, ec);
    }

    // 4. Install ComfyUI requirements via embedded Python pip
    fs::path req_file = comfy_root / "requirements.txt";
    if (fs::is_regular_file(req_file, ec)) {
        set_install_progress(75, "Installing ComfyUI Python dependencies via pip...");
        config::log_info("comfy", "Installing ComfyUI requirements.txt via embedded Python pip");
        std::string pip_err;
        if (!embedded_python::pip_install({"-r", path_to_utf8(req_file)}, &pip_err)) {
            fail("ComfyUI pip install failed: " + pip_err);
            return;
        }
    }

    config::log_info("comfy", "ComfyUI installed cleanly at " + path_to_utf8(comfy_root));
    {
        std::lock_guard<std::mutex> lk(g_install_mutex);
        g_install_state.installing = false;
        g_install_state.state = "done";
        g_install_state.progress = 100;
        g_install_state.message = "ComfyUI installed and ready.";
        g_install_state.error.clear();
    }
}

bool is_comfy_process_alive_locked() {
#ifdef _WIN32
    if (g_comfy_process == nullptr) return false;
    DWORD exit_code = 0;
    if (!GetExitCodeProcess(g_comfy_process, &exit_code) || exit_code != STILL_ACTIVE) {
        CloseHandle(g_comfy_process);
        g_comfy_process = nullptr;
        g_comfy_pid = 0;
        return false;
    }
    return true;
#else
    if (g_comfy_pid <= 0) return false;
    int st = 0;
    pid_t w = 0;
    do {
        w = ::waitpid(g_comfy_pid, &st, WNOHANG);
    } while (w < 0 && errno == EINTR);
    if (w == g_comfy_pid || (w < 0 && errno == ECHILD)) {
        g_comfy_pid = 0;
        return false;
    }
    if (w == 0) {
        return true;
    }
    if (::kill(g_comfy_pid, 0) == 0 || errno == EPERM) {
        return true;
    }
    g_comfy_pid = 0;
    return false;
#endif
}

std::string get_query_param(const std::string& url, const std::string& key) {
    size_t qpos = url.find('?');
    if (qpos == std::string::npos) return {};
    std::string qs = url.substr(qpos + 1);
    size_t hpos = qs.find('#');
    if (hpos != std::string::npos) qs = qs.substr(0, hpos);

    size_t start = 0;
    while (start < qs.size()) {
        size_t amp = qs.find('&', start);
        std::string pair = (amp == std::string::npos) ? qs.substr(start) : qs.substr(start, amp - start);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            if (pair.substr(0, eq) == key) {
                return pair.substr(eq + 1);
            }
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    return {};
}

std::string encode_url_path(const std::string& path) {
    std::string out;
    std::string seg;
    auto flush_seg = [&]() {
        if (!seg.empty()) {
            out += net::url_encode(seg);
            seg.clear();
        }
    };
    for (char c : path) {
        if (c == '/') {
            flush_seg();
            out.push_back('/');
        } else {
            seg.push_back(c);
        }
    }
    flush_seg();
    return out;
}

struct ResolvedMedia {
    std::string url;
    std::string filename;
    std::string folder;
    uint64_t expected_size = 0;
    std::map<std::string, std::string> headers;
};

bool resolve_media_download(const std::string& raw_source,
                            const std::string& target_type,
                            const std::string& api_key_override,
                            ResolvedMedia& out,
                            std::string& err_out) {
    std::string src = trim(raw_source);
    if (src.empty()) {
        err_out = "Download source is required";
        return false;
    }

    json cfg = config::load_config();
    std::string civitai_key = trim(api_key_override);
    if (civitai_key.empty()) {
        civitai_key = trim(config::get_string(cfg, "civitai_api_key"));
    }
    std::string hf_token = trim(config::get_string(cfg, "hf_token"));
    if (hf_token.empty()) {
        hf_token = trim(config::get_string(cfg, "huggingface_token"));
    }

    out.folder = normalize_target_folder(target_type);
    std::string src_lower = to_lower(src);

    // 1. Civitai: civitai:<id> or https://civitai.com/models/<id>
    std::regex civ_re(R"(^(?:civitai:|https?://(?:www\.)?civitai\.com/models/)(\d+))",
                      std::regex::icase);
    std::regex civ_dl_re(R"(^https?://(?:www\.)?civitai\.com/api/download/models/(\d+))",
                         std::regex::icase);
    std::smatch m;

    if (std::regex_search(src, m, civ_re)) {
        std::string model_id = m[1].str();
        std::string want_ver = get_query_param(src, "modelVersionId");
        std::map<std::string, std::string> hdrs;
        if (!civitai_key.empty()) {
            hdrs["Authorization"] = "Bearer " + civitai_key;
        }
        auto resp = net::http_get("https://civitai.com/api/v1/models/" + model_id, hdrs, 30000);
        if (!resp.ok()) {
            err_out = "Civitai API lookup failed (HTTP " + std::to_string(resp.status) + "): " + resp.error;
            return false;
        }
        json data = json::parse(resp.body, nullptr, false);
        if (!data.is_object() || !data.contains("modelVersions") || !data["modelVersions"].is_array() ||
            data["modelVersions"].empty()) {
            err_out = "Civitai model " + model_id + " has no downloadable versions";
            return false;
        }

        const json* ver = &data["modelVersions"][0];
        if (!want_ver.empty()) {
            for (const auto& v : data["modelVersions"]) {
                if (v.is_object() && v.contains("id")) {
                    std::string vid = v["id"].is_string()
                                          ? v["id"].get<std::string>()
                                          : std::to_string(v["id"].get<int64_t>());
                    if (vid == want_ver) {
                        ver = &v;
                        break;
                    }
                }
            }
        }

        if (!ver->contains("files") || !(*ver)["files"].is_array() || (*ver)["files"].empty()) {
            err_out = "Civitai version has no downloadable files";
            return false;
        }
        const json* primary = &(*ver)["files"][0];
        for (const auto& f : (*ver)["files"]) {
            if (f.is_object() && f.value("primary", false)) {
                primary = &f;
                break;
            }
        }

        std::string dl_url = primary->value("downloadUrl", "");
        if (dl_url.empty()) {
            dl_url = ver->value("downloadUrl", "");
        }
        if (dl_url.empty()) {
            err_out = "Civitai API returned empty download URL";
            return false;
        }
        if (!civitai_key.empty() && dl_url.find("token=") == std::string::npos) {
            dl_url += (dl_url.find('?') == std::string::npos ? "?token=" : "&token=") +
                      net::url_encode(civitai_key);
        }

        std::string fname = primary->value("name", "");
        if (fname.empty()) {
            fname = "civitai_" + model_id + ".safetensors";
        }
        double size_kb = primary->value("sizeKB", 0.0);

        out.url = dl_url;
        out.filename = sanitize_filename(fname);
        out.expected_size = size_kb > 0.0 ? static_cast<uint64_t>(size_kb * 1024.0) : 0;
        out.headers = hdrs;
        return true;
    }

    if (std::regex_search(src, m, civ_dl_re)) {
        std::string dl_url = src;
        if (!civitai_key.empty() && dl_url.find("token=") == std::string::npos) {
            dl_url += (dl_url.find('?') == std::string::npos ? "?token=" : "&token=") +
                      net::url_encode(civitai_key);
        }
        out.url = dl_url;
        out.filename = sanitize_filename("civitai_" + m[1].str() + ".safetensors");
        if (!civitai_key.empty()) {
            out.headers["Authorization"] = "Bearer " + civitai_key;
        }
        return true;
    }

    // 2. Hugging Face shorthand: hf:owner/repo:path/to/file.safetensors
    if (src_lower.rfind("hf:", 0) == 0) {
        std::string rest = src.substr(3);
        size_t colon = rest.find(':');
        if (colon == std::string::npos || colon == 0 || colon + 1 >= rest.size()) {
            err_out = "Invalid Hugging Face spec. Expected hf:owner/repo:path/to/file.safetensors";
            return false;
        }
        std::string repo = trim(rest.substr(0, colon));
        std::string fpath = trim(rest.substr(colon + 1));
        while (!fpath.empty() && fpath.front() == '/') fpath.erase(fpath.begin());

        out.url = "https://huggingface.co/" + repo + "/resolve/main/" + encode_url_path(fpath);
        out.filename = sanitize_filename(fpath);
        if (!hf_token.empty()) {
            out.headers["Authorization"] = "Bearer " + hf_token;
        }
        return true;
    }

    // 3. Direct HTTP(S) URL
    if (src_lower.rfind("https://", 0) == 0 || src_lower.rfind("http://", 0) == 0) {
        std::string dl_url = src;
        if (src_lower.find("huggingface.co/") != std::string::npos) {
            size_t blob_pos = dl_url.find("/blob/");
            if (blob_pos != std::string::npos) {
                dl_url.replace(blob_pos, 6, "/resolve/");
            }
            if (!hf_token.empty()) {
                out.headers["Authorization"] = "Bearer " + hf_token;
            }
        }
        out.url = dl_url;
        out.filename = sanitize_filename(dl_url);
        return true;
    }

    err_out = "Unsupported media source. Use civitai:<id>, hf:owner/repo:path, or https:// URL";
    return false;
}

std::string strip_yaml_quotes(std::string s) {
    s = trim(s);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

std::map<std::string, std::vector<fs::path>> parse_extra_model_paths() {
    std::map<std::string, std::vector<fs::path>> out;
    std::vector<fs::path> yaml_roots = {
        find_comfy_root(),
        config::comfy_dir(),
        config::comfy_dir() / "ComfyUI",
        config::data_dir() / "engines" / "ComfyUI_windows_portable" / "ComfyUI",
        config::data_dir() / "engines" / "ComfyUI",
    };
    std::set<std::string> seen_yml;
    std::error_code ec;

    for (const auto& yr : yaml_roots) {
        if (yr.empty()) continue;
        fs::path yml = yr / "extra_model_paths.yaml";
        if (!fs::is_regular_file(yml, ec)) continue;
        fs::path canon_yml = fs::weakly_canonical(yml, ec);
        if (ec) canon_yml = yml;
        if (!seen_yml.insert(to_lower(path_to_utf8(canon_yml))).second) continue;

        std::ifstream yfs(yml);
        if (!yfs) continue;

        struct Section {
            std::string base;
            std::vector<std::pair<std::string, std::string>> items;
        };
        std::vector<Section> sections;
        Section* cur = nullptr;
        std::string block_key;
        size_t block_indent = 0;

        std::string raw;
        while (std::getline(yfs, raw)) {
            if (!raw.empty() && raw.back() == '\r') raw.pop_back();
            std::string t = trim(raw);
            if (t.empty() || t[0] == '#') continue;

            size_t ind = 0;
            while (ind < raw.size() && (raw[ind] == ' ' || raw[ind] == '\t')) {
                ind += (raw[ind] == '\t') ? 4 : 1;
            }
            if (ind == 0) {
                sections.push_back(Section{});
                cur = &sections.back();
                block_key.clear();
                continue;
            }
            if (!cur) continue;
            if (!block_key.empty() && ind > block_indent) {
                std::string val = strip_yaml_quotes(t);
                if (!val.empty()) {
                    cur->items.emplace_back(block_key, val);
                }
                continue;
            }
            block_key.clear();

            size_t col = t.find(": ");
            std::string k, v;
            if (col != std::string::npos) {
                k = to_lower(trim(t.substr(0, col)));
                v = strip_yaml_quotes(t.substr(col + 2));
            } else {
                size_t rcol = t.rfind(':');
                if (rcol == std::string::npos) continue;
                k = to_lower(trim(t.substr(0, rcol)));
                v = strip_yaml_quotes(t.substr(rcol + 1));
            }
            if (k.empty() || k == "is_default") continue;
            if (k == "base_path") {
                cur->base = v;
            } else if (v == "|" || v == ">") {
                block_key = k;
                block_indent = ind;
            } else if (!v.empty()) {
                cur->items.emplace_back(k, v);
            }
        }

        for (const auto& sec : sections) {
            fs::path base_p = sec.base.empty() ? fs::path{} : utf8_to_path(sec.base);
            for (const auto& [k, v] : sec.items) {
                fs::path vp = utf8_to_path(v);
                if (vp.is_relative() && !base_p.empty()) {
                    vp = base_p / vp;
                }
                out[k].push_back(vp);
            }
        }
    }
    return out;
}

std::vector<fs::path> model_dirs_for_sub(const std::string& sub) {
    std::vector<fs::path> raw_dirs;
    fs::path root = find_comfy_root();
    raw_dirs.push_back(root / "models" / sub);
    raw_dirs.push_back(config::comfy_dir() / "models" / sub);
    raw_dirs.push_back(config::data_dir() / "engines" / "ComfyUI_windows_portable" / "ComfyUI" / "models" / sub);
    raw_dirs.push_back(config::data_dir() / "engines" / "ComfyUI" / "models" / sub);

    auto extra = parse_extra_model_paths();
    auto it = extra.find(to_lower(sub));
    if (it != extra.end()) {
        for (const auto& p : it->second) raw_dirs.push_back(p);
    }

    json cfg = config::load_config();
    std::string custom_dir = trim(config::get_string(cfg, "comfy_models_dir"));
    if (!custom_dir.empty()) {
        fs::path cp = utf8_to_path(custom_dir);
        raw_dirs.push_back(cp / sub);
        if (sub == "checkpoints") raw_dirs.push_back(cp);
    }

    std::vector<fs::path> out;
    std::set<std::string> seen;
    std::error_code ec;
    for (const auto& d : raw_dirs) {
        if (d.empty() || !fs::is_directory(d, ec)) continue;
        fs::path cd = fs::weakly_canonical(d, ec);
        if (ec) cd = d;
        std::string key = to_lower(path_to_utf8(cd));
        if (seen.insert(key).second) {
            out.push_back(cd);
        }
    }
    return out;
}

std::string comfy_rel_path(const fs::path& root, const fs::path& file) {
    std::error_code ec;
    fs::path rel = fs::relative(file, root, ec);
    std::string s = ec ? path_to_utf8(file.filename()) : path_to_utf8(rel);
#ifdef _WIN32
    std::replace(s.begin(), s.end(), '/', '\\');
#else
    std::replace(s.begin(), s.end(), '\\', '/');
#endif
    return s;
}

bool read_safetensors_header(const fs::path& p, json& out_hdr) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return false;
    uint8_t len_buf[8] = {};
    ifs.read(reinterpret_cast<char*>(len_buf), 8);
    if (ifs.gcount() != 8) return false;
    uint64_t n = 0;
    for (int i = 0; i < 8; ++i) {
        n |= (static_cast<uint64_t>(len_buf[i]) << (i * 8));
    }
    if (n == 0 || n > 64ULL * 1024ULL * 1024ULL) return false;
    std::string buf(static_cast<size_t>(n), '\0');
    ifs.read(buf.data(), static_cast<std::streamsize>(n));
    if (static_cast<uint64_t>(ifs.gcount()) != n) return false;
    out_hdr = json::parse(buf, nullptr, false);
    return out_hdr.is_object();
}

std::string detect_media_family(const fs::path& p, uint64_t size_bytes) {
    const std::string fname_lower = to_lower(path_to_utf8(p.filename()));
    const std::string ext_lower = to_lower(path_to_utf8(p.extension()));

    if (ext_lower == ".safetensors") {
        json hdr;
        if (read_safetensors_header(p, hdr)) {
            if (hdr.contains("__metadata__") && hdr["__metadata__"].is_object()) {
                const auto& meta = hdr["__metadata__"];
                if (meta.contains("yue2_format")) return "yue2";
                if (meta.contains("source") && meta["source"].is_string() &&
                    to_lower(meta["source"].get<std::string>()).find("yue2") != std::string::npos) {
                    return "yue2";
                }
            }
            auto has_key_substr = [&](const char* needle) -> bool {
                for (auto it = hdr.begin(); it != hdr.end(); ++it) {
                    if (it.key() == "__metadata__") continue;
                    if (it.key().find(needle) != std::string::npos) return true;
                }
                return false;
            };
            if (has_key_substr("vae.decoder.layers.") &&
                (has_key_substr("text_encoders.") || fname_lower.find("yue2") != std::string::npos)) {
                return "yue2";
            }
            const bool name_ace = fname_lower.find("acestep") != std::string::npos ||
                                  fname_lower.find("ace_step") != std::string::npos ||
                                  fname_lower.find("ace-step") != std::string::npos;
            if (has_key_substr("genre_embedder.weight") ||
                has_key_substr("lyric_encoder.layers.") ||
                (name_ace && has_key_substr("decoder.layers."))) {
                return "acestep";
            }
            if (has_key_substr("adaln_single.emb.timestep_embedder.") ||
                (has_key_substr("caption_projection.") &&
                 has_key_substr("transformer_blocks.") &&
                 has_key_substr("patchify_proj."))) {
                return "ltxv";
            }
            if (has_key_substr("patch_embedding") && has_key_substr("cross_attn")) {
                bool is_5b = (fname_lower.find("5b") != std::string::npos);
                for (auto it = hdr.begin(); it != hdr.end(); ++it) {
                    const std::string& k = it.key();
                    const std::string suf = "patch_embedding.weight";
                    if (k.size() >= suf.size() &&
                        k.compare(k.size() - suf.size(), suf.size(), suf) == 0 &&
                        it.value().is_object() && it.value().contains("shape") &&
                        it.value()["shape"].is_array() && it.value()["shape"].size() > 1 &&
                        it.value()["shape"][1].is_number_integer() &&
                        it.value()["shape"][1].get<int64_t>() == 48) {
                        is_5b = true;
                        break;
                    }
                }
                return is_5b ? "wan5b" : "wan14b";
            }
            if (has_key_substr("double_blocks.") && has_key_substr("single_blocks.")) {
                return "flux";
            }
            if (has_key_substr("joint_blocks.")) {
                return "sd3";
            }
            if (has_key_substr("conditioner.embedders.1")) {
                return "sdxl";
            }
            if (has_key_substr("cond_stage_model.") || has_key_substr("model.diffusion_model.input_blocks")) {
                return "sd15";
            }
        }
    }

    if (fname_lower.find("yue2") != std::string::npos) return "yue2";
    if (fname_lower.find("acestep") != std::string::npos ||
        fname_lower.find("ace_step") != std::string::npos ||
        fname_lower.find("ace-step") != std::string::npos) {
        return "acestep";
    }
    if (fname_lower.find("ltx") != std::string::npos) return "ltxv";
    if (fname_lower.find("wan") != std::string::npos) {
        return (fname_lower.find("5b") != std::string::npos) ? "wan5b" : "wan14b";
    }
    std::string sd_fam = classify_sd_family(fname_lower, size_bytes);
    if (sd_fam == "illustrious" || sd_fam == "sd10") {
        return (sd_fam == "illustrious") ? "sdxl" : "sd15";
    }
    return sd_fam;
}

std::string kind_for_family(const std::string& fam) {
    if (fam == "yue2" || fam == "acestep") return "music";
    if (fam == "wan5b" || fam == "wan14b" || fam == "ltxv") return "video";
    return "image";
}

bool is_media_model_ext(const std::string& ext_lower) {
    return ext_lower == ".safetensors" || ext_lower == ".ckpt" || ext_lower == ".pt" || ext_lower == ".gguf";
}

std::vector<std::pair<fs::path, fs::path>> walk_model_sub(const std::string& sub,
                                                          const std::vector<std::string>& allowed_exts) {
    std::vector<std::pair<fs::path, fs::path>> out;
    std::set<std::string> seen_rel;
    std::error_code ec;
    auto dirs = model_dirs_for_sub(sub);
    auto it_opts = fs::directory_options::skip_permission_denied;

    for (const auto& d : dirs) {
        std::vector<fs::path> files_in_dir;
        for (fs::recursive_directory_iterator it(d, it_opts, ec), end; it != end && !ec; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            fs::path p = it->path();
            std::string fn = path_to_utf8(p.filename());
            if (fn.empty() || fn[0] == '.') continue;
            std::string ext = to_lower(path_to_utf8(p.extension()));
            if (std::find(allowed_exts.begin(), allowed_exts.end(), ext) == allowed_exts.end()) continue;
            files_in_dir.push_back(p);
        }
        std::sort(files_in_dir.begin(), files_in_dir.end());
        for (const auto& f : files_in_dir) {
            std::string rel = comfy_rel_path(d, f);
            if (seen_rel.insert(to_lower(rel)).second) {
                out.emplace_back(d, f);
            }
        }
    }
    return out;
}

std::string pick_aux_model(const std::string& sub,
                           const std::vector<std::string>& needles,
                           const std::vector<std::string>& exts = {".safetensors", ".ckpt", ".pt", ".gguf"}) {
    auto found = walk_model_sub(sub, exts);
    for (const auto& needle : needles) {
        std::string nl = to_lower(needle);
        for (const auto& [root, f] : found) {
            std::string fn = to_lower(path_to_utf8(f.filename()));
            if (nl.empty() || fn.find(nl) != std::string::npos) {
                return comfy_rel_path(root, f);
            }
        }
    }
    return {};
}

std::string detect_lora_family(const fs::path& p) {
    if (to_lower(path_to_utf8(p.extension())) != ".safetensors") return "image";
    json hdr;
    if (!read_safetensors_header(p, hdr)) return "image";
    bool unet_style = false;
    bool ltx_style = false;
    bool has_cross = false;
    bool has_blocks = false;
    bool wan_5b = false;

    for (auto it = hdr.begin(); it != hdr.end(); ++it) {
        const std::string& k = it.key();
        if (k == "__metadata__") continue;
        if (k.find("input_blocks") != std::string::npos ||
            k.find("down_blocks") != std::string::npos ||
            k.find("lora_unet") != std::string::npos ||
            k.find("lora_te") != std::string::npos ||
            k.find("double_blocks") != std::string::npos) {
            unet_style = true;
            break;
        }
        if (k.find("adaln_single") != std::string::npos ||
            (k.find("transformer_blocks.") != std::string::npos && k.find("attn2.") != std::string::npos)) {
            ltx_style = true;
        }
        if (k.find("cross_attn") != std::string::npos) {
            has_cross = true;
            if ((k.find("lora_B.weight") != std::string::npos || k.find("lora_up.weight") != std::string::npos) &&
                it.value().is_object() && it.value().contains("shape") &&
                it.value()["shape"].is_array() && !it.value()["shape"].empty() &&
                it.value()["shape"][0].is_number_integer() &&
                it.value()["shape"][0].get<int64_t>() == 3072) {
                wan_5b = true;
            }
        }
        if (k.find("blocks.") != std::string::npos) has_blocks = true;
    }
    if (unet_style) return "image";
    if (ltx_style) return "ltxv";
    if (has_cross && has_blocks) return wan_5b ? "wan5b" : "wan14b";
    return "image";
}

std::vector<std::string> list_loras_for_family(const std::string& family = "") {
    std::vector<std::string> out;
    const bool want_video = (family == "wan5b" || family == "wan14b" || family == "ltxv");
    for (const auto& [root, f] : walk_model_sub("loras", {".safetensors", ".ckpt", ".pt", ".gguf"})) {
        if (!family.empty()) {
            std::string lf = detect_lora_family(f);
            if ((want_video && lf != family) || (!want_video && lf != "image")) continue;
        }
        out.push_back(comfy_rel_path(root, f));
    }
    return out;
}

bool comfy_http_alive() {
    if (!probe_localhost_port(kComfyPort, 200)) return false;
    auto resp = net::http_get("http://127.0.0.1:" + std::to_string(kComfyPort) + "/system_stats", {}, 2500);
    return resp.ok();
}

double unix_now_sec_f() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count() / 1000.0;
}

std::string urlsafe_b64_encode(const std::string& in) {
    static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= in.size()) {
        uint32_t v = (static_cast<uint32_t>(static_cast<uint8_t>(in[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<uint8_t>(in[i + 1])) << 8) |
                     static_cast<uint32_t>(static_cast<uint8_t>(in[i + 2]));
        out.push_back(kTab[(v >> 18) & 0x3F]);
        out.push_back(kTab[(v >> 12) & 0x3F]);
        out.push_back(kTab[(v >> 6) & 0x3F]);
        out.push_back(kTab[v & 0x3F]);
        i += 3;
    }
    size_t rem = in.size() - i;
    if (rem == 1) {
        uint32_t v = static_cast<uint32_t>(static_cast<uint8_t>(in[i])) << 16;
        out.push_back(kTab[(v >> 18) & 0x3F]);
        out.push_back(kTab[(v >> 12) & 0x3F]);
    } else if (rem == 2) {
        uint32_t v = (static_cast<uint32_t>(static_cast<uint8_t>(in[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<uint8_t>(in[i + 1])) << 8);
        out.push_back(kTab[(v >> 18) & 0x3F]);
        out.push_back(kTab[(v >> 12) & 0x3F]);
        out.push_back(kTab[(v >> 6) & 0x3F]);
    }
    return out;
}

bool urlsafe_b64_decode(const std::string& tok, std::string& out) {
    out.clear();
    if (tok.empty() || tok.size() > 1024) return false;
    auto val_of = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '-') return 62;
        if (c == '_') return 63;
        return -1;
    };
    uint32_t buf = 0;
    int bits = 0;
    for (char c : tok) {
        if (c == '=') break;
        int v = val_of(c);
        if (v < 0) return false;
        buf = (buf << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    return true;
}

std::string mime_for_media_path(const fs::path& p, bool audio_webm = false) {
    std::string ext = to_lower(path_to_utf8(p.extension()));
    if (ext == ".webm") return audio_webm ? "audio/webm" : "video/webm";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".webp") return "image/webp";
    if (ext == ".gif") return "image/gif";
    if (ext == ".mp4") return "video/mp4";
    if (ext == ".mkv") return "video/x-matroska";
    if (ext == ".mp3") return "audio/mpeg";
    if (ext == ".flac") return "audio/flac";
    if (ext == ".wav") return "audio/wav";
    if (ext == ".ogg") return "audio/ogg";
    if (ext == ".opus") return "audio/opus";
    if (ext == ".m4a") return "audio/mp4";
    return "application/octet-stream";
}

std::string gallery_kind_for_ext(const std::string& ext_lower) {
    if (ext_lower == ".png" || ext_lower == ".jpg" || ext_lower == ".jpeg" || ext_lower == ".webp") return "image";
    if (ext_lower == ".mp4" || ext_lower == ".webm" || ext_lower == ".mkv") return "video";
    if (ext_lower == ".mp3" || ext_lower == ".flac" || ext_lower == ".wav" || ext_lower == ".ogg" || ext_lower == ".opus") return "music";
    return {};
}

std::vector<std::pair<std::string, fs::path>> gallery_roots() {
    std::vector<std::pair<std::string, fs::path>> candidates = {
        {"outputs", config::data_dir() / "outputs"},
        {"comfy", find_comfy_root() / "output"},
    };
    std::vector<std::pair<std::string, fs::path>> roots;
    std::set<std::string> seen;
    std::error_code ec;
    for (const auto& [k, p] : candidates) {
        if (!fs::is_directory(p, ec)) continue;
        fs::path rp = fs::weakly_canonical(p, ec);
        if (ec) rp = p;
        if (seen.insert(to_lower(path_to_utf8(rp))).second) {
            roots.emplace_back(k, rp);
        }
    }
    return roots;
}

std::mutex g_prompts_mutex;

fs::path prompts_store_path() {
    std::error_code ec;
    fs::create_directories(config::data_dir(), ec);
    return config::data_dir() / "prompts.json";
}

json load_prompts_unlocked() {
    json store = {
        {"saved", json::array()},
        {"last", {{"image", nullptr}, {"video", nullptr}, {"music", nullptr}}}
    };
    fs::path p = prompts_store_path();
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return store;
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs) return store;
    json raw = json::parse(ifs, nullptr, false);
    if (!raw.is_object()) return store;
    if (raw.contains("saved") && raw["saved"].is_array()) {
        for (const auto& it : raw["saved"]) {
            if (it.is_object()) store["saved"].push_back(it);
        }
    }
    if (raw.contains("last") && raw["last"].is_object()) {
        for (const char* k : {"image", "video", "music"}) {
            if (raw["last"].contains(k) && raw["last"][k].is_object()) {
                store["last"][k] = raw["last"][k];
            }
        }
    }
    return store;
}

void save_prompts_unlocked(const json& store) {
    fs::path p = prompts_store_path();
    fs::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return;
        ofs << store.dump(2);
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(p, ec);
        ec.clear();
        fs::rename(tmp, p, ec);
    }
}

void record_last_prompt(const std::string& kind,
                        const std::string& prompt,
                        const std::string& negative,
                        const std::string& lyrics,
                        const std::string& model,
                        const json& params) {
    std::string k = (kind == "video" || kind == "music") ? kind : "image";
    std::lock_guard<std::mutex> lk(g_prompts_mutex);
    json store = load_prompts_unlocked();
    store["last"][k] = json{
        {"kind", k},
        {"prompt", prompt},
        {"negative", negative},
        {"lyrics", lyrics},
        {"model", model},
        {"params", params.is_object() ? params : json::object()},
        {"updated", unix_now_sec_f()}
    };
    save_prompts_unlocked(store);
}

struct MediaJobRecord {
    std::string id;
    std::string type = "image";
    std::string model;
    std::string prompt;
    std::string negative;
    std::string lyrics;
    json params = json::object();
    std::string status = "queued"; // queued | running | done | error
    int progress = 0;
    std::string step = "Queued";
    std::string error;
    std::string warning;
    double created = 0.0;
    double started_at = 0.0;
    double finished_at = 0.0;
    std::vector<fs::path> files;
};

std::mutex g_jobs_mutex;
std::mutex g_media_run_mutex;
std::map<std::string, MediaJobRecord> g_media_jobs;

json public_job_json(const MediaJobRecord& j) {
    json files_arr = json::array();
    for (size_t i = 0; i < j.files.size(); ++i) {
        files_arr.push_back(json{
            {"index", static_cast<int>(i)},
            {"name", path_to_utf8(j.files[i].filename())},
            {"url", "/api/media/jobs/" + j.id + "/files/" + std::to_string(i)},
        });
    }
    double now = unix_now_sec_f();
    double base = j.started_at > 0.0 ? j.started_at : j.created;
    double end_t = j.finished_at > 0.0 ? j.finished_at : now;
    double elapsed = base > 0.0 ? std::round(std::max(0.0, end_t - base) * 10.0) / 10.0 : 0.0;

    json eta_sec = nullptr;
    std::string eta_txt;
    if (j.status == "running" && j.started_at > 0.0 && j.progress > 3 && j.progress < 100 && elapsed >= 1.0) {
        double rem = elapsed * (100.0 - j.progress) / static_cast<double>(j.progress);
        int rsec = std::max(1, static_cast<int>(std::round(rem)));
        eta_sec = rsec;
        if (rsec < 60) eta_txt = "~" + std::to_string(rsec) + "s";
        else eta_txt = "~" + std::to_string(rsec / 60) + "m " + std::to_string(rsec % 60) + "s";
    }

    return json{
        {"id", j.id},
        {"type", j.type},
        {"model", j.model},
        {"prompt", j.prompt},
        {"negative", j.negative},
        {"lyrics", j.lyrics},
        {"params", j.params},
        {"status", j.status},
        {"progress", j.progress},
        {"step", j.step},
        {"error", j.error.empty() ? json(nullptr) : json(j.error)},
        {"warning", j.warning.empty() ? json(nullptr) : json(j.warning)},
        {"files", files_arr},
        {"created", j.created},
        {"started_at", j.started_at > 0.0 ? json(j.started_at) : json(nullptr)},
        {"finished_at", j.finished_at > 0.0 ? json(j.finished_at) : json(nullptr)},
        {"elapsed_seconds", elapsed},
        {"eta_seconds", eta_sec},
        {"eta_text", eta_txt},
    };
}

struct FamilyDefaults {
    int w;
    int h;
    int steps;
    double cfg;
    const char* sampler;
    const char* scheduler;
};

FamilyDefaults defaults_for_family(const std::string& fam) {
    if (fam == "sd15") return {512, 768, 28, 7.0, "dpmpp_2m", "karras"};
    if (fam == "sd3") return {1024, 1024, 28, 4.5, "euler", "sgm_uniform"};
    if (fam == "flux") return {896, 1152, 24, 1.0, "euler", "simple"};
    if (fam == "wan5b") return {1280, 704, 20, 5.0, "uni_pc", "simple"};
    if (fam == "wan14b") return {832, 480, 20, 3.5, "uni_pc", "simple"};
    if (fam == "ltxv") return {768, 512, 25, 3.0, "euler", "simple"};
    if (fam == "yue2") return {0, 0, 32, 1.0, "dpm_2", "sgm_uniform"};
    if (fam == "acestep") return {0, 0, 50, 5.0, "euler", "simple"};
    return {832, 1216, 28, 6.0, "euler_ancestral", "normal"}; // sdxl
}

std::pair<int, int> clamp_video_dims(int w, int h) {
    double fw = static_cast<double>(std::max(32, w));
    double fh = static_cast<double>(std::max(32, h));
    double short_s = std::min(fw, fh);
    double long_s = std::max(fw, fh);
    double scale = 1.0;
    if (short_s > 780.0) scale = std::min(scale, 780.0 / short_s);
    if (long_s * scale > 1376.0) scale = std::min(scale, 1376.0 / long_s);
    fw *= scale;
    fh *= scale;
    int rw = std::max(64, (static_cast<int>(fw) / 32) * 32);
    int rh = std::max(64, (static_cast<int>(fh) / 32) * 32);
    return {rw, rh};
}

std::pair<int, int> compute_aspect_size(const std::string& fam, const std::string& aspect) {
    auto def = defaults_for_family(fam);
    bool is_vid = (fam == "wan5b" || fam == "wan14b" || fam == "ltxv");
    std::string asp = trim(aspect);
    if (asp.empty() || to_lower(asp) == "auto") {
        return is_vid ? clamp_video_dims(def.w, def.h) : std::make_pair(def.w, def.h);
    }
    double r = 1.0;
    size_t col = asp.find(':');
    if (col != std::string::npos) {
        try {
            double a = std::stod(trim(asp.substr(0, col)));
            double b = std::stod(trim(asp.substr(col + 1)));
            if (a > 0.0 && b > 0.0) r = std::clamp(a / b, 0.25, 4.0);
        } catch (...) {}
    }
    int step = is_vid ? 32 : 64;
    double area = static_cast<double>(def.w) * static_cast<double>(def.h);
    int w = std::max(step, static_cast<int>(std::round(std::sqrt(area * r) / step)) * step);
    int h = std::max(step, static_cast<int>(std::round(std::sqrt(area / r) / step)) * step);
    return is_vid ? clamp_video_dims(w, h) : std::make_pair(w, h);
}

bool build_comfy_workflow(const SdCheckpointInfo& m,
                          const std::string& prompt,
                          const std::string& negative,
                          const std::string& lyrics,
                          const std::string& input_image_name,
                          const std::string& input_audio_name,
                          const std::vector<std::pair<std::string, double>>& loras,
                          const json& params,
                          const std::string& prefix,
                          json& wf_out,
                          std::string& err_out) {
    const std::string& fam = m.family;
    auto def = defaults_for_family(fam);

    auto get_int = [&](const char* k, int fallback) -> int {
        if (!params.is_object() || !params.contains(k)) return fallback;
        const auto& v = params[k];
        if (v.is_number_integer()) return v.get<int>();
        if (v.is_number()) return static_cast<int>(v.get<double>());
        if (v.is_string()) { try { return std::stoi(v.get<std::string>()); } catch (...) {} }
        return fallback;
    };
    auto get_dbl = [&](const char* k, double fallback) -> double {
        if (!params.is_object() || !params.contains(k)) return fallback;
        const auto& v = params[k];
        if (v.is_number()) return v.get<double>();
        if (v.is_string()) { try { return std::stod(v.get<std::string>()); } catch (...) {} }
        return fallback;
    };
    auto get_str = [&](const char* k, const std::string& fallback = "") -> std::string {
        if (!params.is_object() || !params.contains(k) || !params[k].is_string()) return fallback;
        return trim(params[k].get<std::string>());
    };

    std::string sampler = get_str("sampler");
    if (sampler.empty()) sampler = def.sampler;
    std::string sched = get_str("scheduler");
    if (sched.empty()) sched = def.scheduler;

    int64_t seed = -1;
    if (params.is_object() && params.contains("seed") && !params["seed"].is_null()) {
        if (params["seed"].is_number_integer()) seed = params["seed"].get<int64_t>();
        else if (params["seed"].is_string() && !params["seed"].get<std::string>().empty()) {
            try { seed = std::stoll(params["seed"].get<std::string>()); } catch (...) {}
        }
    }
    if (seed < 0) {
        std::random_device rd;
        seed = static_cast<int64_t>((static_cast<uint64_t>(rd()) << 16) ^ static_cast<uint64_t>(rd())) & 0xFFFFFFFFFFFFLL;
    }

    json g = json::object();
    int next_id = 1;
    auto add_node = [&](const std::string& cls, const json& inputs) -> std::string {
        std::string id = std::to_string(next_id++);
        g[id] = json{{"class_type", cls}, {"inputs", inputs}};
        return id;
    };
    auto ref = [](const std::string& id, int slot) -> json {
        return json::array({id, slot});
    };

    // Music workflows (ACE-Step / YuE2)
    if (fam == "acestep" || fam == "yue2") {
        std::string fmt = to_lower(get_str("audio_format", "mp3"));
        double duration = std::clamp(get_dbl("duration", 120.0), 5.0, 600.0);
        if (fam == "acestep") {
            std::string nl = to_lower(m.name + " " + m.file);
            bool is_15 = (nl.find("1.5") != std::string::npos || nl.find("1_5") != std::string::npos || nl.find("ace15") != std::string::npos);
            bool is_turbo = (nl.find("turbo") != std::string::npos);
            json mdl, clip_out, vae_out;
            if (m.dir == "checkpoints") {
                std::string ck = add_node("CheckpointLoaderSimple", {{"ckpt_name", m.file}});
                mdl = ref(ck, 0); clip_out = ref(ck, 1); vae_out = ref(ck, 2);
            } else if (is_15) {
                mdl = ref(add_node("UNETLoader", {{"unet_name", m.file}, {"weight_dtype", "default"}}), 0);
                std::string c1 = pick_aux_model("text_encoders", {"qwen_0.6b_ace", "qwen_0.6b"});
                if (c1.empty()) c1 = "qwen_0.6b_ace15.safetensors";
                std::string c2 = pick_aux_model("text_encoders", {"qwen_4b_ace", "qwen_4b"});
                if (c2.empty()) c2 = "qwen_4b_ace15.safetensors";
                clip_out = ref(add_node("DualCLIPLoader", {{"clip_name1", c1}, {"clip_name2", c2}, {"type", "ace"}}), 0);
                std::string vn = pick_aux_model("vae", {"ace_1.5_vae", "ace15", "ace"});
                if (vn.empty()) vn = "ace_1.5_vae.safetensors";
                vae_out = ref(add_node("VAELoader", {{"vae_name", vn}}), 0);
            } else {
                mdl = ref(add_node("UNETLoader", {{"unet_name", m.file}, {"weight_dtype", "default"}}), 0);
                std::string te = pick_aux_model("text_encoders", {"umt5", "ace"});
                if (te.empty()) te = "umt5_base.safetensors";
                clip_out = ref(add_node("CLIPLoader", {{"clip_name", te}, {"type", "ace"}, {"device", "default"}}), 0);
                std::string vn = pick_aux_model("vae", {"ace"});
                if (vn.empty()) vn = "ace_vae.safetensors";
                vae_out = ref(add_node("VAELoader", {{"vae_name", vn}}), 0);
            }
            json pos, neg, lat;
            int ace_steps = get_int("steps", is_15 && is_turbo ? 8 : def.steps);
            double ace_cfg = get_dbl("cfg", is_15 ? (is_turbo ? 1.0 : 3.0) : def.cfg);
            if (is_15) {
                mdl = ref(add_node("ModelSamplingAuraFlow", {{"model", mdl}, {"shift", 3.0}}), 0);
                pos = ref(add_node("TextEncodeAceStepAudio1.5", {
                    {"clip", clip_out}, {"tags", prompt}, {"lyrics", lyrics}, {"seed", seed},
                    {"bpm", std::clamp(get_int("bpm", 120), 10, 300)}, {"duration", duration},
                    {"timesignature", "4"}, {"language", "en"}, {"keyscale", "C major"},
                    {"generate_audio_codes", input_audio_name.empty()},
                    {"cfg_scale", get_dbl("cfg", 2.0)}, {"temperature", get_dbl("temperature", 0.85)},
                    {"top_p", get_dbl("top_p", 0.9)}, {"top_k", get_int("top_k", 0)}, {"min_p", 0.0}
                }), 0);
                if (!input_audio_name.empty()) {
                    std::string la = add_node("LoadAudio", {{"audio", input_audio_name}});
                    std::string ea = add_node("VAEEncodeAudio", {{"audio", ref(la, 0)}, {"vae", vae_out}});
                    pos = ref(add_node("ReferenceTimbreAudio", {{"conditioning", pos}, {"latent", ref(ea, 0)}}), 0);
                }
                neg = ref(add_node("ConditioningZeroOut", {{"conditioning", pos}}), 0);
                lat = ref(add_node("EmptyAceStep1.5LatentAudio", {{"seconds", duration}, {"batch_size", 1}}), 0);
            } else {
                pos = ref(add_node("TextEncodeAceStepAudio", {{"clip", clip_out}, {"tags", prompt}, {"lyrics", lyrics}, {"lyrics_strength", 1.0}}), 0);
                neg = ref(add_node("ConditioningZeroOut", {{"conditioning", pos}}), 0);
                lat = ref(add_node("EmptyAceStepLatentAudio", {{"seconds", duration}, {"batch_size", 1}}), 0);
            }
            std::string ks = add_node("KSampler", {
                {"model", mdl}, {"positive", pos}, {"negative", neg}, {"latent_image", lat},
                {"seed", seed}, {"steps", ace_steps}, {"cfg", ace_cfg},
                {"sampler_name", sampler}, {"scheduler", sched}, {"denoise", 1.0}
            });
            std::string dec = add_node("VAEDecodeAudio", {{"samples", ref(ks, 0)}, {"vae", vae_out}});
            if (fmt == "flac") add_node("SaveAudio", {{"audio", ref(dec, 0)}, {"filename_prefix", prefix + "/music"}});
            else add_node("SaveAudioMP3", {{"audio", ref(dec, 0)}, {"filename_prefix", prefix + "/music"}, {"quality", "320k"}});
            wf_out = std::move(g);
            return true;
        }

        // YuE2
        int ysteps = get_int("steps", def.steps);
        std::string ck = add_node("CheckpointLoaderSimple", {{"ckpt_name", m.file}});
        std::string plan = to_lower(get_str("planning", "full"));
        std::string abc_str = get_str("abc");
        json abc_in = abc_str;
        std::string music_mode = (plan == "melody") ? "melody" : "full";
        double cfg_sc = get_dbl("cfg", 1.0);
        if (!input_audio_name.empty() && abc_str.empty()) {
            std::string enc_name = pick_aux_model("audio_encoders", {"sheetsage2", "sheetsage"});
            if (enc_name.empty()) {
                err_out = "YuE2 music cover requires SheetSage2 in models/audio_encoders";
                return false;
            }
            std::string la = add_node("LoadAudio", {{"audio", input_audio_name}});
            std::string ae = add_node("AudioEncoderLoader", {{"audio_encoder_name", enc_name}});
            std::string ss = add_node("SheetSage2AudioToABC", {{"audio_encoder", ref(ae, 0)}, {"audio", ref(la, 0)}, {"mode", music_mode}});
            abc_in = ref(ss, 0);
        } else if (abc_str.empty() && plan != "off") {
            std::string abcn = add_node("YuE2GenerateABC", {
                {"clip", ref(ck, 1)}, {"style", prompt}, {"lyrics", lyrics}, {"seed", seed},
                {"mode", music_mode}, {"max_abc_tokens", 8192}, {"temperature", 0.7},
                {"top_p", 0.9}, {"top_k", 30}, {"repetition_penalty", 1.005}, {"penalty_window", 100}
            });
            abc_in = ref(abcn, 0);
        }
        std::string gen = add_node("YuE2GenerateMusic", {
            {"clip", ref(ck, 1)}, {"style", prompt}, {"lyrics", lyrics}, {"abc", abc_in},
            {"seed", seed}, {"mode", music_mode}, {"max_duration", std::clamp(duration, 8.0, 900.0)},
            {"temperature", get_dbl("temperature", 1.0)}, {"top_p", get_dbl("top_p", 0.95)},
            {"top_k", get_int("top_k", 100)}, {"repetition_penalty", get_dbl("repetition_penalty", 1.2)},
            {"cfg_scale", cfg_sc}
        });
        std::string neg = add_node("ConditioningZeroOut", {{"conditioning", ref(gen, 0)}});
        std::string lat = add_node("EmptyYuE2LatentAudio", {{"seconds", ref(gen, 1)}, {"batch_size", 1}});
        std::string ks = add_node("KSampler", {
            {"model", ref(ck, 0)}, {"positive", ref(gen, 0)}, {"negative", ref(neg, 0)}, {"latent_image", ref(lat, 0)},
            {"seed", seed}, {"steps", ysteps}, {"cfg", 1.0}, {"sampler_name", sampler}, {"scheduler", sched}, {"denoise", 1.0}
        });
        std::string dec = add_node("VAEDecodeAudio", {{"samples", ref(ks, 0)}, {"vae", ref(ck, 2)}});
        if (fmt == "flac") add_node("SaveAudio", {{"audio", ref(dec, 0)}, {"filename_prefix", prefix + "/music"}});
        else add_node("SaveAudioMP3", {{"audio", ref(dec, 0)}, {"filename_prefix", prefix + "/music"}, {"quality", "320k"}});
        wf_out = std::move(g);
        return true;
    }

    auto [auto_w, auto_h] = compute_aspect_size(fam, get_str("aspect", "auto"));
    int width = get_int("width", 0);
    int height = get_int("height", 0);
    if (width <= 0) width = auto_w;
    if (height <= 0) height = auto_h;
    int steps = get_int("steps", 0);
    if (steps <= 0) steps = def.steps;
    double cfg = get_dbl("cfg", 0.0);
    if (cfg <= 0.0) cfg = def.cfg;
    double denoise = std::clamp(get_dbl("denoise", 0.6), 0.01, 1.0);
    int upscale_to = get_int("upscale_to", 0);

    // Video workflows (LTXV / Wan 2.x)
    if (fam == "ltxv" || fam == "wan5b" || fam == "wan14b") {
        auto [cw, ch] = clamp_video_dims(width, height);
        width = cw; height = ch;
        if (fam == "ltxv") {
            std::string te = pick_aux_model("text_encoders", {"t5xxl", "t5", "gemma"});
            json mdl, clip_out, vae_out;
            if (m.dir == "checkpoints") {
                std::string ck = add_node("CheckpointLoaderSimple", {{"ckpt_name", m.file}});
                mdl = ref(ck, 0); vae_out = ref(ck, 2);
                clip_out = !te.empty()
                               ? ref(add_node("CLIPLoader", {{"clip_name", te}, {"type", "ltxv"}, {"device", "default"}}), 0)
                               : ref(ck, 1);
            } else {
                std::string vn = pick_aux_model("vae", {"ltxv", "ltx"});
                if (te.empty() || vn.empty()) {
                    err_out = "LTX-Video requires a T5 text encoder in models/text_encoders and an LTX VAE in models/vae";
                    return false;
                }
                mdl = ref(add_node("UNETLoader", {{"unet_name", m.file}, {"weight_dtype", "default"}}), 0);
                clip_out = ref(add_node("CLIPLoader", {{"clip_name", te}, {"type", "ltxv"}, {"device", "default"}}), 0);
                vae_out = ref(add_node("VAELoader", {{"vae_name", vn}}), 0);
            }
            for (const auto& [lname, lstr] : loras) {
                mdl = ref(add_node("LoraLoaderModelOnly", {{"model", mdl}, {"lora_name", lname}, {"strength_model", lstr}}), 0);
            }
            mdl = ref(add_node("ModelSamplingLTXV", {{"model", mdl}, {"max_shift", 2.05}, {"base_shift", 0.95}}), 0);
            std::string pos = add_node("CLIPTextEncode", {{"clip", clip_out}, {"text", prompt}});
            std::string neg = add_node("CLIPTextEncode", {{"clip", clip_out}, {"text", negative.empty() ? "low quality, worst quality, deformed, distorted, watermark, text" : negative}});
            double fps_v = get_dbl("fps", 25.0);
            std::string cond = add_node("LTXVConditioning", {{"positive", ref(pos, 0)}, {"negative", ref(neg, 0)}, {"frame_rate", fps_v}});
            json p_ = ref(cond, 0), n_ = ref(cond, 1), lat;
            int fr = std::max(9, ((get_int("frames", 97) - 1) / 8) * 8 + 1);
            if (!input_image_name.empty()) {
                std::string li = add_node("LoadImage", {{"image", input_image_name}});
                std::string iv = add_node("LTXVImgToVideo", {
                    {"positive", p_}, {"negative", n_}, {"vae", vae_out}, {"image", ref(li, 0)},
                    {"width", width}, {"height", height}, {"length", fr}, {"batch_size", 1}, {"strength", 1.0}
                });
                p_ = ref(iv, 0); n_ = ref(iv, 1); lat = ref(iv, 2);
            } else {
                lat = ref(add_node("EmptyLTXVLatentVideo", {{"width", width}, {"height", height}, {"length", fr}, {"batch_size", 1}}), 0);
            }
            std::string ks = add_node("KSampler", {
                {"model", mdl}, {"positive", p_}, {"negative", n_}, {"latent_image", lat},
                {"seed", seed}, {"steps", steps}, {"cfg", cfg}, {"sampler_name", sampler}, {"scheduler", sched}, {"denoise", 1.0}
            });
            json dec = ref(add_node("VAEDecode", {{"samples", ref(ks, 0)}, {"vae", vae_out}}), 0);
            std::string vid = add_node("CreateVideo", {{"images", dec}, {"fps", fps_v}});
            add_node("SaveVideo", {{"video", ref(vid, 0)}, {"filename_prefix", prefix + "/video"}, {"format", "auto"}, {"codec", "auto"}});
            wf_out = std::move(g);
            return true;
        }

        // Wan 2.x
        std::string te = pick_aux_model("text_encoders", {"umt5"});
        std::string vn = pick_aux_model("vae", {fam == "wan5b" ? "wan2.2_vae" : "wan_2.1_vae", "wan"});
        if (te.empty() || vn.empty()) {
            err_out = "Wan requires umt5 in models/text_encoders and a Wan VAE in models/vae";
            return false;
        }
        std::string unet = add_node("UNETLoader", {{"unet_name", m.file}, {"weight_dtype", "default"}});
        std::string clip = add_node("CLIPLoader", {{"clip_name", te}, {"type", "wan"}, {"device", "default"}});
        std::string vae = add_node("VAELoader", {{"vae_name", vn}});
        json mdl = ref(unet, 0);
        for (const auto& [lname, lstr] : loras) {
            mdl = ref(add_node("LoraLoaderModelOnly", {{"model", mdl}, {"lora_name", lname}, {"strength_model", lstr}}), 0);
        }
        mdl = ref(add_node("ModelSamplingSD3", {{"model", mdl}, {"shift", fam == "wan5b" ? 8.0 : 5.0}}), 0);
        std::string pos = add_node("CLIPTextEncode", {{"clip", ref(clip, 0)}, {"text", prompt}});
        std::string neg = add_node("CLIPTextEncode", {{"clip", ref(clip, 0)}, {"text", negative.empty() ? "blurry, low quality, static, distorted, watermark, text" : negative}});
        int fr = get_int("frames", fam == "wan5b" ? 121 : 81);
        json p_ = ref(pos, 0), n_ = ref(neg, 0), lat;
        if (fam == "wan5b") {
            json li_in = {{"vae", ref(vae, 0)}, {"width", width}, {"height", height}, {"length", fr}, {"batch_size", 1}};
            if (!input_image_name.empty()) {
                li_in["start_image"] = ref(add_node("LoadImage", {{"image", input_image_name}}), 0);
            }
            lat = ref(add_node("Wan22ImageToVideoLatent", li_in), 0);
        } else if (!input_image_name.empty()) {
            std::string li = add_node("LoadImage", {{"image", input_image_name}});
            std::string iv = add_node("WanImageToVideo", {
                {"positive", p_}, {"negative", n_}, {"vae", ref(vae, 0)},
                {"width", width}, {"height", height}, {"length", fr}, {"batch_size", 1}, {"start_image", ref(li, 0)}
            });
            p_ = ref(iv, 0); n_ = ref(iv, 1); lat = ref(iv, 2);
        } else {
            lat = ref(add_node("EmptyHunyuanLatentVideo", {{"width", width}, {"height", height}, {"length", fr}, {"batch_size", 1}}), 0);
        }
        std::string ks = add_node("KSampler", {
            {"model", mdl}, {"positive", p_}, {"negative", n_}, {"latent_image", lat},
            {"seed", seed}, {"steps", steps}, {"cfg", cfg}, {"sampler_name", sampler}, {"scheduler", sched}, {"denoise", 1.0}
        });
        json dec = ref(add_node("VAEDecode", {{"samples", ref(ks, 0)}, {"vae", ref(vae, 0)}}), 0);
        double fps_v = get_dbl("fps", fam == "wan5b" ? 24.0 : 16.0);
        std::string vid = add_node("CreateVideo", {{"images", dec}, {"fps", fps_v}});
        add_node("SaveVideo", {{"video", ref(vid, 0)}, {"filename_prefix", prefix + "/video"}, {"format", "auto"}, {"codec", "auto"}});
        wf_out = std::move(g);
        return true;
    }

    // Image workflows (SD 1.5, SDXL / Pony / Illustrious, SD3, Flux)
    width = std::max(64, (width / 8) * 8);
    height = std::max(64, (height / 8) * 8);

    json mdl, clip_out, vae_out;
    if (m.dir == "checkpoints") {
        std::string ck = add_node("CheckpointLoaderSimple", {{"ckpt_name", m.file}});
        mdl = ref(ck, 0);
        clip_out = ref(ck, 1);
        vae_out = ref(ck, 2);
    } else {
        mdl = ref(add_node("UNETLoader", {{"unet_name", m.file}, {"weight_dtype", "default"}}), 0);
        if (fam == "flux") {
            std::string c1 = pick_aux_model("text_encoders", {"clip_l"});
            if (c1.empty()) c1 = "clip_l.safetensors";
            std::string c2 = pick_aux_model("text_encoders", {"t5xxl"});
            if (c2.empty()) c2 = "t5xxl_fp8_e4m3fn.safetensors";
            clip_out = ref(add_node("DualCLIPLoader", {{"clip_name1", c1}, {"clip_name2", c2}, {"type", "flux"}}), 0);
            std::string vn = pick_aux_model("vae", {"ae.", "flux"});
            if (vn.empty()) vn = "ae.safetensors";
            vae_out = ref(add_node("VAELoader", {{"vae_name", vn}}), 0);
        } else {
            std::string c1 = pick_aux_model("text_encoders", {"clip_g"});
            if (c1.empty()) c1 = "clip_g.safetensors";
            std::string c2 = pick_aux_model("text_encoders", {"clip_l"});
            if (c2.empty()) c2 = "clip_l.safetensors";
            std::string c3 = pick_aux_model("text_encoders", {"t5xxl"});
            if (c3.empty()) c3 = "t5xxl_fp8_e4m3fn.safetensors";
            clip_out = ref(add_node("TripleCLIPLoader", {{"clip_name1", c1}, {"clip_name2", c2}, {"clip_name3", c3}}), 0);
            std::string vn = pick_aux_model("vae", {"sd3"});
            if (vn.empty()) vn = "sd3_vae.safetensors";
            vae_out = ref(add_node("VAELoader", {{"vae_name", vn}}), 0);
        }
    }

    for (const auto& [lname, lstr] : loras) {
        std::string lo = add_node("LoraLoader", {
            {"model", mdl}, {"clip", clip_out}, {"lora_name", lname},
            {"strength_model", lstr}, {"strength_clip", lstr}
        });
        mdl = ref(lo, 0);
        clip_out = ref(lo, 1);
    }

    json pos = ref(add_node("CLIPTextEncode", {{"clip", clip_out}, {"text", prompt}}), 0);
    if (fam == "flux") {
        pos = ref(add_node("FluxGuidance", {{"conditioning", pos}, {"guidance", 3.5}}), 0);
    }
    json neg = ref(add_node("CLIPTextEncode", {{"clip", clip_out}, {"text", negative}}), 0);

    json lat;
    double dn = 1.0;
    if (!input_image_name.empty()) {
        std::string li = add_node("LoadImage", {{"image", input_image_name}});
        lat = ref(add_node("VAEEncode", {{"pixels", ref(li, 0)}, {"vae", vae_out}}), 0);
        dn = denoise;
    } else {
        std::string lcls = (fam == "flux" || fam == "sd3") ? "EmptySD3LatentImage" : "EmptyLatentImage";
        lat = ref(add_node(lcls, {{"width", width}, {"height", height}, {"batch_size", 1}}), 0);
    }

    std::string ks = add_node("KSampler", {
        {"model", mdl}, {"positive", pos}, {"negative", neg}, {"latent_image", lat},
        {"seed", seed}, {"steps", steps}, {"cfg", cfg},
        {"sampler_name", sampler}, {"scheduler", sched}, {"denoise", dn}
    });
    json dec = ref(add_node("VAEDecode", {{"samples", ref(ks, 0)}, {"vae", vae_out}}), 0);

    if (upscale_to > 0) {
        std::string up_model = pick_aux_model("upscale_models", {"ultrasharp", "esrgan", "remacri", "swinir", "4x", "2x", ""},
                                              {".safetensors", ".pth", ".pt", ".ckpt"});
        if (!up_model.empty()) {
            std::string um = add_node("UpscaleModelLoader", {{"model_name", up_model}});
            json up = ref(add_node("ImageUpscaleWithModel", {{"upscale_model", ref(um, 0)}, {"image", dec}}), 0);
            int uw = (width >= height) ? (static_cast<int>(std::round(static_cast<double>(width) * upscale_to / height / 2.0)) * 2) : upscale_to;
            int uh = (width >= height) ? upscale_to : (static_cast<int>(std::round(static_cast<double>(height) * upscale_to / width / 2.0)) * 2);
            dec = ref(add_node("ImageScale", {{"image", up}, {"upscale_method", "lanczos"}, {"width", uw}, {"height", uh}, {"crop", "disabled"}}), 0);
        }
    }

    add_node("SaveImage", {{"images", dec}, {"filename_prefix", prefix + "/image"}});
    wf_out = std::move(g);
    return true;
}

} // namespace

std::vector<SdCheckpointInfo> list_all_media_models() {
    std::vector<SdCheckpointInfo> results;
    std::set<std::string> seen_files;
    std::error_code ec;

    for (const char* sub : {"checkpoints", "diffusion_models", "unet"}) {
        for (const auto& [root_dir, f] : walk_model_sub(sub, {".safetensors", ".ckpt", ".pt", ".gguf"})) {
            std::string fname_low = to_lower(path_to_utf8(f.filename()));
            if (fname_low.find("seedvr2") != std::string::npos) continue;

            uint64_t sz = fs::file_size(f, ec);
            if (ec) sz = 0;
            // Skip tiny stub/config files (<1 MB) while allowing synthetic unit test models if needed
            if (sz < 1024 * 1024 && std::string(sub) != "checkpoints") continue;

            fs::path canon_file = fs::weakly_canonical(f, ec);
            if (ec) canon_file = f;
            if (!seen_files.insert(to_lower(path_to_utf8(canon_file))).second) continue;

            std::string fam = detect_media_family(f, sz);
            if (fam.empty()) continue;

            SdCheckpointInfo info;
            info.name = path_to_utf8(f.stem());
            info.file = comfy_rel_path(root_dir, f);
            info.dir = sub;
            info.path = canon_file;
            info.family = fam;
            info.kind = kind_for_family(fam);
            info.size_bytes = sz;
            results.push_back(std::move(info));
        }
    }

    std::sort(results.begin(), results.end(), [](const SdCheckpointInfo& a, const SdCheckpointInfo& b) {
        return to_lower(a.name) < to_lower(b.name);
    });
    return results;
}

std::vector<SdCheckpointInfo> list_sd_checkpoints() {
    auto all = list_all_media_models();
    std::vector<SdCheckpointInfo> imgs;
    for (auto& m : all) {
        if (m.kind == "image") {
            imgs.push_back(std::move(m));
        }
    }
    return imgs;
}

json list_sd_checkpoints_json() {
    auto items = list_sd_checkpoints();
    json arr = json::array();
    for (const auto& c : items) {
        double gb = std::round((static_cast<double>(c.size_bytes) / 1e9) * 100.0) / 100.0;
        arr.push_back(json{
            {"name", c.name},
            {"file", c.file},
            {"dir", c.dir},
            {"path", path_to_utf8(c.path)},
            {"kind", c.kind},
            {"family", c.family},
            {"size_bytes", c.size_bytes},
            {"gb", gb},
        });
    }
    return arr;
}

json media_models_payload_json() {
    std::error_code ec;
    fs::path comfy_root = find_comfy_root();
    fs::path py_exe = find_comfy_python(comfy_root);
    bool installed = fs::is_regular_file(comfy_root / "main.py", ec) &&
                     !py_exe.empty() && fs::is_regular_file(py_exe, ec);
    bool running = probe_localhost_port(kComfyPort, 180);

    auto all_models = list_all_media_models();
    json models_arr = json::array();
    std::string def_img, def_vid, def_mus;
    std::vector<std::string> video_fams;

    for (const auto& m : all_models) {
        double gb = std::round((static_cast<double>(m.size_bytes) / 1e9) * 10.0) / 10.0;
        models_arr.push_back(json{
            {"name", m.name},
            {"file", m.file},
            {"dir", m.dir},
            {"path", path_to_utf8(m.path)},
            {"family", m.family},
            {"kind", m.kind},
            {"size_bytes", m.size_bytes},
            {"gb", gb},
        });
        if (m.kind == "image" && def_img.empty()) def_img = m.name;
        if (m.kind == "video") {
            if (def_vid.empty() || to_lower(m.name).find("wan2.2") != std::string::npos ||
                to_lower(m.name).find("ti2v") != std::string::npos) {
                def_vid = m.name;
            }
            if (std::find(video_fams.begin(), video_fams.end(), m.family) == video_fams.end()) {
                video_fams.push_back(m.family);
            }
        }
        if (m.kind == "music" && def_mus.empty()) def_mus = m.name;
    }

    auto all_loras = list_loras_for_family("");
    auto img_lora_names = list_loras_for_family("image");
    json img_loras = json::array();
    for (const auto& n : img_lora_names) {
        img_loras.push_back(json{{"name", n}, {"file", n}, {"default", false}});
    }

    json vid_loras = json::array();
    json vid_by_fam = json::object();
    for (const auto& vf : video_fams) {
        auto vnames = list_loras_for_family(vf);
        json rows = json::array();
        for (const auto& n : vnames) {
            json row = {{"name", n}, {"file", n}, {"default", false}};
            rows.push_back(row);
            if (vid_loras.empty()) vid_loras.push_back(row);
        }
        vid_by_fam[vf] = json{{"family", vf}, {"loras", rows}, {"defaults", json::array()}};
    }

    static const json kSamplers = json::array({
        "euler", "euler_cfg_pp", "euler_ancestral", "euler_ancestral_cfg_pp",
        "heun", "heunpp2", "dpm_2", "dpm_2_ancestral", "lms", "dpm_fast", "dpm_adaptive",
        "dpmpp_2s_ancestral", "dpmpp_sde", "dpmpp_sde_gpu", "dpmpp_2m", "dpmpp_2m_sde",
        "dpmpp_2m_sde_gpu", "dpmpp_3m_sde", "dpmpp_3m_sde_gpu", "ddpm", "lcm",
        "deis", "res_multistep", "ddim", "uni_pc", "uni_pc_bh2"
    });
    static const json kSchedulers = json::array({
        "simple", "sgm_uniform", "karras", "exponential", "ddim_uniform",
        "beta", "normal", "linear_quadratic", "kl_optimal"
    });

    bool has_cover = !pick_aux_model("audio_encoders", {"sheetsage2", "sheetsage"}).empty();
    bool has_upscaler = !pick_aux_model("upscale_models", {""}, {".safetensors", ".pth", ".pt", ".ckpt"}).empty();

    return json{
        {"ok", true},
        {"installed", installed},
        {"running", running},
        {"error", nullptr},
        {"models", models_arr},
        {"loras", all_loras},
        {"image_loras", img_loras},
        {"default_image_loras", json::array()},
        {"video_loras", vid_loras},
        {"default_video_loras", json::array()},
        {"video_loras_by_family", vid_by_fam},
        {"default_video_model", def_vid.empty() ? json("wan2.2_ti2v_5B_fp16") : json(def_vid)},
        {"default_image_model", def_img.empty() ? json(nullptr) : json(def_img)},
        {"default_music_model", def_mus.empty() ? json(nullptr) : json(def_mus)},
        {"samplers", kSamplers},
        {"schedulers", kSchedulers},
        {"music_cover_available", has_cover},
        {"has_image_upscaler", has_upscaler},
    };
}

json comfy_status_json() {
    std::error_code ec;
    fs::path comfy_root = find_comfy_root();
    fs::path py_exe = find_comfy_python(comfy_root);
    bool main_ok = fs::is_regular_file(comfy_root / "main.py", ec);
    bool py_ok = !py_exe.empty() && fs::is_regular_file(py_exe, ec);
    bool installed = main_ok && py_ok;
    bool running = probe_localhost_port(kComfyPort, 200);
    if (!running) {
        std::lock_guard<std::mutex> lk(g_proc_mutex);
        is_comfy_process_alive_locked();
    }

    size_t ckpt_count = list_all_media_models().size();

    ComfyInstallState ist;
    {
        std::lock_guard<std::mutex> lk(g_install_mutex);
        ist = g_install_state;
    }

    return json{
        {"installed", installed},
        {"running", running},
        {"port", kComfyPort},
        {"url", "http://127.0.0.1:" + std::to_string(kComfyPort)},
        {"comfy_dir", path_to_utf8(comfy_root)},
        {"python_path", path_to_utf8(py_exe)},
        {"python_installed", py_ok},
        {"python_ready", py_ok},
        {"checkpoint_count", ckpt_count},
        {"install_state", ist.state},
        {"install_progress", ist.progress},
        {"install_message", ist.message},
        {"install_error", ist.error},
    };
}

bool start_comfy_install(std::string* error_out) {
    {
        std::lock_guard<std::mutex> lk(g_install_mutex);
        if (g_install_state.installing) {
            return true;
        }
        g_install_state.installing = true;
        g_install_state.state = "installing";
        g_install_state.progress = 5;
        g_install_state.message = "Starting ComfyUI installation...";
        g_install_state.error.clear();
    }
    (void)error_out;
    std::thread(run_comfy_install_worker).detach();
    return true;
}

bool start_comfy_server(std::string* error_out) {
    if (probe_localhost_port(kComfyPort, 200)) {
        return true;
    }

    std::error_code ec;
    fs::path comfy_root = find_comfy_root();
    fs::path main_py = comfy_root / "main.py";
    if (!fs::is_regular_file(main_py, ec)) {
        if (error_out) *error_out = "ComfyUI is not installed at " + path_to_utf8(comfy_root);
        return false;
    }

    fs::path py_exe = find_comfy_python(comfy_root);
    if (py_exe.empty() || !fs::is_regular_file(py_exe, ec)) {
        if (error_out) *error_out = "ComfyUI Python runtime was not found (" + path_to_utf8(py_exe) + ")";
        return false;
    }

    std::lock_guard<std::mutex> lk(g_proc_mutex);
    if (is_comfy_process_alive_locked()) {
        return true;
    }

    fs::path out_dir = config::data_dir() / "outputs";
    fs::create_directories(out_dir, ec);
    fs::path logs_dir = config::logs_dir();
    fs::create_directories(logs_dir, ec);
    fs::path log_file = logs_dir / "comfyui.log";

    std::vector<std::string> args = {
        "-s",
        path_to_utf8(main_py),
    };
#ifdef _WIN32
    if (to_lower(path_to_utf8(py_exe)).find("python_embeded") != std::string::npos) {
        args.push_back("--windows-standalone-build");
    }
#endif
    args.push_back("--listen");
    args.push_back("127.0.0.1");
    args.push_back("--port");
    args.push_back(std::to_string(kComfyPort));
    args.push_back("--disable-auto-launch");
    args.push_back("--output-directory");
    args.push_back(path_to_utf8(out_dir));

    int nv_count = 0;
    for (const auto& g : hw::detect_system(false).gpus) {
        if (g.vendor == "nvidia") ++nv_count;
    }
    if (nv_count > 1) {
        args.push_back("--cuda-device");
        args.push_back("all");
#ifdef _WIN32
        _wputenv_s(L"CUDA_DEVICE_ORDER", L"PCI_BUS_ID");
#else
        ::setenv("CUDA_DEVICE_ORDER", "PCI_BUS_ID", 1);
#endif
    }

    fs::path work_dir = comfy_root;
    if (to_lower(path_to_utf8(comfy_root.filename())) == "comfyui" &&
        fs::is_directory(comfy_root.parent_path() / "python_embeded", ec)) {
        work_dir = comfy_root.parent_path();
    }

#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;

    HANDLE h_log = CreateFileW(
        log_file.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    std::wstring cmdline = quote_win_arg(py_exe.wstring());
    for (const auto& a : args) {
        cmdline.push_back(L' ');
        cmdline += quote_win_arg(utf8_to_wide(a));
    }
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(STARTUPINFOW);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (h_log != INVALID_HANDLE_VALUE) {
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdOutput = h_log;
        si.hStdError = h_log;
        si.hStdInput = INVALID_HANDLE_VALUE;
    }

    PROCESS_INFORMATION pi{};
    std::wstring cwd_w = work_dir.wstring();
    BOOL ok = CreateProcessW(
        py_exe.c_str(),
        cmd_buf.data(),
        nullptr,
        nullptr,
        h_log != INVALID_HANDLE_VALUE ? TRUE : FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        cwd_w.c_str(),
        &si,
        &pi);

    if (h_log != INVALID_HANDLE_VALUE) {
        CloseHandle(h_log);
    }

    if (!ok) {
        DWORD err = GetLastError();
        std::string msg = "Failed to launch ComfyUI server (Win32 error " + std::to_string(err) + ")";
        config::log_error("comfy", msg);
        if (error_out) *error_out = msg;
        return false;
    }

    CloseHandle(pi.hThread);
    g_comfy_process = pi.hProcess;
    g_comfy_pid = pi.dwProcessId;
    config::log_info("comfy", "Started ComfyUI server (PID " + std::to_string(g_comfy_pid) +
                              ") on 127.0.0.1:" + std::to_string(kComfyPort));
    return true;
#else
    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(path_to_utf8(py_exe));
    for (const auto& a : args) {
        argv_storage.push_back(a);
    }

    std::vector<char*> c_argv;
    c_argv.reserve(argv_storage.size() + 1);
    for (auto& a : argv_storage) {
        c_argv.push_back(a.data());
    }
    c_argv.push_back(nullptr);

    const std::string log_path_str = path_to_utf8(log_file);
    const std::string cwd_str = path_to_utf8(work_dir);

    pid_t pid = ::fork();
    if (pid < 0) {
        std::string msg = "Failed to fork ComfyUI server: " + std::string(std::strerror(errno));
        config::log_error("comfy", msg);
        if (error_out) *error_out = msg;
        return false;
    }
    if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        int logfd = ::open(log_path_str.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (logfd >= 0) {
            ::dup2(logfd, STDOUT_FILENO);
            ::dup2(logfd, STDERR_FILENO);
            if (logfd > STDERR_FILENO) ::close(logfd);
        }
        if (!cwd_str.empty()) {
            (void)::chdir(cwd_str.c_str());
        }
        ::execvp(c_argv[0], c_argv.data());
        _exit(127);
    }

    g_comfy_pid = pid;
    config::log_info("comfy", "Started ComfyUI server (PID " + std::to_string(g_comfy_pid) +
                              ") on 127.0.0.1:" + std::to_string(kComfyPort));
    return true;
#endif
}

bool ensure_comfy_ready(int timeout_sec, std::string* error_out) {
    if (comfy_http_alive()) return true;
    if (!start_comfy_server(error_out)) return false;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(10, timeout_sec));
    while (std::chrono::steady_clock::now() < deadline) {
        if (comfy_http_alive()) return true;
        {
            std::lock_guard<std::mutex> lk(g_proc_mutex);
            if (!is_comfy_process_alive_locked() && !probe_localhost_port(kComfyPort, 150)) {
                if (error_out) *error_out = "ComfyUI exited during startup; check logs/comfyui.log";
                return false;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
    }
    if (error_out) *error_out = "Timed out waiting for ComfyUI on 127.0.0.1:" + std::to_string(kComfyPort);
    return false;
}

void free_comfy_memory() {
    if (!probe_localhost_port(kComfyPort, 150)) return;
    (void)net::http_post_json(
        "http://127.0.0.1:" + std::to_string(kComfyPort) + "/free",
        json{{"unload_models", true}, {"free_memory", true}},
        {},
        15000);
}

void stop_comfy_server() {
    free_comfy_memory();
    std::lock_guard<std::mutex> lk(g_proc_mutex);
#ifdef _WIN32
    if (g_comfy_process != nullptr) {
        DWORD pid = g_comfy_pid;
        if (pid != 0) {
            std::wstring tk = L"taskkill.exe /PID " + std::to_wstring(pid) + L" /T /F";
            std::vector<wchar_t> buf(tk.begin(), tk.end());
            buf.push_back(L'\0');
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 5000);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            }
        }
        TerminateProcess(g_comfy_process, 0);
        WaitForSingleObject(g_comfy_process, 5000);
        CloseHandle(g_comfy_process);
        g_comfy_process = nullptr;
        g_comfy_pid = 0;
        config::log_info("comfy", "Stopped ComfyUI server");
    }
#else
    if (g_comfy_pid > 0) {
        pid_t pid = g_comfy_pid;
        if (is_comfy_process_alive_locked()) {
            ::kill(pid, SIGTERM);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
            bool exited = false;
            while (std::chrono::steady_clock::now() < deadline) {
                int st = 0;
                pid_t w = ::waitpid(pid, &st, WNOHANG);
                if (w == pid || (w < 0 && errno == ECHILD)) {
                    exited = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            if (!exited) {
                ::kill(pid, SIGKILL);
                int st = 0;
                while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            }
        }
        g_comfy_pid = 0;
        config::log_info("comfy", "Stopped ComfyUI server");
    }
#endif
}

bool start_media_pull(const std::string& source,
                      const std::string& target_type,
                      const std::string& api_key,
                      std::string* error_out) {
    std::string trimmed = trim(source);
    if (trimmed.empty()) {
        if (error_out) *error_out = "Download source is required";
        return false;
    }
    std::string lower = to_lower(trimmed);
    bool looks_valid = (lower.rfind("civitai:", 0) == 0) ||
                       (lower.rfind("hf:", 0) == 0) ||
                       (lower.rfind("https://", 0) == 0) ||
                       (lower.rfind("http://", 0) == 0);
    if (!looks_valid) {
        if (error_out) {
            *error_out = "Unsupported media source. Use civitai:<id>, hf:owner/repo:path, or https:// URL";
        }
        return false;
    }

    const std::string folder = normalize_target_folder(target_type);
    {
        std::lock_guard<std::mutex> lk(g_pull_mutex);
        if (g_pull_state.running) {
            if (error_out) *error_out = "Another media download is already in progress";
            return false;
        }
        g_pull_state = MediaPullState{};
        g_pull_state.running = true;
        g_pull_state.state = "running";
        g_pull_state.source = trimmed;
        g_pull_state.target_type = folder;
        g_pull_state.message = "Resolving media download source...";
    }

    std::thread([trimmed, folder, api_key]() {
        auto fail = [](const std::string& err) {
            config::log_error("comfy", "Media pull failed: " + err);
            std::lock_guard<std::mutex> lk(g_pull_mutex);
            g_pull_state.running = false;
            g_pull_state.state = "error";
            g_pull_state.progress = 0;
            g_pull_state.message = "Pull failed: " + err;
            g_pull_state.error = err;
        };

        ResolvedMedia resolved;
        std::string res_err;
        if (!resolve_media_download(trimmed, folder, api_key, resolved, res_err)) {
            fail(res_err);
            return;
        }

        fs::path dest_dir = find_comfy_root() / "models" / resolved.folder;
        std::error_code ec;
        fs::create_directories(dest_dir, ec);
        if (ec) {
            fail("Failed to create destination folder " + path_to_utf8(dest_dir) + ": " + ec.message());
            return;
        }

        fs::path dest_path = dest_dir / utf8_to_path(resolved.filename);
        fs::path part_path = dest_dir / utf8_to_path(resolved.filename + ".part");

        {
            std::lock_guard<std::mutex> lk(g_pull_mutex);
            g_pull_state.filename = resolved.filename;
            g_pull_state.total = resolved.expected_size;
            g_pull_state.message = "Downloading " + resolved.filename + " -> models/" + resolved.folder + "/...";
        }

        std::string dl_err;
        bool ok = net::download_file(
            resolved.url,
            part_path,
            resolved.headers,
            [fname = resolved.filename, expected = resolved.expected_size](
                uint64_t downloaded, uint64_t total, const std::string&) {
                uint64_t eff_total = total > 0 ? total : expected;
                int pct = 0;
                if (eff_total > 0) {
                    pct = static_cast<int>(std::min<uint64_t>(99ULL, (downloaded * 100ULL) / eff_total));
                }
                std::string msg = "Downloading " + fname + " (" + format_bytes(downloaded);
                if (eff_total > 0) {
                    msg += " / " + format_bytes(eff_total);
                }
                msg += ")";
                std::lock_guard<std::mutex> lk(g_pull_mutex);
                g_pull_state.progress = pct;
                g_pull_state.downloaded = downloaded;
                g_pull_state.total = eff_total;
                g_pull_state.message = msg;
            },
            &dl_err);

        if (!ok) {
            fail(dl_err.empty() ? "Download failed" : dl_err);
            return;
        }

        fs::remove(dest_path, ec);
        ec.clear();
        fs::rename(part_path, dest_path, ec);
        if (ec) {
            fail("Failed to finalize downloaded file: " + ec.message());
            return;
        }

        uint64_t final_size = fs::file_size(dest_path, ec);
        config::log_info("comfy", "Downloaded media file " + resolved.filename + " -> " + path_to_utf8(dest_path));
        {
            std::lock_guard<std::mutex> lk(g_pull_mutex);
            g_pull_state.running = false;
            g_pull_state.state = "done";
            g_pull_state.progress = 100;
            g_pull_state.downloaded = final_size;
            g_pull_state.total = final_size;
            g_pull_state.path = path_to_utf8(dest_path);
            g_pull_state.message = "Saved " + resolved.filename + " to models/" + resolved.folder + "/";
            g_pull_state.error.clear();
        }
    }).detach();

    return true;
}

json media_pull_status_json() {
    std::lock_guard<std::mutex> lk(g_pull_mutex);
    return json{
        {"state", g_pull_state.state},
        {"source", g_pull_state.source},
        {"target_type", g_pull_state.target_type},
        {"filename", g_pull_state.filename},
        {"progress", g_pull_state.progress},
        {"downloaded", g_pull_state.downloaded},
        {"total", g_pull_state.total},
        {"message", g_pull_state.message},
        {"path", g_pull_state.path},
        {"error", g_pull_state.error},
    };
}

json media_presets_json(const std::string& category) {
    static const json kPresets = json::array({
        {{"id", "sd15"}, {"name", "Stable Diffusion 1.5 (FP16)"}, {"category", "image"}, {"target_type", "checkpoint"}, {"source", "hf:Comfy-Org/stable-diffusion-v1-5-archive:v1-5-pruned-emaonly-fp16.safetensors"}, {"est_gb", 2.1}, {"description", "Fast 512px-768px checkpoint compatible with any GPU."}},
        {{"id", "sdxl-turbo"}, {"name", "SDXL Turbo 1.0 (FP16)"}, {"category", "image"}, {"target_type", "checkpoint"}, {"source", "hf:stabilityai/sdxl-turbo:sd_xl_turbo_1.0_fp16.safetensors"}, {"est_gb", 6.9}, {"description", "1-4 step real-time SDXL synthesis for 6 GB+ GPUs."}},
        {{"id", "flux-schnell-fp8"}, {"name", "FLUX.1 Schnell FP8 All-in-One"}, {"category", "image"}, {"target_type", "checkpoint"}, {"source", "https://huggingface.co/Comfy-Org/flux1-schnell/resolve/main/flux1-schnell-fp8.safetensors"}, {"est_gb", 11.9}, {"description", "Single-file FP8 FLUX.1 Schnell checkpoint for 12 GB+ GPUs."}},
        {{"id", "wan22-ti2v-5b"}, {"name", "Wan 2.2 TI2V 5B (FP16)"}, {"category", "video"}, {"target_type", "diffusion_model"}, {"source", "https://huggingface.co/Comfy-Org/Wan_2.2_ComfyUI_Repackaged/resolve/main/split_files/diffusion_models/wan2.2_ti2v_5B_fp16.safetensors"}, {"est_gb", 9.8}, {"description", "Unified text + image-to-video 5B model."}},
        {{"id", "ltx-video-2b"}, {"name", "LTX-Video 2B v0.9.5"}, {"category", "video"}, {"target_type", "checkpoint"}, {"source", "https://huggingface.co/Lightricks/LTX-Video/resolve/main/ltx-video-2b-v0.9.5.safetensors"}, {"est_gb", 4.4}, {"description", "Fast text-to-video & image-to-video checkpoint."}},
        {{"id", "acestep-15-turbo"}, {"name", "ACE-Step 1.5 Turbo (AIO)"}, {"category", "music"}, {"target_type", "checkpoint"}, {"source", "https://huggingface.co/Comfy-Org/ace_step_1.5_ComfyUI_files/resolve/main/checkpoints/ace_step_1.5_turbo_aio.safetensors"}, {"est_gb", 5.6}, {"description", "All-in-one vocals + instrumentals music generator."}}
    });
    std::string cat = to_lower(trim(category));
    if (cat.empty()) return kPresets;
    json filtered = json::array();
    for (const auto& p : kPresets) {
        if (p.value("category", "") == cat) filtered.push_back(p);
    }
    return filtered;
}

json search_hf_media_json(const std::string& query, const std::string& category, const std::string& /*model_type*/) {
    std::string q = trim(query);
    if (q.empty()) {
        std::string cat = to_lower(trim(category));
        q = (cat == "video") ? "wan2.2" : (cat == "music" ? "ace-step" : "sdxl safetensors");
    }
    std::string url = "https://huggingface.co/api/models?search=" + net::url_encode(q) + "&sort=downloads&direction=-1&limit=12";
    auto resp = net::http_get(url, {{"Accept", "application/json"}, {"User-Agent", "Mozilla/5.0"}}, 12000);
    json items = json::array();
    if (!resp.ok()) return items;
    json arr = json::parse(resp.body, nullptr, false);
    if (!arr.is_array()) return items;
    for (const auto& r : arr) {
        if (!r.is_object() || !r.contains("id") || !r["id"].is_string()) continue;
        std::string id = r["id"].get<std::string>();
        items.push_back(json{
            {"id", id},
            {"repo", id},
            {"name", id},
            {"downloads", r.value("downloads", 0)},
            {"likes", r.value("likes", 0)},
            {"pipeline_tag", r.value("pipeline_tag", "")},
        });
    }
    return items;
}

json list_hf_repo_files_json(const std::string& repo_id, const std::string& /*category*/, const std::string& model_type) {
    std::string repo = trim(repo_id);
    json files = json::array();
    if (repo.empty()) return files;
    auto resp = net::http_get("https://huggingface.co/api/models/" + encode_url_path(repo),
                              {{"Accept", "application/json"}, {"User-Agent", "Mozilla/5.0"}}, 12000);
    if (!resp.ok()) return files;
    json data = json::parse(resp.body, nullptr, false);
    if (!data.is_object() || !data.contains("siblings") || !data["siblings"].is_array()) return files;
    std::string target = normalize_target_folder(model_type);
    for (const auto& s : data["siblings"]) {
        if (!s.is_object() || !s.contains("rfilename") || !s["rfilename"].is_string()) continue;
        std::string fn = s["rfilename"].get<std::string>();
        std::string ext = to_lower(path_to_utf8(utf8_to_path(fn).extension()));
        if (!is_media_model_ext(ext)) continue;
        uint64_t sz = s.contains("size") && s["size"].is_number_unsigned() ? s["size"].get<uint64_t>() : 0;
        files.push_back(json{
            {"filename", fn},
            {"size_bytes", sz},
            {"source", "hf:" + repo + ":" + fn},
            {"target_type", target},
        });
    }
    return files;
}

json search_civitai_media_json(const std::string& query, const std::string& /*category*/, const std::string& model_type) {
    std::string url = "https://civitai.com/api/v1/models?limit=12&sort=Most%20Downloaded";
    if (!trim(query).empty()) url += "&query=" + net::url_encode(trim(query));
    std::string mt = to_lower(trim(model_type));
    if (mt == "lora" || mt == "loras") url += "&types=LORA";
    else if (mt == "checkpoint" || mt == "checkpoints") url += "&types=Checkpoint";

    auto resp = net::http_get(url, {{"Accept", "application/json"}, {"User-Agent", "Mozilla/5.0"}}, 15000);
    json items = json::array();
    if (!resp.ok()) return items;
    json data = json::parse(resp.body, nullptr, false);
    if (!data.is_object() || !data.contains("items") || !data["items"].is_array()) return items;
    for (const auto& it : data["items"]) {
        if (!it.is_object() || !it.contains("id")) continue;
        std::string id_s = it["id"].is_string() ? it["id"].get<std::string>() : std::to_string(it["id"].get<int64_t>());
        std::string thumb;
        double size_kb = 0.0;
        std::string base_model;
        if (it.contains("modelVersions") && it["modelVersions"].is_array() && !it["modelVersions"].empty()) {
            const auto& v0 = it["modelVersions"][0];
            base_model = v0.value("baseModel", "");
            if (v0.contains("files") && v0["files"].is_array() && !v0["files"].empty()) {
                size_kb = v0["files"][0].value("sizeKB", 0.0);
            }
            if (v0.contains("images") && v0["images"].is_array() && !v0["images"].empty()) {
                thumb = v0["images"][0].value("url", "");
            }
        }
        items.push_back(json{
            {"id", id_s},
            {"name", it.value("name", "Model " + id_s)},
            {"type", it.value("type", "Checkpoint")},
            {"base_model", base_model},
            {"size_gb", size_kb > 0.0 ? std::round((size_kb / (1024.0 * 1024.0)) * 100.0) / 100.0 : 0.0},
            {"source", "civitai:" + id_s},
            {"thumbnail", thumb},
        });
    }
    return items;
}

json list_prompts_json(const std::string& kind) {
    std::string k = to_lower(trim(kind));
    std::lock_guard<std::mutex> lk(g_prompts_mutex);
    json store = load_prompts_unlocked();
    json items = json::array();
    for (const auto& it : store["saved"]) {
        if (!k.empty() && to_lower(it.value("kind", "image")) != k) continue;
        items.push_back(it);
    }
    std::sort(items.begin(), items.end(), [](const json& a, const json& b) {
        return a.value("updated", 0.0) > b.value("updated", 0.0);
    });
    json last = k.empty() ? store["last"] : (store["last"].contains(k) ? store["last"][k] : json(nullptr));
    return json{{"items", items}, {"last", last}};
}

json save_prompt_json(const json& payload, std::string* error_out) {
    if (!payload.is_object()) {
        if (error_out) *error_out = "Prompt payload must be a JSON object";
        return nullptr;
    }
    std::string k = to_lower(trim(payload.value("kind", payload.value("type", "image"))));
    if (k != "image" && k != "video" && k != "music") k = "image";
    std::string prompt = trim(payload.value("prompt", payload.value("style", "")));
    if (prompt.empty()) {
        if (error_out) *error_out = "prompt is required";
        return nullptr;
    }
    std::string name = trim(payload.value("name", ""));
    if (name.empty()) {
        name = prompt.size() > 48 ? (prompt.substr(0, 45) + "...") : prompt;
    }
    double now = unix_now_sec_f();
    std::string pid = trim(payload.value("id", ""));
    if (pid.empty()) pid = net::random_hex(6);

    json entry = {
        {"id", pid},
        {"kind", k},
        {"name", name},
        {"prompt", prompt},
        {"negative", payload.value("negative", "")},
        {"lyrics", k == "music" ? payload.value("lyrics", "") : ""},
        {"model", trim(payload.value("model", ""))},
        {"params", payload.contains("params") && payload["params"].is_object() ? payload["params"] : json::object()},
        {"created", now},
        {"updated", now},
    };

    std::lock_guard<std::mutex> lk(g_prompts_mutex);
    json store = load_prompts_unlocked();
    bool updated = false;
    for (auto& existing : store["saved"]) {
        if (existing.value("id", "") == pid) {
            entry["created"] = existing.value("created", now);
            existing = entry;
            updated = true;
            break;
        }
    }
    if (!updated) store["saved"].push_back(entry);
    save_prompts_unlocked(store);
    return entry;
}

bool delete_prompt(const std::string& id) {
    std::string pid = trim(id);
    if (pid.empty()) return false;
    std::lock_guard<std::mutex> lk(g_prompts_mutex);
    json store = load_prompts_unlocked();
    json kept = json::array();
    bool removed = false;
    for (const auto& it : store["saved"]) {
        if (it.value("id", "") == pid) removed = true;
        else kept.push_back(it);
    }
    if (removed) {
        store["saved"] = std::move(kept);
        save_prompts_unlocked(store);
    }
    return removed;
}

json list_gallery_json(const std::string& kind) {
    std::string want = to_lower(trim(kind));
    if (want == "audio") want = "music";

    json items = json::array();
    std::set<std::string> seen;
    std::error_code ec;
    auto it_opts = fs::directory_options::skip_permission_denied;

    for (const auto& [root_key, root_dir] : gallery_roots()) {
        for (fs::recursive_directory_iterator it(root_dir, it_opts, ec), end; it != end && !ec; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            fs::path p = it->path();
            std::string fn = path_to_utf8(p.filename());
            if (fn.empty() || fn[0] == '.') continue;
            std::string fkind = gallery_kind_for_ext(to_lower(path_to_utf8(p.extension())));
            if (fkind.empty()) continue;
            if (!want.empty() && fkind != want) continue;

            fs::path rp = fs::weakly_canonical(p, ec);
            if (ec) rp = p;
            if (!seen.insert(to_lower(path_to_utf8(rp))).second) continue;

            fs::path rel_p = fs::relative(rp, root_dir, ec);
            if (ec) continue;
            std::string rel = path_to_utf8(rel_p);
            std::replace(rel.begin(), rel.end(), '\\', '/');
            std::string tok = urlsafe_b64_encode(root_key + ":" + rel);

            uint64_t sz = fs::file_size(rp, ec);
            auto ftime = fs::last_write_time(rp, ec);
            double mtime = 0.0;
            if (!ec) {
                auto sctp = std::chrono::time_point_cast<std::chrono::milliseconds>(
                    ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
                mtime = sctp.time_since_epoch().count() / 1000.0;
            }
            items.push_back(json{
                {"id", tok},
                {"name", fn},
                {"kind", fkind},
                {"rel", rel},
                {"root", root_key},
                {"size", sz},
                {"mtime", mtime},
                {"url", "/api/media/gallery/" + tok},
            });
        }
    }

    std::sort(items.begin(), items.end(), [](const json& a, const json& b) {
        return a.value("mtime", 0.0) > b.value("mtime", 0.0);
    });
    if (items.size() > 120) {
        items.erase(items.begin() + 120, items.end());
    }
    return json{{"items", items}};
}

bool resolve_gallery_file(const std::string& id, fs::path& out_path, std::string& out_mime) {
    std::string decoded;
    if (!urlsafe_b64_decode(id, decoded)) return false;
    size_t col = decoded.find(':');
    if (col == std::string::npos || col == 0 || col + 1 >= decoded.size()) return false;
    std::string root_key = decoded.substr(0, col);
    std::string rel = decoded.substr(col + 1);
    if (rel.find("..") != std::string::npos || rel.find('\\') != std::string::npos || rel[0] == '/') return false;

    std::error_code ec;
    for (const auto& [k, root_dir] : gallery_roots()) {
        if (k != root_key) continue;
        fs::path cand = fs::weakly_canonical(root_dir / utf8_to_path(rel), ec);
        if (ec || !fs::is_regular_file(cand, ec)) return false;
        std::string root_prefix = to_lower(path_to_utf8(root_dir));
        std::string cand_str = to_lower(path_to_utf8(cand));
        if (cand_str.rfind(root_prefix, 0) != 0) return false;
        if (gallery_kind_for_ext(to_lower(path_to_utf8(cand.extension()))).empty()) return false;
        out_path = cand;
        out_mime = mime_for_media_path(cand);
        return true;
    }
    return false;
}

bool delete_gallery_file(const std::string& id) {
    fs::path p;
    std::string mime;
    if (!resolve_gallery_file(id, p, mime)) return false;
    std::error_code ec;
    return fs::remove(p, ec) && !ec;
}

json save_media_upload(const std::string& bytes,
                       const std::string& filename,
                       bool is_audio,
                       int* http_status_out,
                       std::string* error_out) {
    if (http_status_out) *http_status_out = 400;
    const size_t max_sz = is_audio ? (50ULL * 1024ULL * 1024ULL) : (25ULL * 1024ULL * 1024ULL);
    if (bytes.size() < 12) {
        if (error_out) *error_out = is_audio ? "audio is empty" : "image is empty";
        return nullptr;
    }
    if (bytes.size() > max_sz) {
        if (error_out) *error_out = is_audio ? "audio is larger than 50 MB" : "image is larger than 25 MB";
        return nullptr;
    }

    const auto* b = reinterpret_cast<const uint8_t*>(bytes.data());
    std::string ext;
    if (!is_audio) {
        if (bytes.size() >= 8 && std::memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0) ext = ".png";
        else if (b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) ext = ".jpg";
        else if (std::memcmp(b, "RIFF", 4) == 0 && std::memcmp(b + 8, "WEBP", 4) == 0) ext = ".webp";
        if (ext.empty()) {
            if (http_status_out) *http_status_out = 415;
            if (error_out) *error_out = "only PNG, JPEG, and WebP images are accepted";
            return nullptr;
        }
    } else {
        if (std::memcmp(b, "ID3", 3) == 0 || (b[0] == 0xFF && (b[1] & 0xE0) == 0xE0)) ext = ".mp3";
        else if (std::memcmp(b, "RIFF", 4) == 0 && std::memcmp(b + 8, "WAVE", 4) == 0) ext = ".wav";
        else if (std::memcmp(b, "fLaC", 4) == 0) ext = ".flac";
        else if (std::memcmp(b, "OggS", 4) == 0) {
            ext = (to_lower(filename).find(".opus") != std::string::npos) ? ".opus" : ".ogg";
        } else if (std::memcmp(b + 4, "ftyp", 4) == 0) ext = ".m4a";
        else if (std::memcmp(b, "\x1a\x45\xdf\xa3", 4) == 0) ext = ".webm";
        if (ext.empty()) {
            if (http_status_out) *http_status_out = 415;
            if (error_out) *error_out = "only MP3, WAV, FLAC, OGG, OPUS, M4A, and WebM audio files are accepted";
            return nullptr;
        }
    }

    std::error_code ec;
    fs::path up_dir = config::data_dir() / "uploads";
    fs::create_directories(up_dir, ec);
    std::string uid = net::random_hex(8);
    fs::path dest = up_dir / (uid + ext);
    {
        std::ofstream ofs(dest, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (http_status_out) *http_status_out = 500;
            if (error_out) *error_out = "Failed to write uploaded file";
            return nullptr;
        }
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    if (http_status_out) *http_status_out = 201;
    json res = {
        {"id", uid},
        {"name", uid + ext},
        {"path", path_to_utf8(dest)},
        {"url", "/api/media/uploads/" + uid},
        {"bytes", bytes.size()},
        {"filename", sanitize_filename(filename)},
    };
    if (is_audio) res["kind"] = "audio";
    return res;
}

bool resolve_upload_file(const std::string& uid, fs::path& out_path, std::string& out_mime) {
    if (uid.empty() || uid.size() > 64) return false;
    for (char c : uid) {
        if (!std::isalnum(static_cast<unsigned char>(c))) return false;
    }
    fs::path up_dir = config::data_dir() / "uploads";
    std::error_code ec;
    if (!fs::is_directory(up_dir, ec)) return false;
    for (const auto& entry : fs::directory_iterator(up_dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (path_to_utf8(entry.path().stem()) == uid) {
            out_path = entry.path();
            out_mime = mime_for_media_path(out_path, true);
            return true;
        }
    }
    return false;
}

json start_media_job(const json& body,
                     std::function<void()> before_start_unload_llm,
                     std::string* error_out) {
    if (!body.is_object()) {
        if (error_out) *error_out = "Expected JSON object body";
        return nullptr;
    }

    auto jstr = [&](const char* k, const std::string& def = "") -> std::string {
        if (body.contains(k) && body[k].is_string()) return body[k].get<std::string>();
        return def;
    };

    std::string kind = to_lower(trim(jstr("type", jstr("kind", "image"))));
    if (kind == "audio") kind = "music";
    if (kind != "image" && kind != "video" && kind != "music") {
        if (error_out) *error_out = "type must be image, video, or music";
        return nullptr;
    }

    std::string prompt = trim(jstr("prompt", jstr("style", "")));
    std::string lyrics = jstr("lyrics", "");
    if (prompt.empty() && !(kind == "music" && !trim(lyrics).empty())) {
        if (error_out) *error_out = "prompt is required";
        return nullptr;
    }

    auto all_models = list_all_media_models();
    std::string want_model = trim(jstr("model", ""));
    const SdCheckpointInfo* chosen = nullptr;
    for (const auto& m : all_models) {
        if (!want_model.empty()) {
            if (m.name == want_model || m.file == want_model || path_to_utf8(m.path) == want_model ||
                to_lower(m.name) == to_lower(want_model)) {
                chosen = &m;
                break;
            }
        } else if (m.kind == kind && chosen == nullptr) {
            chosen = &m;
        }
    }
    if (!chosen) {
        if (error_out) {
            *error_out = want_model.empty()
                             ? ("No installed " + kind + " model found in ComfyUI")
                             : ("Unknown ComfyUI model: " + want_model);
        }
        return nullptr;
    }

    json params = body.contains("params") && body["params"].is_object() ? body["params"] : json::object();
    for (const char* top_k : {"width", "height", "steps", "cfg", "seed", "denoise", "frames", "fps",
                              "aspect", "upscale_to", "sampler", "scheduler", "duration", "bpm",
                              "audio_format", "planning", "temperature", "top_p", "top_k", "repetition_penalty"}) {
        if (body.contains(top_k) && !params.contains(top_k)) {
            params[top_k] = body[top_k];
        }
    }

    std::vector<std::pair<std::string, double>> loras;
    auto parse_loras_val = [&](const json& raw) {
        if (raw.is_array()) {
            for (const auto& it : raw) {
                if (it.is_string() && !trim(it.get<std::string>()).empty()) {
                    loras.emplace_back(trim(it.get<std::string>()), 1.0);
                } else if (it.is_object()) {
                    std::string ln = trim(it.value("name", it.value("file", "")));
                    double ls = it.value("strength", 1.0);
                    if (!ln.empty()) loras.emplace_back(ln, ls);
                }
            }
        }
    };
    if (body.contains("loras")) parse_loras_val(body["loras"]);
    else if (params.contains("loras")) parse_loras_val(params["loras"]);

    std::string upload_img_id = trim(jstr("image_id", jstr("upload_id", "")));
    std::string upload_aud_id = trim(jstr("audio_id", jstr("reference_audio_id", "")));

    fs::path local_img_path, local_aud_path;
    std::string dummy_mime;
    if (!upload_img_id.empty() && !resolve_upload_file(upload_img_id, local_img_path, dummy_mime)) {
        if (error_out) *error_out = "Unknown uploaded image: " + upload_img_id;
        return nullptr;
    }
    if (!upload_aud_id.empty() && !resolve_upload_file(upload_aud_id, local_aud_path, dummy_mime)) {
        if (error_out) *error_out = "Unknown uploaded audio: " + upload_aud_id;
        return nullptr;
    }

    SdCheckpointInfo model_copy = *chosen;
    std::string negative = jstr("negative", "");
    std::string job_id = net::random_hex(6);

    MediaJobRecord rec;
    rec.id = job_id;
    rec.type = kind;
    rec.model = model_copy.name;
    rec.prompt = prompt;
    rec.negative = negative;
    rec.lyrics = lyrics;
    rec.params = params;
    rec.status = "queued";
    rec.progress = 0;
    rec.step = "Queued";
    rec.created = unix_now_sec_f();

    json initial_pub;
    {
        std::lock_guard<std::mutex> lk(g_jobs_mutex);
        g_media_jobs[job_id] = rec;
        initial_pub = public_job_json(rec);
    }

    record_last_prompt(kind, prompt, negative, lyrics, model_copy.name, params);

    std::thread([job_id, model_copy, prompt, negative, lyrics, params, loras,
                 local_img_path, local_aud_path, before_start_unload_llm]() {
        auto update_job = [&](const std::string& st, int pct, const std::string& step,
                              const std::string& err = "", const std::vector<fs::path>& files = {}) {
            std::lock_guard<std::mutex> lk(g_jobs_mutex);
            auto it = g_media_jobs.find(job_id);
            if (it == g_media_jobs.end()) return;
            it->second.status = st;
            it->second.progress = pct;
            it->second.step = step;
            if (st == "running" && it->second.started_at <= 0.0) {
                it->second.started_at = unix_now_sec_f();
            }
            if (st == "done" || st == "error") {
                it->second.finished_at = unix_now_sec_f();
            }
            if (!err.empty()) it->second.error = err;
            if (!files.empty()) it->second.files = files;
        };

        std::lock_guard<std::mutex> run_lk(g_media_run_mutex);
        update_job("running", 3, "Preparing VRAM & starting ComfyUI");

        if (before_start_unload_llm) {
            try { before_start_unload_llm(); } catch (...) {}
        }

        std::string err;
        if (!ensure_comfy_ready(240, &err)) {
            update_job("error", 0, "Failed", err);
            return;
        }

        std::error_code ec;
        fs::path comfy_input = find_comfy_root() / "input";
        fs::create_directories(comfy_input, ec);

        std::string in_img_name, in_aud_name;
        if (!local_img_path.empty() && fs::is_regular_file(local_img_path, ec)) {
            in_img_name = "minillama_" + job_id + path_to_utf8(local_img_path.extension());
            fs::copy_file(local_img_path, comfy_input / in_img_name, fs::copy_options::overwrite_existing, ec);
        }
        if (!local_aud_path.empty() && fs::is_regular_file(local_aud_path, ec)) {
            in_aud_name = "minillama_" + job_id + path_to_utf8(local_aud_path.extension());
            fs::copy_file(local_aud_path, comfy_input / in_aud_name, fs::copy_options::overwrite_existing, ec);
        }

        json wf;
        std::string wf_err;
        if (!build_comfy_workflow(model_copy, prompt, negative, lyrics, in_img_name, in_aud_name,
                                  loras, params, "minillama", wf, wf_err)) {
            update_job("error", 0, "Failed", wf_err);
            return;
        }

        update_job("running", 12, "Submitting workflow to ComfyUI");
        std::string cid = net::random_hex(16);
        auto pr = net::http_post_json(
            "http://127.0.0.1:" + std::to_string(kComfyPort) + "/prompt",
            json{{"prompt", wf}, {"client_id", cid}},
            {},
            60000);
        if (!pr.ok()) {
            update_job("error", 0, "Failed", "ComfyUI rejected workflow (HTTP " + std::to_string(pr.status) + "): " + pr.body.substr(0, 400));
            return;
        }
        json pj = json::parse(pr.body, nullptr, false);
        std::string pid = pj.is_object() ? pj.value("prompt_id", "") : "";
        if (pid.empty()) {
            update_job("error", 0, "Failed", "ComfyUI response missing prompt_id");
            return;
        }

        const auto t0 = std::chrono::steady_clock::now();
        const auto deadline = t0 + std::chrono::minutes(60);
        fs::path primary_out = config::data_dir() / "outputs";
        fs::path alt_out = find_comfy_root() / "output";

        while (std::chrono::steady_clock::now() < deadline) {
            auto hr = net::http_get("http://127.0.0.1:" + std::to_string(kComfyPort) + "/history/" + pid, {}, 15000);
            if (hr.ok() && !hr.body.empty()) {
                json hj = json::parse(hr.body, nullptr, false);
                if (hj.is_object() && hj.contains(pid) && hj[pid].is_object()) {
                    const auto& h = hj[pid];
                    if (h.contains("status") && h["status"].is_object()) {
                        const auto& st = h["status"];
                        if (st.value("status_str", "") == "error") {
                            std::string emsg = "ComfyUI execution failed";
                            if (st.contains("messages") && st["messages"].is_array()) {
                                for (const auto& m : st["messages"]) {
                                    if (m.is_array() && m.size() >= 2 && m[0] == "execution_error" && m[1].is_object()) {
                                        emsg = "ComfyUI error: " + m[1].value("exception_message", emsg);
                                        break;
                                    }
                                }
                            }
                            update_job("error", 0, "Failed", emsg);
                            return;
                        }
                    }

                    std::vector<fs::path> out_files;
                    if (h.contains("outputs") && h["outputs"].is_object()) {
                        for (auto oit = h["outputs"].begin(); oit != h["outputs"].end(); ++oit) {
                            if (!oit.value().is_object()) continue;
                            for (const char* k : {"images", "videos", "gifs", "video", "audio", "audios"}) {
                                if (!oit.value().contains(k) || !oit.value()[k].is_array()) continue;
                                for (const auto& item : oit.value()[k]) {
                                    if (!item.is_object() || !item.contains("filename") || !item["filename"].is_string()) continue;
                                    std::string fn = item["filename"].get<std::string>();
                                    std::string sub = item.value("subfolder", "");
                                    fs::path p1 = sub.empty() ? (primary_out / utf8_to_path(fn)) : (primary_out / utf8_to_path(sub) / utf8_to_path(fn));
                                    fs::path p2 = sub.empty() ? (alt_out / utf8_to_path(fn)) : (alt_out / utf8_to_path(sub) / utf8_to_path(fn));
                                    if (fs::is_regular_file(p1, ec)) out_files.push_back(p1);
                                    else if (fs::is_regular_file(p2, ec)) out_files.push_back(p2);
                                    else out_files.push_back(p1);
                                }
                            }
                        }
                    }
                    bool completed = h.contains("status") && h["status"].is_object() && h["status"].value("completed", false);
                    if (!out_files.empty() || completed) {
                        update_job("done", 100, "Done", "", out_files);
                        return;
                    }
                }
            }
            double secs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() / 1000.0;
            int pct = std::clamp(15 + static_cast<int>((secs / 45.0) * 80.0), 15, 95);
            update_job("running", pct, "Generating via ComfyUI");
            std::this_thread::sleep_for(std::chrono::milliseconds(850));
        }

        update_job("error", 0, "Failed", "ComfyUI generation timed out");
    }).detach();

    return initial_pub;
}

json list_media_jobs_json() {
    std::lock_guard<std::mutex> lk(g_jobs_mutex);
    std::vector<json> rows;
    rows.reserve(g_media_jobs.size());
    for (const auto& [id, j] : g_media_jobs) {
        rows.push_back(public_job_json(j));
    }
    std::sort(rows.begin(), rows.end(), [](const json& a, const json& b) {
        return a.value("created", 0.0) > b.value("created", 0.0);
    });
    json arr = json::array();
    for (auto& r : rows) arr.push_back(std::move(r));
    return json{{"jobs", arr}};
}

json get_media_job_json(const std::string& job_id) {
    std::lock_guard<std::mutex> lk(g_jobs_mutex);
    auto it = g_media_jobs.find(job_id);
    if (it == g_media_jobs.end()) return nullptr;
    return public_job_json(it->second);
}

bool resolve_media_job_file(const std::string& job_id, int index, fs::path& out_path, std::string& out_mime) {
    fs::path p;
    {
        std::lock_guard<std::mutex> lk(g_jobs_mutex);
        auto it = g_media_jobs.find(job_id);
        if (it == g_media_jobs.end()) return false;
        if (index < 0 || static_cast<size_t>(index) >= it->second.files.size()) return false;
        p = it->second.files[static_cast<size_t>(index)];
    }
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) return false;
    out_path = p;
    out_mime = mime_for_media_path(p);
    return true;
}

} // namespace minillama::comfy
