#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "minillama/embedded_python.hpp"
#include "minillama/config.hpp"
#include "minillama/net.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace minillama::embedded_python {

namespace {

#ifdef _WIN32
constexpr const char* kPythonVersion = "3.11.9";
constexpr const char* kPythonZipUrl =
    "https://www.python.org/ftp/python/3.11.9/python-3.11.9-embed-amd64.zip";
constexpr const char* kGetPipUrl = "https://bootstrap.pypa.io/get-pip.py";
#else
constexpr const char* kPythonVersion = "3.11.11";
#if defined(__APPLE__)
  #if defined(__aarch64__) || defined(__arm64__)
constexpr const char* kStandaloneTriple = "aarch64-apple-darwin";
  #else
constexpr const char* kStandaloneTriple = "x86_64-apple-darwin";
  #endif
#else
  #if defined(__aarch64__) || defined(__arm64__)
constexpr const char* kStandaloneTriple = "aarch64-unknown-linux-gnu";
  #else
constexpr const char* kStandaloneTriple = "x86_64-unknown-linux-gnu";
  #endif
#endif
constexpr const char* kGetPipUrl = "https://bootstrap.pypa.io/get-pip.py";
#endif

struct InstallState {
    bool installing = false;
    std::string state = "not_installed";
    int progress = 0;
    std::string message;
    std::string error;
    std::string version;
};

std::mutex g_mutex;
std::condition_variable g_cv;
InstallState g_state;

std::string path_to_utf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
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

std::string tail_text(const std::string& text, size_t max_chars = 1200) {
    if (text.size() <= max_chars) return text;
    return text.substr(text.size() - max_chars);
}

#ifdef _WIN32
int run_process_w(const fs::path& exe_path,
                  const std::vector<std::string>& args,
                  std::string* output_out,
                  const fs::path& working_dir) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE h_read = nullptr;
    HANDLE h_write = nullptr;
    if (!CreatePipe(&h_read, &h_write, &sa, 0)) {
        if (output_out) *output_out = "CreatePipe failed";
        return -1;
    }
    SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmdline = quote_win_arg(exe_path.wstring());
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
    std::wstring cwd_w;
    const wchar_t* cwd_ptr = nullptr;
    if (!working_dir.empty()) {
        cwd_w = working_dir.wstring();
        cwd_ptr = cwd_w.c_str();
    }

    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(L'\0');

    BOOL ok = CreateProcessW(
        exe_path.empty() ? nullptr : exe_path.c_str(),
        cmd_buf.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        cwd_ptr,
        &si,
        &pi);

    CloseHandle(h_write);
    h_write = nullptr;

    if (!ok) {
        DWORD err = GetLastError();
        CloseHandle(h_read);
        if (output_out) {
            *output_out = "CreateProcessW failed (error " + std::to_string(err) + ")";
        }
        return -1;
    }

    std::string captured;
    char buf[4096];
    DWORD bytes_read = 0;
    while (ReadFile(h_read, buf, sizeof(buf), &bytes_read, nullptr) && bytes_read > 0) {
        captured.append(buf, bytes_read);
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);

    CloseHandle(h_read);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (output_out) {
        *output_out = std::move(captured);
    }
    return static_cast<int>(exit_code);
}

bool check_pip_ready(const fs::path& root) {
    std::error_code ec;
    if (fs::is_directory(root / "Lib" / "site-packages" / "pip", ec)) {
        return true;
    }
    if (fs::is_regular_file(root / "Scripts" / "pip.exe", ec)) {
        return true;
    }
    return false;
}

