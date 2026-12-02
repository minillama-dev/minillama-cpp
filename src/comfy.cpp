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

#include "minillama/comfy.hpp"
#include "minillama/config.hpp"
#include "minillama/embedded_python.hpp"
#include "minillama/net.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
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

fs::path find_comfy_root() {
    std::error_code ec;
    const std::vector<fs::path> candidates = {
        config::comfy_dir(),
        config::comfy_dir() / "ComfyUI",
        config::data_dir() / "comfyui",
        config::data_dir() / "engines" / "ComfyUI_windows_portable" / "ComfyUI",
        config::data_dir() / "engines" / "ComfyUI",
    };
    for (const auto& c : candidates) {
        if (fs::is_regular_file(c / "main.py", ec)) {
            return c;
        }
    }
    return config::comfy_dir();
}

fs::path find_comfy_python(const fs::path& comfy_root) {
    std::error_code ec;
#ifdef _WIN32
    fs::path emb = config::embedded_python_dir() / "python.exe";
    if (fs::is_regular_file(emb, ec)) {
        return emb;
    }
    // Check portable ComfyUI embedded python next to comfy_root
    fs::path portable = comfy_root.parent_path() / "python_embeded" / "python.exe";
    if (fs::is_regular_file(portable, ec)) {
        return portable;
    }
    fs::path venv = comfy_root / "venv" / "Scripts" / "python.exe";
    if (fs::is_regular_file(venv, ec)) {
        return venv;
    }
    return emb;
#else
    auto py_st = embedded_python::status();
    if (!py_st.python_exe.empty() && fs::is_regular_file(py_st.python_exe, ec)) {
        return py_st.python_exe;
    }
    fs::path emb = config::embedded_python_dir() / "bin" / "python3";
    if (fs::is_regular_file(emb, ec)) {
        return emb;
    }
    fs::path venv = comfy_root / "venv" / "bin" / "python3";
    if (fs::is_regular_file(venv, ec)) {
        return venv;
    }
    return !py_st.python_exe.empty() ? py_st.python_exe : emb;
#endif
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

bool is_checkpoint_ext(const std::string& ext_lower) {
    return ext_lower == ".safetensors" || ext_lower == ".ckpt" || ext_lower == ".gguf";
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

} // namespace

std::vector<SdCheckpointInfo> list_sd_checkpoints() {
    std::vector<fs::path> scan_dirs;
    scan_dirs.push_back(config::comfy_dir() / "models" / "checkpoints");
    scan_dirs.push_back(config::comfy_dir() / "ComfyUI" / "models" / "checkpoints");
    scan_dirs.push_back(config::data_dir() / "comfyui" / "models" / "checkpoints");
    scan_dirs.push_back(config::data_dir() / "engines" / "ComfyUI_windows_portable" / "ComfyUI" / "models" / "checkpoints");
    scan_dirs.push_back(config::data_dir() / "engines" / "ComfyUI" / "models" / "checkpoints");

    std::vector<fs::path> yaml_roots = {
        config::comfy_dir(),
        config::comfy_dir() / "ComfyUI",
        config::data_dir() / "engines" / "ComfyUI_windows_portable" / "ComfyUI",
        config::data_dir() / "engines" / "ComfyUI",
    };
    for (const auto& yr : yaml_roots) {
        fs::path yml = yr / "extra_model_paths.yaml";
        std::error_code yec;
        if (!fs::is_regular_file(yml, yec)) continue;
        std::ifstream yfs(yml);
        std::string line, cur_base;
        while (std::getline(yfs, line)) {
            std::string t = trim(line);
            if (t.empty() || t[0] == '#') continue;
            bool indented = !line.empty() && (line[0] == ' ' || line[0] == '\t');
            if (!indented && t.back() == ':') {
                cur_base.clear();
                continue;
            }
            size_t col = t.find(':');
            if (col == std::string::npos) continue;
            std::string k = to_lower(trim(t.substr(0, col)));
            std::string v = trim(t.substr(col + 1));
            if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
                v = v.substr(1, v.size() - 2);
            }
            if (k == "base_path") {
                cur_base = v;
            } else if (k == "checkpoints" && !v.empty()) {
                fs::path vp = utf8_to_path(v);
                if (!cur_base.empty() && vp.is_relative()) {
                    vp = utf8_to_path(cur_base) / vp;
                }
                scan_dirs.push_back(vp);
            }
        }
    }

    json cfg = config::load_config();
    std::string custom_dir = trim(config::get_string(cfg, "comfy_models_dir"));
    if (!custom_dir.empty()) {
        fs::path custom_path = utf8_to_path(custom_dir);
        scan_dirs.push_back(custom_path / "checkpoints");
        scan_dirs.push_back(custom_path);
    }

    std::set<std::string> seen_dirs;
    std::set<std::string> seen_files;
    std::vector<SdCheckpointInfo> results;
    std::error_code ec;

    for (const auto& dir : scan_dirs) {
        if (dir.empty() || !fs::is_directory(dir, ec)) {
            continue;
        }
        fs::path canon_dir = fs::weakly_canonical(dir, ec);
        if (ec) canon_dir = dir;
        std::string dir_key = to_lower(path_to_utf8(canon_dir));
        if (!seen_dirs.insert(dir_key).second) {
            continue;
        }

        auto it_opts = fs::directory_options::skip_permission_denied;
        for (fs::recursive_directory_iterator it(canon_dir, it_opts, ec), end; it != end && !ec; it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            fs::path p = it->path();
            std::string ext = to_lower(path_to_utf8(p.extension()));
            if (!is_checkpoint_ext(ext)) continue;

            std::string fname = path_to_utf8(p.filename());
            if (fname.empty() || fname[0] == '.') continue;
            std::string fl = to_lower(fname);
            if (fl.find("yue2") != std::string::npos ||
                fl.find("acestep") != std::string::npos ||
                fl.find("ace_step") != std::string::npos ||
                fl.find("ace-step") != std::string::npos ||
                fl.find("wan2") != std::string::npos ||
                fl.find("ltx") != std::string::npos) {
                continue;
            }

            fs::path canon_file = fs::weakly_canonical(p, ec);
            if (ec) canon_file = p;
            std::string file_key = to_lower(path_to_utf8(canon_file));
            if (!seen_files.insert(file_key).second) {
                continue;
            }

            uint64_t sz = fs::file_size(p, ec);
            if (ec) sz = 0;

            fs::path rel = fs::relative(p, canon_dir, ec);
            std::string rel_str = ec ? fname : path_to_utf8(rel);
            std::replace(rel_str.begin(), rel_str.end(), '\\', '/');

            SdCheckpointInfo info;
            info.name = path_to_utf8(p.stem());
            info.file = rel_str;
            info.path = canon_file;
            info.kind = "image";
            info.family = classify_sd_family(to_lower(rel_str), sz);
            info.size_bytes = sz;
            results.push_back(std::move(info));
        }
    }

    std::sort(results.begin(), results.end(), [](const SdCheckpointInfo& a, const SdCheckpointInfo& b) {
        return to_lower(a.name) < to_lower(b.name);
    });
    return results;
}