bool patch_pth_file(const fs::path& root, std::string& err_out) {
    std::error_code ec;
    fs::path pth_path = root / "python311._pth";
    if (!fs::is_regular_file(pth_path, ec)) {
        // Fallback: look for any python*._pth in root
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            auto name = entry.path().filename().string();
            if (name.size() > 5 && name.rfind("._pth") == name.size() - 5) {
                pth_path = entry.path();
                break;
            }
        }
    }

    std::vector<std::string> lines;
    if (fs::is_regular_file(pth_path, ec)) {
        std::ifstream ifs(pth_path);
        if (!ifs) {
            err_out = "Failed to open " + path_to_utf8(pth_path) + " for reading";
            return false;
        }
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            lines.push_back(line);
        }
    } else {
        pth_path = root / "python311._pth";
        lines.push_back("python311.zip");
        lines.push_back(".");
    }

    bool has_dot = false;
    bool has_site_packages = false;
    bool has_import_site = false;

    for (auto& ln : lines) {
        std::string trimmed = ln;
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
            trimmed.erase(trimmed.begin());
        }
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
            trimmed.pop_back();
        }
        if (trimmed == ".") {
            has_dot = true;
        } else if (trimmed == "Lib/site-packages" || trimmed == "Lib\\site-packages") {
            has_site_packages = true;
        } else if (trimmed == "#import site" || trimmed == "# import site") {
            ln = "import site";
            has_import_site = true;
        } else if (trimmed == "import site") {
            has_import_site = true;
        }
    }

    std::vector<std::string> final_lines;
    final_lines.reserve(lines.size() + 3);
    for (const auto& ln : lines) {
        if (ln == "import site") {
            if (!has_dot) {
                final_lines.push_back(".");
                has_dot = true;
            }
            if (!has_site_packages) {
                final_lines.push_back("Lib/site-packages");
                has_site_packages = true;
            }
        }
        final_lines.push_back(ln);
    }
    if (!has_dot) final_lines.push_back(".");
    if (!has_site_packages) final_lines.push_back("Lib/site-packages");
    if (!has_import_site) final_lines.push_back("import site");

    std::ofstream ofs(pth_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        err_out = "Failed to write " + path_to_utf8(pth_path);
        return false;
    }
    for (const auto& ln : final_lines) {
        ofs << ln << "\r\n";
    }
    ofs.close();

    fs::create_directories(root / "Lib" / "site-packages", ec);
    return true;
}
#else
fs::path find_posix_python_exe(const fs::path& root) {
    std::error_code ec;
    fs::path direct = root / "bin" / "python3";
    if (fs::is_regular_file(direct, ec)) {
        return direct;
    }
    fs::path nested = root / "python" / "bin" / "python3";
    if (fs::is_regular_file(nested, ec)) {
        return nested;
    }
    return direct;
}

int run_process_posix(const fs::path& exe_path,
                      const std::vector<std::string>& args,
                      std::string* output_out,
                      const fs::path& working_dir) {
    int pipefd[2] = {-1, -1};
    if (::pipe(pipefd) != 0) {
        if (output_out) *output_out = "pipe() failed: " + std::string(std::strerror(errno));
        return -1;
    }

    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(path_to_utf8(exe_path));
    for (const auto& a : args) {
        argv_storage.push_back(a);
    }

    std::vector<char*> c_argv;
    c_argv.reserve(argv_storage.size() + 1);
    for (auto& a : argv_storage) {
        c_argv.push_back(a.data());
    }
    c_argv.push_back(nullptr);

    const std::string cwd_str = working_dir.empty() ? std::string() : path_to_utf8(working_dir);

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
        if (pipefd[1] > STDERR_FILENO) {
            ::close(pipefd[1]);
        }
        if (!cwd_str.empty()) {
            (void)::chdir(cwd_str.c_str());
        }
        ::execvp(c_argv[0], c_argv.data());
        _exit(127);
    }

    ::close(pipefd[1]);

    std::string captured;
    char buf[4096];
    for (;;) {
        ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if (n > 0) {
            captured.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    ::close(pipefd[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    if (output_out) {
        *output_out = std::move(captured);
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

bool check_pip_ready(const fs::path& root) {
    std::error_code ec;
    if (fs::is_directory(root / "lib" / "python3.11" / "site-packages" / "pip", ec) ||
        fs::is_regular_file(root / "bin" / "pip3", ec) ||
        fs::is_regular_file(root / "bin" / "pip", ec)) {
        return true;
    }
    if (fs::is_directory(root / "python" / "lib" / "python3.11" / "site-packages" / "pip", ec) ||
        fs::is_regular_file(root / "python" / "bin" / "pip3", ec) ||
        fs::is_regular_file(root / "python" / "bin" / "pip", ec)) {
        return true;
    }
    return false;
}
#endif

void update_progress(int pct, const std::string& msg) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_state.progress = std::clamp(pct, 0, 100);
    g_state.message = msg;
}

bool execute_install(std::string* error_out) {
    auto fail = [&](const std::string& msg) -> bool {
        config::log_error("embedded_python", msg);
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_state.installing = false;
            g_state.state = "error";
            g_state.progress = 0;
            g_state.message = "Embedded Python install failed";
            g_state.error = msg;
        }
        g_cv.notify_all();
        if (error_out) *error_out = msg;
        return false;
    };

    const fs::path root = config::embedded_python_dir();
    std::error_code ec;

    fs::create_directories(root, ec);
    if (ec) {
        return fail("Failed to create embedded Python directory: " + ec.message());
    }

#ifdef _WIN32
    const fs::path exe = root / "python.exe";

    if (fs::is_regular_file(exe, ec) && check_pip_ready(root)) {
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_state.installing = false;
            g_state.state = "ready";
            g_state.progress = 100;
            g_state.version = kPythonVersion;
            g_state.message = "Embedded Python 3.11.9 is already installed and ready.";
            g_state.error.clear();
        }
        g_cv.notify_all();
        return true;
    }

    // 1. Download embeddable zip if python.exe is not present
    if (!fs::is_regular_file(exe, ec)) {
        update_progress(10, "Downloading Python 3.11.9 embeddable archive...");
        config::log_info("embedded_python", std::string("Downloading ") + kPythonZipUrl);
        fs::path zip_path = root / "python-3.11.9-embed-amd64.zip";
        std::string dl_err;
        bool dl_ok = net::download_file(
            kPythonZipUrl,
            zip_path,
            {},
            [](uint64_t downloaded, uint64_t total, const std::string&) {
                int pct = 10;
                if (total > 0) {
                    pct = 10 + static_cast<int>((downloaded * 35ULL) / total);
                    pct = std::clamp(pct, 10, 45);
                }
                std::ostringstream oss;
                oss << "Downloading Python 3.11.9 (" << (downloaded / (1024 * 1024)) << " MB";
                if (total > 0) {
                    oss << " / " << (total / (1024 * 1024)) << " MB";
                }
                oss << ")...";
                update_progress(pct, oss.str());
            },
            &dl_err);
        if (!dl_ok) {
            return fail("Failed to download Python 3.11.9 zip: " + dl_err);
        }

        // 2. Extract via PowerShell Expand-Archive
        update_progress(50, "Extracting Python 3.11.9 archive...");
        std::string ps_cmd = "Expand-Archive -LiteralPath '" +
                             escape_ps_single_quoted(path_to_utf8(zip_path)) +
                             "' -DestinationPath '" +
                             escape_ps_single_quoted(path_to_utf8(root)) +
                             "' -Force";
        std::string ps_out;
        fs::path ps_exe = "C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
        if (!fs::is_regular_file(ps_exe, ec)) {
            ps_exe = "powershell.exe";
        }
        int rc = run_process_w(
            ps_exe,
            {"-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", ps_cmd},
            &ps_out,
            root);
        fs::remove(zip_path, ec);
        if (rc != 0 || !fs::is_regular_file(exe, ec)) {
            return fail("Failed to extract Python 3.11.9 archive (exit " +
                        std::to_string(rc) + "): " + tail_text(ps_out, 500));
        }
    }

    // 3. Patch python311._pth to enable site-packages
    update_progress(60, "Enabling site-packages in python311._pth...");
    std::string pth_err;
    if (!patch_pth_file(root, pth_err)) {
        return fail(pth_err);
    }

    // 4. Download & install pip if not already ready
    if (!check_pip_ready(root)) {
        update_progress(65, "Downloading get-pip.py...");
        fs::path get_pip = root / "get-pip.py";
        std::string pip_dl_err;
        bool pip_dl_ok = net::download_file(
            kGetPipUrl,
            get_pip,
            {},
            [](uint64_t downloaded, uint64_t total, const std::string&) {
                int pct = 65;
                if (total > 0) {
                    pct = 65 + static_cast<int>((downloaded * 10ULL) / total);
                    pct = std::clamp(pct, 65, 75);
                }
                update_progress(pct, "Downloading get-pip.py...");
            },
            &pip_dl_err);
        if (!pip_dl_ok) {
            return fail("Failed to download get-pip.py: " + pip_dl_err);
        }

        update_progress(78, "Bootstrapping pip in Embedded Python 3.11.9...");
        config::log_info("embedded_python", "Running get-pip.py in " + path_to_utf8(root));
        std::string pip_out;
        int pip_rc = run_embedded_python({"get-pip.py", "--no-warn-script-location"}, &pip_out, root);
        fs::remove(get_pip, ec);
        if (pip_rc != 0) {
            return fail("get-pip.py failed (exit " + std::to_string(pip_rc) + "): " +
                        tail_text(pip_out, 800));
        }
    }

    const bool pip_ok = check_pip_ready(root);
    if (!pip_ok) {
        return fail("pip installation completed but Lib/site-packages/pip was not found");
    }

    config::log_info("embedded_python", "Embedded Python 3.11.9 ready at " + path_to_utf8(root));
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_state.installing = false;
        g_state.state = "ready";
        g_state.progress = 100;
        g_state.version = kPythonVersion;
        g_state.message = "Embedded Python 3.11.9 and pip are ready.";
        g_state.error.clear();
    }
    g_cv.notify_all();
    return true;
#else
    fs::path exe = find_posix_python_exe(root);

    if (fs::is_regular_file(exe, ec) && check_pip_ready(root)) {
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            g_state.installing = false;
            g_state.state = "ready";
            g_state.progress = 100;
            g_state.version = kPythonVersion;
            g_state.message = std::string("Embedded Python ") + kPythonVersion + " is already installed and ready.";
            g_state.error.clear();
        }
        g_cv.notify_all();
        return true;
    }

    // 1. Download astral-sh/python-build-standalone relocatable CPython 3.11 archive
    if (!fs::is_regular_file(exe, ec)) {
        const std::string tarball_name =
            std::string("cpython-3.11.11+20250115-") + kStandaloneTriple + "-install_only_stripped.tar.gz";
        const std::string tarball_url =
            std::string("https://github.com/astral-sh/python-build-standalone/releases/download/20250115/"
                        "cpython-3.11.11%2B20250115-") +
            kStandaloneTriple + "-install_only_stripped.tar.gz";

        update_progress(10, std::string("Downloading standalone Python ") + kPythonVersion + " archive...");
        config::log_info("embedded_python", "Downloading " + tarball_url);
        fs::path tar_path = root / tarball_name;
        std::string dl_err;
        bool dl_ok = net::download_file(
            tarball_url,
            tar_path,
            {{"User-Agent", std::string("MiniLlama/") + config::kVersion}},
            [](uint64_t downloaded, uint64_t total, const std::string&) {
                int pct = 10;
                if (total > 0) {
                    pct = 10 + static_cast<int>((downloaded * 40ULL) / total);
                    pct = std::clamp(pct, 10, 50);
                }
                std::ostringstream oss;
                oss << "Downloading Python " << kPythonVersion << " (" << (downloaded / (1024 * 1024)) << " MB";
                if (total > 0) {
                    oss << " / " << (total / (1024 * 1024)) << " MB";
                }
                oss << ")...";
                update_progress(pct, oss.str());
            },
            &dl_err);
        if (!dl_ok) {
            return fail("Failed to download standalone Python archive: " + dl_err);
        }

        // 2. Extract via tar -xzf with --strip-components=1 so bin/python3 sits in root
        update_progress(55, std::string("Extracting Python ") + kPythonVersion + " archive...");
        std::string tar_out;
        int rc = run_process_posix(
            "tar",
            {"-xzf", path_to_utf8(tar_path), "-C", path_to_utf8(root), "--strip-components=1"},
            &tar_out,
            root);
        fs::remove(tar_path, ec);
        exe = find_posix_python_exe(root);
        if (rc != 0 || !fs::is_regular_file(exe, ec)) {
            return fail("Failed to extract standalone Python archive (exit " +
                        std::to_string(rc) + "): " + tail_text(tar_out, 500));
        }
        if (::access(exe.c_str(), X_OK) != 0) {
            ::chmod(exe.c_str(), 0755);
        }
    }

    // 3. Ensure pip is available
    if (!check_pip_ready(root)) {
        update_progress(70, "Bootstrapping pip with ensurepip...");
        std::string ensure_out;
        (void)run_embedded_python({"-m", "ensurepip", "--upgrade"}, &ensure_out, root);
    }
    if (!check_pip_ready(root)) {
        update_progress(75, "Downloading get-pip.py...");
        fs::path get_pip = root / "get-pip.py";
        std::string pip_dl_err;
        bool pip_dl_ok = net::download_file(kGetPipUrl, get_pip, {}, nullptr, &pip_dl_err);
        if (!pip_dl_ok) {
            return fail("Failed to download get-pip.py: " + pip_dl_err);
        }
        update_progress(82, "Bootstrapping pip in Embedded Python...");
        std::string pip_out;
        int pip_rc = run_embedded_python({"get-pip.py", "--no-warn-script-location"}, &pip_out, root);
        fs::remove(get_pip, ec);
        if (pip_rc != 0) {
            return fail("get-pip.py failed (exit " + std::to_string(pip_rc) + "): " +
                        tail_text(pip_out, 800));
        }
    }

    if (!check_pip_ready(root)) {
        return fail("pip installation completed but pip was not found in embedded Python");
    }

    config::log_info("embedded_python", std::string("Embedded Python ") + kPythonVersion +
                     " ready at " + path_to_utf8(root));
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        g_state.installing = false;
        g_state.state = "ready";
        g_state.progress = 100;
        g_state.version = kPythonVersion;
        g_state.message = std::string("Embedded Python ") + kPythonVersion + " and pip are ready.";
        g_state.error.clear();
    }
    g_cv.notify_all();
    return true;