json list_sd_checkpoints_json() {
    auto items = list_sd_checkpoints();
    json arr = json::array();
    for (const auto& c : items) {
        double gb = std::round((static_cast<double>(c.size_bytes) / 1e9) * 100.0) / 100.0;
        arr.push_back(json{
            {"name", c.name},
            {"file", c.file},
            {"path", path_to_utf8(c.path)},
            {"kind", c.kind},
            {"family", c.family},
            {"size_bytes", c.size_bytes},
            {"gb", gb},
        });
    }
    return arr;
}

json comfy_status_json() {
    std::error_code ec;
    fs::path comfy_root = find_comfy_root();
    bool installed = fs::is_regular_file(comfy_root / "main.py", ec);
    auto py = embedded_python::status();
    bool running = probe_localhost_port(kComfyPort, 200);
    if (!running) {
        std::lock_guard<std::mutex> lk(g_proc_mutex);
        // Clean up exited handle if needed
        is_comfy_process_alive_locked();
    }

    size_t ckpt_count = list_sd_checkpoints().size();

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
        {"python_installed", py.installed},
        {"python_ready", py.installed && py.pip_ready},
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
    if (!fs::is_regular_file(py_exe, ec)) {
        if (error_out) *error_out = "Embedded Python is not installed at " + path_to_utf8(py_exe);
        return false;
    }

    std::lock_guard<std::mutex> lk(g_proc_mutex);
    if (is_comfy_process_alive_locked()) {
        return true;
    }

    fs::path logs_dir = config::logs_dir();
    fs::create_directories(logs_dir, ec);
    fs::path log_file = logs_dir / "comfyui.log";

    std::vector<std::string> args = {
        path_to_utf8(main_py),
        "--listen", "127.0.0.1",
        "--port", std::to_string(kComfyPort),
        "--disable-auto-launch",
    };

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
    std::wstring cwd_w = comfy_root.wstring();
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
    const std::string cwd_str = path_to_utf8(comfy_root);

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

void stop_comfy_server() {
    std::lock_guard<std::mutex> lk(g_proc_mutex);
#ifdef _WIN32
    if (g_comfy_process != nullptr) {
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

        fs::path dest_dir = config::comfy_dir() / "models" / resolved.folder;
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

} // namespace minillama::comfy