#endif
}

} // namespace

PythonRuntimeInfo status() {
    PythonRuntimeInfo info;
    info.root_dir = config::embedded_python_dir();
#ifdef _WIN32
    info.python_exe = info.root_dir / "python.exe";
#else
    info.python_exe = find_posix_python_exe(info.root_dir);
#endif

    std::error_code ec;
    info.installed = fs::is_regular_file(info.python_exe, ec);
    bool from_comfy_portable = false;
#ifdef _WIN32
    if (!info.installed) {
        fs::path comfy_py_dir = config::engines_dir() / "ComfyUI_windows_portable" / "python_embeded";
        fs::path comfy_py_exe = comfy_py_dir / "python.exe";
        if (fs::is_regular_file(comfy_py_exe, ec)) {
            info.root_dir = comfy_py_dir;
            info.python_exe = comfy_py_exe;
            info.installed = true;
            from_comfy_portable = true;
        }
    }
#endif
    info.pip_ready = info.installed && check_pip_ready(info.root_dir);

    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_state.installing) {
        info.state = "installing";
        info.progress = g_state.progress;
        info.message = g_state.message;
        info.error = g_state.error;
        info.version = info.installed ? kPythonVersion : g_state.version;
        return info;
    }

    if (info.installed) {
        info.version = from_comfy_portable ? "embedded (ComfyUI portable)" : kPythonVersion;
        if (info.pip_ready) {
            info.state = "ready";
            info.progress = 100;
            info.message = g_state.message.empty()
                               ? (from_comfy_portable
                                      ? std::string("Using ComfyUI portable embedded Python")
                                      : (std::string("Embedded Python ") + kPythonVersion + " ready"))
                               : g_state.message;
            info.error.clear();
        } else if (g_state.state == "error") {
            info.state = "error";
            info.progress = 0;
            info.message = g_state.message;
            info.error = g_state.error;
        } else {
            info.state = "ready";
            info.progress = 80;
            info.message = "Embedded Python installed (pip not yet installed)";
            info.error.clear();
        }
        return info;
    }

    if (g_state.state == "error") {
        info.state = "error";
        info.progress = 0;
        info.message = g_state.message;
        info.error = g_state.error;
        return info;
    }

    info.state = "not_installed";
    info.progress = 0;
    info.message = std::string("Optional Embedded Python ") + kPythonVersion + " is not installed";
    return info;
}

json status_json() {
    PythonRuntimeInfo st = status();
    return json{
        {"installed", st.installed},
        {"pip_ready", st.pip_ready},
        {"version", st.version},
        {"root_dir", path_to_utf8(st.root_dir)},
        {"python_exe", path_to_utf8(st.python_exe)},
        {"state", st.state},
        {"progress", st.progress},
        {"message", st.message},
        {"error", st.error},
    };
}

bool start_install(bool blocking, std::string* error_out) {
    {
        std::unique_lock<std::mutex> lk(g_mutex);
        if (g_state.installing) {
            if (!blocking) {
                return true;
            }
            g_cv.wait(lk, [] { return !g_state.installing; });
            if (g_state.state == "ready") {
                return true;
            }
            if (error_out) {
                *error_out = g_state.error.empty() ? "Embedded Python install failed" : g_state.error;
            }
            return false;
        }
        g_state.installing = true;
        g_state.state = "installing";
        g_state.progress = 5;
        g_state.message = std::string("Starting Embedded Python ") + kPythonVersion + " installation...";
        g_state.error.clear();
    }

    if (blocking) {
        return execute_install(error_out);
    }

    std::thread([]() {
        execute_install(nullptr);
    }).detach();
    return true;
}

int run_embedded_python(const std::vector<std::string>& args,
                        std::string* output_out,
                        const fs::path& working_dir) {
#ifdef _WIN32
    fs::path exe = config::embedded_python_dir() / "python.exe";
#else
    fs::path exe = find_posix_python_exe(config::embedded_python_dir());
#endif
    std::error_code ec;
    if (!fs::is_regular_file(exe, ec)) {
        if (output_out) {
            *output_out = "Embedded Python is not installed at " + path_to_utf8(exe);
        }
        return -1;
    }
    fs::path cwd = working_dir.empty() ? config::embedded_python_dir() : working_dir;
#ifdef _WIN32
    return run_process_w(exe, args, output_out, cwd);
#else
    return run_process_posix(exe, args, output_out, cwd);
#endif
}

bool pip_install(const std::vector<std::string>& packages, std::string* error_out) {
    if (packages.empty()) {
        return true;
    }
#ifdef _WIN32
    fs::path exe = config::embedded_python_dir() / "python.exe";
#else
    fs::path exe = find_posix_python_exe(config::embedded_python_dir());
#endif
    std::error_code ec;
    if (!fs::is_regular_file(exe, ec)) {
        if (error_out) *error_out = "Embedded Python is not installed";
        return false;
    }

    std::vector<std::string> args;
    args.reserve(packages.size() + 4);
    args.push_back("-m");
    args.push_back("pip");
    args.push_back("install");
    args.push_back("--no-warn-script-location");
    for (const auto& pkg : packages) {
        args.push_back(pkg);
    }

    std::string out;
    int rc = run_embedded_python(args, &out, config::embedded_python_dir());
    if (rc != 0) {
        std::string msg = "pip install failed (exit " + std::to_string(rc) + "): " + tail_text(out, 1000);
        config::log_error("embedded_python", msg);
        if (error_out) *error_out = msg;
        return false;
    }
    return true;
}

} // namespace minillama::embedded_python
