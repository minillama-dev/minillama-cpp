#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "minillama/engines.hpp"
#include "minillama/config.hpp"
#include "minillama/hw.hpp"
#include "minillama/models.hpp"
#include "minillama/net.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace minillama::engines {

namespace {

std::string path_to_utf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

fs::path utf8_to_path(const std::string& s) {
    std::u8string u8(reinterpret_cast<const char8_t*>(s.data()), s.size());
    return fs::path(u8);
}

#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}
#endif

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

bool starts_with_ci(const std::string& s, const std::string& prefix) {
    if (prefix.size() > s.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool ends_with_ci(const std::string& s, const std::string& suffix) {
    if (suffix.size() > s.size()) return false;
    const size_t offset = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

#ifdef _WIN32
// Windows CommandLineToArgvW-compliant argument quoting.
std::wstring quote_win32_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out;
    out.push_back(L'"');
    for (size_t i = 0; i < arg.size(); ++i) {
        size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back(L'"');
    return out;
}

std::wstring build_command_line(const std::vector<std::wstring>& args) {
    std::wstring cmd;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) cmd.push_back(L' ');
        cmd += quote_win32_arg(args[i]);
    }
    return cmd;
}
#endif

std::vector<std::string> split_extra_args(const std::string& extra) {
    std::vector<std::string> args;
    std::string cur;
    bool in_single = false;
    bool in_double = false;
    bool has_token = false;

    for (size_t i = 0; i < extra.size(); ++i) {
        const char c = extra[i];
        if (in_single) {
            if (c == '\'') {
                in_single = false;
            } else {
                cur.push_back(c);
            }
        } else if (in_double) {
            if (c == '\\' && i + 1 < extra.size() && (extra[i + 1] == '"' || extra[i + 1] == '\\')) {
                cur.push_back(extra[++i]);
            } else if (c == '"') {
                in_double = false;
            } else {
                cur.push_back(c);
            }
        } else {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (has_token) {
                    args.push_back(cur);
                    cur.clear();
                    has_token = false;
                }
            } else if (c == '\'') {
                in_single = true;
                has_token = true;
            } else if (c == '"') {
                in_double = true;
                has_token = true;
            } else {
                cur.push_back(c);
                has_token = true;
            }
        }
    }
    if (has_token) {
        args.push_back(cur);
    }
    return args;
}

std::string infer_backend_from_path(const fs::path& p) {
    const std::string lower = to_lower_ascii(path_to_utf8(p));
    if (lower.find("metal") != std::string::npos) return "metal";
    if (lower.find("cuda") != std::string::npos) return "cuda";
    if (lower.find("vulkan") != std::string::npos) return "vulkan";
    if (lower.find("rocm") != std::string::npos || lower.find("hip") != std::string::npos) return "rocm";
    if (lower.find("sycl") != std::string::npos) return "sycl";
    if (lower.find("cpu") != std::string::npos) return "cpu";
#ifdef __APPLE__
    if (lower.find("macos") != std::string::npos) return "metal";
#endif
    return "cpu";
}

int extract_build_number(const std::string& text) {
    int best = -1;
    for (size_t i = 0; i < text.size(); ++i) {
        if ((text[i] == 'b' || text[i] == 'B') &&
            (i == 0 || !std::isalnum(static_cast<unsigned char>(text[i - 1])))) {
            size_t j = i + 1;
            int val = 0;
            int digits = 0;
            while (j < text.size() && std::isdigit(static_cast<unsigned char>(text[j])) && digits < 8) {
                val = val * 10 + (text[j] - '0');
                ++j;
                ++digits;
            }
            if (digits >= 3 && (j == text.size() || !std::isalnum(static_cast<unsigned char>(text[j])))) {
                if (val > best) {
                    best = val;
                }
            }
        }
    }
    return best;
}

std::string infer_version_from_path(const fs::path& p) {
    const std::string full = path_to_utf8(p);
    const int bnum = extract_build_number(full);
    if (bnum > 0) {
        return "b" + std::to_string(bnum);
    }
    // Check parent directory name for version-like label (e.g. v1.2.3 or 1.80)
    const fs::path parent = p.parent_path();
    const std::string dir_name = path_to_utf8(parent.filename());
    if (!dir_name.empty()) {
        const std::string dl = to_lower_ascii(dir_name);
        if (dl != "engines" && dl != "engine" && dl != "llama.cpp" && dl != "bin" &&
            dl != "strata" && dl != "koboldcpp" && dl != "ik_llama") {
            return dir_name;
        }
    }
    return "";
}

bool path_contains_ci(const fs::path& p, const std::string& needle) {
    return to_lower_ascii(path_to_utf8(p)).find(to_lower_ascii(needle)) != std::string::npos;
}

struct LlamaCandidate {
    fs::path path;
    int backend_rank = 0;
    int build_num = -1;
    fs::file_time_type mtime{};
    bool is_ik_llama = false;
};

int backend_preference_rank(const std::string& backend) {
    if (backend == "metal") return 45;
    if (backend == "cuda") return 40;
    if (backend == "vulkan") return 30;
    if (backend == "rocm") return 20;
    if (backend == "sycl") return 15;
    if (backend == "cpu") return 10;
    return 5;
}

std::optional<fs::path> find_llama_server_in_roots(const std::vector<fs::path>& roots,
                                                   bool exclude_ik_llama) {
    std::vector<LlamaCandidate> candidates;
    for (const auto& root : roots) {
        std::error_code ec;
        if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
            continue;
        }
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        fs::recursive_directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            std::error_code st_ec;
            if (!it->is_regular_file(st_ec) || st_ec) {
                continue;
            }
            const fs::path p = it->path();
#ifdef _WIN32
            if (to_lower_ascii(path_to_utf8(p.filename())) != "llama-server.exe") {
                continue;
            }
#else
            if (path_to_utf8(p.filename()) != "llama-server") {
                continue;
            }
#endif
            const bool is_ik = path_contains_ci(p, "ik_llama");
            if (exclude_ik_llama && is_ik) {
                continue;
            }
            LlamaCandidate cand;
            cand.path = p;
            cand.is_ik_llama = is_ik;
            cand.backend_rank = backend_preference_rank(infer_backend_from_path(p));
            cand.build_num = extract_build_number(path_to_utf8(p));
            std::error_code tm_ec;
            cand.mtime = fs::last_write_time(p, tm_ec);
            candidates.push_back(std::move(cand));
        }
    }

    if (candidates.empty()) {
        return std::nullopt;
    }

    std::sort(candidates.begin(), candidates.end(), [](const LlamaCandidate& a, const LlamaCandidate& b) {
        if (a.is_ik_llama != b.is_ik_llama) return !a.is_ik_llama;
        if (a.backend_rank != b.backend_rank) return a.backend_rank > b.backend_rank;
        if (a.build_num != b.build_num) return a.build_num > b.build_num;
        return a.mtime > b.mtime;
    });

    return candidates.front().path;
}

#ifdef _WIN32
std::wstring escape_ps_single_quoted(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t c : s) {
        if (c == L'\'') {
            out += L"''";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

bool extract_zip_powershell(const fs::path& zip_path,
                            const fs::path& dest_dir,
                            std::string* error_out) {
    const std::wstring ps_cmd =
        L"Expand-Archive -LiteralPath '" + escape_ps_single_quoted(zip_path.wstring()) +
        L"' -DestinationPath '" + escape_ps_single_quoted(dest_dir.wstring()) +
        L"' -Force";

    std::wstring cmdline = build_command_line({
        L"powershell.exe",
        L"-NoProfile",
        L"-NonInteractive",
        L"-ExecutionPolicy",
        L"Bypass",
        L"-Command",
        ps_cmd
    });

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    const BOOL created = CreateProcessW(
        nullptr,
        cmdline.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        dest_dir.wstring().c_str(),
        &si,
        &pi);

    if (!created) {
        const DWORD err = GetLastError();
        if (error_out) {
            *error_out = "Failed to launch PowerShell Expand-Archive (Win32 error " +
                         std::to_string(err) + ")";
        }
        return false;
    }

    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, 180000);
    DWORD exit_code = 1;
    if (wait_rc == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &exit_code);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (wait_rc != WAIT_OBJECT_0) {
        if (error_out) *error_out = "Timed out extracting archive with PowerShell";
        return false;
    }
    if (exit_code != 0) {
        if (error_out) {
            *error_out = "PowerShell Expand-Archive exited with code " + std::to_string(exit_code);
        }
        return false;
    }
    return true;
}
#else
bool extract_archive_posix(const fs::path& archive_path,
                           const fs::path& dest_dir,
                           std::string* error_out) {
    const std::string arch_str = path_to_utf8(archive_path);
    const std::string dest_str = path_to_utf8(dest_dir);
    const std::string lower = to_lower_ascii(arch_str);

    std::vector<std::string> argv_storage;
    if (ends_with_ci(lower, ".tar.gz") || ends_with_ci(lower, ".tgz")) {
        argv_storage = {"tar", "-xzf", arch_str, "-C", dest_str};
    } else if (ends_with_ci(lower, ".tar.xz")) {
        argv_storage = {"tar", "-xJf", arch_str, "-C", dest_str};
    } else if (ends_with_ci(lower, ".tar")) {
        argv_storage = {"tar", "-xf", arch_str, "-C", dest_str};
    } else if (ends_with_ci(lower, ".zip")) {
        argv_storage = {"unzip", "-o", "-q", arch_str, "-d", dest_str};
    } else {
        if (error_out) *error_out = "Unsupported archive format: " + arch_str;
        return false;
    }

    std::vector<char*> c_argv;
    c_argv.reserve(argv_storage.size() + 1);
    for (auto& a : argv_storage) {
        c_argv.push_back(a.data());
    }
    c_argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        if (error_out) {
            *error_out = "Failed to fork extractor process: " + std::string(std::strerror(errno));
        }
        return false;
    }
    if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        ::execvp(c_argv[0], c_argv.data());
        _exit(127);
    }

    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(180);
    bool finished = false;
    while (std::chrono::steady_clock::now() < deadline) {
        pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            finished = true;
            break;
        }
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (!finished) {
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        if (error_out) *error_out = "Timed out extracting archive with " + argv_storage.front();
        return false;
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (error_out) {
            *error_out = argv_storage.front() + " exited with code " + std::to_string(code);
        }
        return false;
    }
    return true;
}
#endif

struct SelectedReleaseAssets {
    std::string tag;
    std::string backend;
    std::string main_name;
    std::string main_url;
    std::string cudart_name;
    std::string cudart_url;
};

#ifndef __APPLE__
// Extract CUDA version token like "12.4" from "...cuda-12.4-x64.zip"
std::string extract_cuda_ver(const std::string& lower_name) {
    const size_t pos = lower_name.find("cuda-");
    if (pos == std::string::npos) return "";
    size_t i = pos + 5;
    std::string ver;
    while (i < lower_name.size() &&
           (std::isdigit(static_cast<unsigned char>(lower_name[i])) || lower_name[i] == '.')) {
        ver.push_back(lower_name[i]);
        ++i;
    }
    while (!ver.empty() && ver.back() == '.') {
        ver.pop_back();
    }
    return ver;
}

std::pair<int, int> parse_major_minor(const std::string& ver) {
    int major = 0;
    int minor = 0;
    const size_t dot = ver.find('.');
    try {
        if (dot == std::string::npos) {
            major = ver.empty() ? 0 : std::stoi(ver);
        } else {
            major = std::stoi(ver.substr(0, dot));
            minor = std::stoi(ver.substr(dot + 1));
        }
    } catch (...) {
        return {0, 0};
    }
    return {major, minor};
}
#endif

bool pick_release_assets_for_backend(const json& release,
                                     const std::string& backend,
                                     SelectedReleaseAssets& out) {
    if (!release.is_object() || !release.contains("assets") || !release["assets"].is_array()) {
        return false;
    }
    const std::string tag = release.value("tag_name", "");
    const auto& assets = release["assets"];

    struct AssetItem {
        std::string name;
        std::string lower;
        std::string url;
        std::string cuda_ver;
    };

#ifdef _WIN32
    std::vector<AssetItem> main_cands;
    std::vector<AssetItem> cudart_cands;

    for (const auto& a : assets) {
        if (!a.is_object()) continue;
        const std::string name = a.value("name", "");
        const std::string url = a.value("browser_download_url", "");
        if (name.empty() || url.empty()) continue;

        const std::string lower = to_lower_ascii(name);
        if (!ends_with_ci(lower, ".zip")) continue;
        if (lower.find("win") == std::string::npos || lower.find("x64") == std::string::npos) {
            continue;
        }

        if (starts_with_ci(lower, "cudart")) {
            cudart_cands.push_back({name, lower, url, extract_cuda_ver(lower)});
            continue;
        }

        // Skip non-binary archives
        if (lower.find("bin-win") == std::string::npos) {
            continue;
        }

        if (backend == "cuda") {
            if (lower.find("cuda") != std::string::npos) {
                main_cands.push_back({name, lower, url, extract_cuda_ver(lower)});
            }
        } else if (backend == "vulkan") {
            if (lower.find("vulkan") != std::string::npos) {
                main_cands.push_back({name, lower, url, ""});
            }
        } else if (backend == "rocm") {
            if (lower.find("rocm") != std::string::npos || lower.find("hip") != std::string::npos) {
                main_cands.push_back({name, lower, url, ""});
            }
        } else if (backend == "cpu") {
            const bool has_gpu_tag =
                lower.find("cuda") != std::string::npos ||
                lower.find("vulkan") != std::string::npos ||
                lower.find("rocm") != std::string::npos ||
                lower.find("hip") != std::string::npos ||
                lower.find("sycl") != std::string::npos ||
                lower.find("opencl") != std::string::npos ||
                lower.find("kompute") != std::string::npos;
            if (!has_gpu_tag &&
                (lower.find("cpu") != std::string::npos || lower.find("avx2") != std::string::npos ||
                 lower.find("bin-win-x64.zip") != std::string::npos)) {
                main_cands.push_back({name, lower, url, ""});
            }
        }
    }

    if (main_cands.empty()) {
        return false;
    }

    AssetItem chosen = main_cands.front();
    if (backend == "cuda" && main_cands.size() > 1) {
        // Prefer CUDA 12.x if present (broadest driver compatibility), otherwise highest CUDA version.
        std::sort(main_cands.begin(), main_cands.end(), [](const AssetItem& a, const AssetItem& b) {
            const auto va = parse_major_minor(a.cuda_ver);
            const auto vb = parse_major_minor(b.cuda_ver);
            const bool a12 = (va.first == 12);
            const bool b12 = (vb.first == 12);
            if (a12 != b12) return a12;
            return va > vb;
        });
        chosen = main_cands.front();
    } else if (backend == "cpu" && main_cands.size() > 1) {
        std::sort(main_cands.begin(), main_cands.end(), [](const AssetItem& a, const AssetItem& b) {
            const bool a_cpu = a.lower.find("win-cpu-x64") != std::string::npos;
            const bool b_cpu = b.lower.find("win-cpu-x64") != std::string::npos;
            if (a_cpu != b_cpu) return a_cpu;
            const bool a_avx2 = a.lower.find("avx2") != std::string::npos;
            const bool b_avx2 = b.lower.find("avx2") != std::string::npos;
            if (a_avx2 != b_avx2) return a_avx2;
            return a.name < b.name;
        });
        chosen = main_cands.front();
    }

    out.tag = tag.empty() ? "latest" : tag;
    out.backend = backend;
    out.main_name = chosen.name;
    out.main_url = chosen.url;
    out.cudart_name.clear();
    out.cudart_url.clear();

    if (backend == "cuda" && !chosen.cuda_ver.empty()) {
        for (const auto& rt : cudart_cands) {
            if (rt.cuda_ver == chosen.cuda_ver) {
                out.cudart_name = rt.name;
                out.cudart_url = rt.url;
                break;
            }
        }
    }

    return true;
#elif defined(__APPLE__)
    std::vector<AssetItem> main_cands;
    for (const auto& a : assets) {
        if (!a.is_object()) continue;
        const std::string name = a.value("name", "");
        const std::string url = a.value("browser_download_url", "");
        if (name.empty() || url.empty()) continue;

        const std::string lower = to_lower_ascii(name);
        const bool is_archive = ends_with_ci(lower, ".tar.gz") ||
                                ends_with_ci(lower, ".tgz") ||
                                ends_with_ci(lower, ".zip");
        if (!is_archive) continue;
        if (lower.find("bin-macos") == std::string::npos && lower.find("macos-") == std::string::npos) {
            continue;
        }
#if defined(__aarch64__) || defined(__arm64__)
        const bool arch_ok = lower.find("arm64") != std::string::npos ||
                             lower.find("aarch64") != std::string::npos;
#else
        const bool arch_ok = lower.find("x64") != std::string::npos ||
                             lower.find("x86_64") != std::string::npos;
#endif
        if (!arch_ok) continue;

        if (backend == "metal" || backend == "cpu" || backend == "auto") {
            main_cands.push_back({name, lower, url, ""});
        }
    }

    if (main_cands.empty()) {
        return false;
    }

    std::sort(main_cands.begin(), main_cands.end(), [](const AssetItem& a, const AssetItem& b) {
        const bool a_tar = ends_with_ci(a.lower, ".tar.gz") || ends_with_ci(a.lower, ".tgz");
        const bool b_tar = ends_with_ci(b.lower, ".tar.gz") || ends_with_ci(b.lower, ".tgz");
        if (a_tar != b_tar) return a_tar;
        return a.name < b.name;
    });

    const AssetItem& chosen = main_cands.front();
    out.tag = tag.empty() ? "latest" : tag;
    out.backend = (backend == "cpu") ? "cpu" : "metal";
    out.main_name = chosen.name;
    out.main_url = chosen.url;
    out.cudart_name.clear();
    out.cudart_url.clear();
    return true;
#else
    std::vector<AssetItem> main_cands;
    for (const auto& a : assets) {
        if (!a.is_object()) continue;
        const std::string name = a.value("name", "");
        const std::string url = a.value("browser_download_url", "");
        if (name.empty() || url.empty()) continue;

        const std::string lower = to_lower_ascii(name);
        const bool is_archive = ends_with_ci(lower, ".tar.gz") ||
                                ends_with_ci(lower, ".tgz") ||
                                ends_with_ci(lower, ".zip");
        if (!is_archive) continue;
        if (starts_with_ci(lower, "cudart")) continue;

        const bool is_linux = lower.find("ubuntu") != std::string::npos ||
                              lower.find("linux") != std::string::npos;
        if (!is_linux) continue;
        if (lower.find("bin-") == std::string::npos) continue;

#if defined(__aarch64__) || defined(__arm64__)
        const bool arch_ok = lower.find("arm64") != std::string::npos ||
                             lower.find("aarch64") != std::string::npos;
#else
        const bool arch_ok = lower.find("x64") != std::string::npos ||
                             lower.find("x86_64") != std::string::npos;
#endif
        if (!arch_ok) continue;

        if (backend == "cuda") {
            if (lower.find("cuda") != std::string::npos) {
                main_cands.push_back({name, lower, url, extract_cuda_ver(lower)});
            }
        } else if (backend == "vulkan") {
            if (lower.find("vulkan") != std::string::npos) {
                main_cands.push_back({name, lower, url, ""});
            }
        } else if (backend == "rocm") {
            if (lower.find("rocm") != std::string::npos || lower.find("hip") != std::string::npos) {
                main_cands.push_back({name, lower, url, ""});
            }
        } else if (backend == "cpu") {
            const bool has_gpu_tag =
                lower.find("cuda") != std::string::npos ||
                lower.find("vulkan") != std::string::npos ||
                lower.find("rocm") != std::string::npos ||
                lower.find("hip") != std::string::npos ||
                lower.find("sycl") != std::string::npos ||
                lower.find("opencl") != std::string::npos ||
                lower.find("kompute") != std::string::npos;
            if (!has_gpu_tag) {
                main_cands.push_back({name, lower, url, ""});
            }
        }
    }

    if (main_cands.empty()) {
        return false;
    }

    if (backend == "cuda" && main_cands.size() > 1) {
        std::sort(main_cands.begin(), main_cands.end(), [](const AssetItem& a, const AssetItem& b) {
            const auto va = parse_major_minor(a.cuda_ver);
            const auto vb = parse_major_minor(b.cuda_ver);
            const bool a12 = (va.first == 12);
            const bool b12 = (vb.first == 12);
            if (a12 != b12) return a12;
            if (va != vb) return va > vb;
            const bool a_tar = ends_with_ci(a.lower, ".tar.gz") || ends_with_ci(a.lower, ".tgz");
            const bool b_tar = ends_with_ci(b.lower, ".tar.gz") || ends_with_ci(b.lower, ".tgz");
            if (a_tar != b_tar) return a_tar;
            return a.name < b.name;
        });
    } else if (main_cands.size() > 1) {
        std::sort(main_cands.begin(), main_cands.end(), [](const AssetItem& a, const AssetItem& b) {
            const bool a_tar = ends_with_ci(a.lower, ".tar.gz") || ends_with_ci(a.lower, ".tgz");
            const bool b_tar = ends_with_ci(b.lower, ".tar.gz") || ends_with_ci(b.lower, ".tgz");
            if (a_tar != b_tar) return a_tar;
            const bool a_ubu = a.lower.find("ubuntu") != std::string::npos;
            const bool b_ubu = b.lower.find("ubuntu") != std::string::npos;
            if (a_ubu != b_ubu) return a_ubu;
            return a.name < b.name;
        });
    }

    const AssetItem& chosen = main_cands.front();
    out.tag = tag.empty() ? "latest" : tag;
    out.backend = backend;
    out.main_name = chosen.name;
    out.main_url = chosen.url;
    out.cudart_name.clear();
    out.cudart_url.clear();
    return true;
#endif
}

#ifdef _WIN32
bool is_process_alive(void* handle) {
    if (!handle) return false;
    DWORD exit_code = 0;
    if (!GetExitCodeProcess(static_cast<HANDLE>(handle), &exit_code)) {
        return false;
    }
    return exit_code == STILL_ACTIVE;
}
#else
bool is_posix_process_alive(uint32_t pid_u32) {
    if (pid_u32 == 0) return false;
    const pid_t pid = static_cast<pid_t>(pid_u32);
    int st = 0;
    pid_t w = 0;
    do {
        w = ::waitpid(pid, &st, WNOHANG);
    } while (w < 0 && errno == EINTR);
    if (w == pid) {
        return false;
    }
    if (w == 0) {
        return ::kill(pid, 0) == 0 || errno == EPERM;
    }
    if (errno == ECHILD) {
        return false;
    }
    return ::kill(pid, 0) == 0 || errno == EPERM;
}

void terminate_posix_process(uint32_t pid_u32, int timeout_ms = 3000) {
    if (pid_u32 == 0) return;
    const pid_t pid = static_cast<pid_t>(pid_u32);
    if (!is_posix_process_alive(pid_u32)) {
        return;
    }
    ::kill(pid, SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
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
#endif

} // namespace

int pick_free_port() {
#ifdef _WIN32
    static std::once_flag wsa_once;
    std::call_once(wsa_once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });

    SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == INVALID_SOCKET) {
        return 0;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        closesocket(sock);
        return 0;
    }

    sockaddr_in bound{};
    int len = sizeof(bound);
    int port = 0;
    if (getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        port = static_cast<int>(ntohs(bound.sin_port));
    }

    closesocket(sock);
    return port;
#else
    int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        return 0;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(sock);
        return 0;
    }

    sockaddr_in bound{};
    socklen_t len = sizeof(bound);
    int port = 0;
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        port = static_cast<int>(ntohs(bound.sin_port));
    }

    ::close(sock);
    return port;
#endif
}

std::optional<fs::path> find_llama_server_binary() {
    // Primary: config::engines_dir() (excluding ik_llama subdir)
    if (auto found = find_llama_server_in_roots({config::engines_dir()}, true); found.has_value()) {
        return found;
    }
    // Secondary compatibility location: legacy Python MiniLlama data_dir()/engine
    const fs::path legacy_dir = config::data_dir() / "engine";
    if (auto found = find_llama_server_in_roots({legacy_dir}, true); found.has_value()) {
        return found;
    }
    return std::nullopt;
}

std::vector<EngineBinary> list_engines() {
    EngineBinary llama_eng;
    llama_eng.id = "llama.cpp";
    llama_eng.name = "llama.cpp";

    EngineBinary strata_eng;
    strata_eng.id = "strata";
    strata_eng.name = "Strata";

    EngineBinary kobold_eng;
    kobold_eng.id = "koboldcpp";
    kobold_eng.name = "KoboldCpp";

    EngineBinary ik_eng;
    ik_eng.id = "ik_llama";
    ik_eng.name = "ik_llama.cpp";

    if (auto llama_bin = find_llama_server_binary(); llama_bin.has_value()) {
        llama_eng.installed = true;
        llama_eng.binary_path = *llama_bin;
        llama_eng.backend = infer_backend_from_path(*llama_bin);
        llama_eng.version = infer_version_from_path(*llama_bin);
    }

    const fs::path root = config::engines_dir();
    std::error_code ec;
    if (fs::exists(root, ec) && fs::is_directory(root, ec)) {
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        fs::recursive_directory_iterator end;
        for (; it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            std::error_code st_ec;
            if (!it->is_regular_file(st_ec) || st_ec) {
                continue;
            }
            const fs::path p = it->path();
            const std::string fn = to_lower_ascii(path_to_utf8(p.filename()));
#ifdef _WIN32
            if (!ends_with_ci(fn, ".exe")) {
                continue;
            }

            if (!strata_eng.installed && starts_with_ci(fn, "strata")) {
                strata_eng.installed = true;
                strata_eng.binary_path = p;
                strata_eng.backend = infer_backend_from_path(p);
                strata_eng.version = infer_version_from_path(p);
            } else if (!kobold_eng.installed && starts_with_ci(fn, "koboldcpp")) {
                kobold_eng.installed = true;
                kobold_eng.binary_path = p;
                kobold_eng.backend = infer_backend_from_path(p);
                kobold_eng.version = infer_version_from_path(p);
            } else if (!ik_eng.installed && path_contains_ci(p, "ik_llama") &&
                       (fn == "llama-server.exe" || starts_with_ci(fn, "ik_llama"))) {
                ik_eng.installed = true;
                ik_eng.binary_path = p;
                ik_eng.backend = infer_backend_from_path(p);
                ik_eng.version = infer_version_from_path(p);
            }
#else
            if (::access(p.c_str(), X_OK) != 0) {
                continue;
            }
            if (ends_with_ci(fn, ".so") || ends_with_ci(fn, ".dylib") ||
                ends_with_ci(fn, ".txt") || ends_with_ci(fn, ".md") ||
                ends_with_ci(fn, ".json") || ends_with_ci(fn, ".zip") ||
                ends_with_ci(fn, ".gz") || ends_with_ci(fn, ".tar") ||
                ends_with_ci(fn, ".metal")) {
                continue;
            }

            if (!strata_eng.installed && (fn == "strata" || starts_with_ci(fn, "strata"))) {
                strata_eng.installed = true;
                strata_eng.binary_path = p;
                strata_eng.backend = infer_backend_from_path(p);
                strata_eng.version = infer_version_from_path(p);
            } else if (!kobold_eng.installed && (fn == "koboldcpp" || starts_with_ci(fn, "koboldcpp"))) {
                kobold_eng.installed = true;
                kobold_eng.binary_path = p;
                kobold_eng.backend = infer_backend_from_path(p);
                kobold_eng.version = infer_version_from_path(p);
            } else if (!ik_eng.installed && path_contains_ci(p, "ik_llama") &&
                       (fn == "llama-server" || starts_with_ci(fn, "ik_llama"))) {
                ik_eng.installed = true;
                ik_eng.binary_path = p;
                ik_eng.backend = infer_backend_from_path(p);
                ik_eng.version = infer_version_from_path(p);
            }
#endif
        }
    }

    return {llama_eng, strata_eng, kobold_eng, ik_eng};
}

json list_engines_json() {
    json arr = json::array();
    for (const auto& e : list_engines()) {
        arr.push_back(json{
            {"id", e.id},
            {"name", e.name},
            {"installed", e.installed},
            {"binary_path", e.binary_path.empty() ? std::string("") : path_to_utf8(e.binary_path)},
            {"version", e.version},
            {"backend", e.backend}
        });
    }
    return arr;
}

bool install_llama_cpp(const std::string& backend_pref, std::string* error_out) {
    std::string pref = to_lower_ascii(trim(backend_pref));
    if (pref.empty() || pref == "auto") {
        const auto sys = hw::detect_system();
        pref = to_lower_ascii(sys.recommended_backend);
        if (pref.empty()) {
            pref = "cpu";
        }
    }

    std::vector<std::string> fallback_chain;
#ifdef __APPLE__
    if (pref == "cpu") {
        fallback_chain = {"cpu", "metal"};
    } else {
        fallback_chain = {"metal", "cpu"};
    }
#else
    if (pref == "cuda") {
        fallback_chain = {"cuda", "vulkan", "cpu"};
    } else if (pref == "vulkan") {
        fallback_chain = {"vulkan", "cpu"};
    } else if (pref == "rocm") {
        fallback_chain = {"rocm", "vulkan", "cpu"};
    } else if (pref == "cpu") {
        fallback_chain = {"cpu"};
    } else {
        fallback_chain = {pref, "vulkan", "cpu"};
    }
#endif

    const std::map<std::string, std::string> gh_headers = {
        {"Accept", "application/vnd.github+json"},
        {"User-Agent", std::string("MiniLlama/") + config::kVersion}
    };

    SelectedReleaseAssets selected;
    bool found_assets = false;

    auto try_pick_from_release = [&](const json& rel) -> bool {
        for (const auto& be : fallback_chain) {
            if (pick_release_assets_for_backend(rel, be, selected)) {
                return true;
            }
        }
        return false;
    };

    // 1. Query latest release endpoint first.
    const std::string latest_url = "https://api.github.com/repos/ggml-org/llama.cpp/releases/latest";
    auto latest_resp = net::http_get(latest_url, gh_headers, 30000);
    if (latest_resp.ok()) {
        try {
            const json rel = json::parse(latest_resp.body);
            found_assets = try_pick_from_release(rel);
        } catch (const std::exception& e) {
            config::log_warn("engines", std::string("Failed parsing /releases/latest JSON: ") + e.what());
        }
    } else {
        config::log_warn("engines", "GitHub /releases/latest request failed (HTTP " +
                         std::to_string(latest_resp.status) + "): " + latest_resp.error);
    }

    // 2. Fallback to recent releases list if /releases/latest lacks Windows x64 zips.
    if (!found_assets) {
        const std::string list_url =
            "https://api.github.com/repos/ggml-org/llama.cpp/releases?per_page=10";
        auto list_resp = net::http_get(list_url, gh_headers, 30000);
        if (!list_resp.ok()) {
            if (error_out) {
                *error_out = "Failed to query llama.cpp GitHub releases (HTTP " +
                             std::to_string(list_resp.status) +
                             (list_resp.error.empty() ? "" : (": " + list_resp.error)) + ")";
            }
            return false;
        }
        try {
            const json arr = json::parse(list_resp.body);
            if (arr.is_array()) {
                for (const auto& rel : arr) {
                    if (!rel.is_object() || rel.value("draft", false)) continue;
                    if (try_pick_from_release(rel)) {
                        found_assets = true;
                        break;
                    }
                }
            }
        } catch (const std::exception& e) {
            if (error_out) *error_out = std::string("Failed to parse GitHub releases JSON: ") + e.what();
            return false;
        }
    }

    if (!found_assets) {
        if (error_out) {
#ifdef _WIN32
            *error_out = "No matching Windows x64 llama.cpp release archive found for backend '" + pref + "'";
#elif defined(__APPLE__)
            *error_out = "No matching macOS llama.cpp release archive found for backend '" + pref + "'";
#else
            *error_out = "No matching Linux llama.cpp release archive found for backend '" + pref + "'";
#endif
        }
        return false;
    }

    std::error_code dir_ec;
    const fs::path target_dir = config::engines_dir() / "llama.cpp" /
                                utf8_to_path(selected.tag + "-" + selected.backend);
    fs::create_directories(target_dir, dir_ec);
    if (dir_ec) {
        if (error_out) *error_out = "Failed to create engine directory: " + dir_ec.message();
        return false;
    }

    auto download_and_extract = [&](const std::string& asset_name,
                                    const std::string& asset_url) -> bool {
        const fs::path zip_path = target_dir / utf8_to_path(asset_name);
        config::log_info("engines", "Downloading " + asset_name + " -> " + path_to_utf8(zip_path));

        std::string dl_err;
        if (!net::download_file(asset_url, zip_path,
                                {{"User-Agent", std::string("MiniLlama/") + config::kVersion}},
                                nullptr, &dl_err)) {
            if (error_out) {
                *error_out = "Failed to download " + asset_name +
                             (dl_err.empty() ? "" : (": " + dl_err));
            }
            return false;
        }

        std::string ex_err;
#ifdef _WIN32
        const bool extracted = extract_zip_powershell(zip_path, target_dir, &ex_err);
#else
        const bool extracted = extract_archive_posix(zip_path, target_dir, &ex_err);
#endif
        std::error_code rm_ec;
        fs::remove(zip_path, rm_ec);
        if (!extracted) {
            if (error_out) *error_out = ex_err;
            return false;
        }
        return true;
    };

    if (!download_and_extract(selected.main_name, selected.main_url)) {
        return false;
    }

    if (!selected.cudart_url.empty()) {
        if (!download_and_extract(selected.cudart_name, selected.cudart_url)) {
            return false;
        }
    }

    auto verified = find_llama_server_in_roots({target_dir}, false);
    if (!verified.has_value()) {
        if (error_out) {
#ifdef _WIN32
            *error_out = "Archive extracted but llama-server.exe was not found in " +
                         path_to_utf8(target_dir);
#else
            *error_out = "Archive extracted but llama-server was not found in " +
                         path_to_utf8(target_dir);
#endif
        }
        return false;
    }

#ifndef _WIN32
    ::chmod(verified->c_str(), 0755);
#endif

    config::log_info("engines", "Installed llama.cpp " + selected.tag + " (" + selected.backend +
                     ") at " + path_to_utf8(*verified));
    return true;
}

EngineManager::EngineManager() = default;

EngineManager::~EngineManager() {
    stop();
}

void EngineManager::stop() {
    std::lock_guard<std::mutex> lock(mu_);
#ifdef _WIN32
    if (process_handle_ != nullptr) {
        HANDLE h = static_cast<HANDLE>(process_handle_);
        if (is_process_alive(h)) {
            TerminateProcess(h, 0);
            WaitForSingleObject(h, 3000);
        }
        CloseHandle(h);
        process_handle_ = nullptr;
    }
#else
    if (process_pid_ != 0) {
        terminate_posix_process(process_pid_, 3000);
    }
    process_handle_ = nullptr;
#endif
    process_pid_ = 0;
    port_ = 0;
    active_model_.clear();
    active_model_path_.clear();
    active_mmproj_path_.clear();
    active_backend_.clear();
    active_ctx_ = 0;
    state_ = "idle";
    last_error_.clear();
}

bool EngineManager::load_model(const std::string& model_name,
                               int ctx_size,
                               int n_gpu_layers,
                               const std::string& extra_args,
                               std::string* error_out) {
    auto fail = [&](const std::string& msg) -> bool {
        config::log_error("engines", msg);
        if (error_out) *error_out = msg;
        std::lock_guard<std::mutex> lock(mu_);
        state_ = "error";
        last_error_ = msg;
        return false;
    };

    const auto model_opt = models::find_model(model_name);
    if (!model_opt.has_value()) {
        return fail("Model not found: " + model_name);
    }
    const models::ModelInfo& model = *model_opt;

    const auto exe_opt = find_llama_server_binary();
    if (!exe_opt.has_value()) {
#ifdef _WIN32
        return fail("llama-server.exe not found in engines directory; install llama.cpp first");
#else
        return fail("llama-server not found in engines directory; install llama.cpp first");
#endif
    }
    const fs::path llama_exe = *exe_opt;

    const int effective_ctx = (ctx_size > 0)
                                  ? ctx_size
                                  : (model.context_length > 0 ? std::min(model.context_length, 8192) : 4096);
    const std::string backend = infer_backend_from_path(llama_exe);

    // Terminate any previous llama-server instance cleanly.
    stop();

    const int bind_port = pick_free_port();
    if (bind_port <= 0) {
        return fail("Failed to allocate a free local TCP port");
    }

    std::error_code mm_ec;
    const bool has_mmproj = !model.mmproj.empty() && fs::exists(model.mmproj, mm_ec) && !mm_ec;

    // Redirect stdout/stderr to logs_dir()/llama-server.log so pipes never stall and output is preserved.
    std::error_code log_ec;
    const fs::path logs_path = config::logs_dir();
    fs::create_directories(logs_path, log_ec);
    const fs::path log_file = logs_path / "llama-server.log";

#ifdef _WIN32
    std::vector<std::wstring> argv;
    argv.push_back(llama_exe.wstring());
    argv.push_back(L"-m");
    argv.push_back(model.path.wstring());
    argv.push_back(L"-c");
    argv.push_back(std::to_wstring(effective_ctx));
    argv.push_back(L"-ngl");
    argv.push_back(std::to_wstring(n_gpu_layers));
    argv.push_back(L"--host");
    argv.push_back(L"127.0.0.1");
    argv.push_back(L"--port");
    argv.push_back(std::to_wstring(bind_port));
    argv.push_back(L"--no-webui");

    if (has_mmproj) {
        argv.push_back(L"--mmproj");
        argv.push_back(model.mmproj.wstring());
    }

    if (!extra_args.empty()) {
        for (const auto& arg : split_extra_args(extra_args)) {
            if (!arg.empty()) {
                argv.push_back(utf8_to_wide(arg));
            }
        }
    }

    std::wstring cmdline = build_command_line(argv);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;

    HANDLE h_log = CreateFileW(
        log_file.wstring().c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    HANDLE h_nul = CreateFileW(
        L"NUL",
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    BOOL inherit_handles = FALSE;
    if (h_log != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = h_log;
        si.hStdError = h_log;
        si.hStdInput = (h_nul != INVALID_HANDLE_VALUE) ? h_nul : GetStdHandle(STD_INPUT_HANDLE);
        inherit_handles = TRUE;
    }

    PROCESS_INFORMATION pi{};
    const std::wstring work_dir = llama_exe.parent_path().wstring();
    const BOOL created = CreateProcessW(
        llama_exe.wstring().c_str(),
        cmdline.data(),
        nullptr,
        nullptr,
        inherit_handles,
        CREATE_NO_WINDOW,
        nullptr,
        work_dir.empty() ? nullptr : work_dir.c_str(),
        &si,
        &pi);

    if (h_log != INVALID_HANDLE_VALUE) CloseHandle(h_log);
    if (h_nul != INVALID_HANDLE_VALUE) CloseHandle(h_nul);

    if (!created) {
        const DWORD err = GetLastError();
        return fail("Failed to launch llama-server.exe (Win32 error " + std::to_string(err) + ")");
    }

    CloseHandle(pi.hThread);
    HANDLE launched = pi.hProcess;

    {
        std::lock_guard<std::mutex> lock(mu_);
        process_handle_ = launched;
        process_pid_ = static_cast<uint32_t>(pi.dwProcessId);
        port_ = bind_port;
        active_model_ = model.name;
        active_model_path_ = path_to_utf8(model.path);
        active_mmproj_path_ = has_mmproj ? path_to_utf8(model.mmproj) : std::string();
        active_backend_ = backend;
        active_ctx_ = effective_ctx;
        state_ = "loading";
        last_error_.clear();
    }

    config::log_info("engines", "Started llama-server (PID " + std::to_string(pi.dwProcessId) +
                     ") for " + model.name + " on 127.0.0.1:" + std::to_string(bind_port));

    // Poll http://127.0.0.1:<port>/health until HTTP 200 (up to 60s) or process exit.
    const std::string health_url = "http://127.0.0.1:" + std::to_string(bind_port) + "/health";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);

    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (process_handle_ != launched) {
                if (error_out) *error_out = "Engine stopped while loading model";
                return false;
            }
            DWORD exit_code = 0;
            if (!GetExitCodeProcess(launched, &exit_code) || exit_code != STILL_ACTIVE) {
                CloseHandle(launched);
                process_handle_ = nullptr;
                process_pid_ = 0;
                port_ = 0;
                state_ = "error";
                last_error_ = "llama-server exited early with code " + std::to_string(exit_code);
                if (error_out) *error_out = last_error_;
                config::log_error("engines", last_error_);
                return false;
            }
        }

        const auto resp = net::http_get(health_url, {}, 2000);
        if (resp.status == 200) {
            std::lock_guard<std::mutex> lock(mu_);
            if (process_handle_ != launched) {
                if (error_out) *error_out = "Engine stopped while loading model";
                return false;
            }
            state_ = "ready";
            last_error_.clear();
            config::log_info("engines", "llama-server is ready on port " + std::to_string(bind_port));
            return true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }

    // Timed out after 60s — clean up child process.
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (process_handle_ == launched) {
            if (is_process_alive(launched)) {
                TerminateProcess(launched, 1);
                WaitForSingleObject(launched, 3000);
            }
            CloseHandle(launched);
            process_handle_ = nullptr;
            process_pid_ = 0;
            port_ = 0;
            state_ = "error";
            last_error_ = "Timed out waiting for llama-server /health (60s)";
        }
    }

    if (error_out) *error_out = "Timed out waiting for llama-server /health (60s)";
    config::log_error("engines", "Timed out waiting for llama-server /health (60s)");
    return false;
#else
    if (::access(llama_exe.c_str(), X_OK) != 0) {
        ::chmod(llama_exe.c_str(), 0755);
    }

    std::vector<std::string> argv_storage;
    argv_storage.push_back(path_to_utf8(llama_exe));
    argv_storage.push_back("-m");
    argv_storage.push_back(path_to_utf8(model.path));
    argv_storage.push_back("-c");
    argv_storage.push_back(std::to_string(effective_ctx));
    argv_storage.push_back("-ngl");
    argv_storage.push_back(std::to_string(n_gpu_layers));
    argv_storage.push_back("--host");
    argv_storage.push_back("127.0.0.1");
    argv_storage.push_back("--port");
    argv_storage.push_back(std::to_string(bind_port));
    argv_storage.push_back("--no-webui");

    if (has_mmproj) {
        argv_storage.push_back("--mmproj");
        argv_storage.push_back(path_to_utf8(model.mmproj));
    }

    if (!extra_args.empty()) {
        for (const auto& arg : split_extra_args(extra_args)) {
            if (!arg.empty()) {
                argv_storage.push_back(arg);
            }
        }
    }

    std::vector<char*> c_argv;
    c_argv.reserve(argv_storage.size() + 1);
    for (auto& a : argv_storage) {
        c_argv.push_back(a.data());
    }
    c_argv.push_back(nullptr);

    const std::string work_dir = path_to_utf8(llama_exe.parent_path());
    const std::string log_path_str = path_to_utf8(log_file);

    pid_t pid = ::fork();
    if (pid < 0) {
        return fail("Failed to fork llama-server process: " + std::string(std::strerror(errno)));
    }
    if (pid == 0) {
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        int logfd = ::open(log_path_str.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (logfd >= 0) {
            ::dup2(logfd, STDOUT_FILENO);
            ::dup2(logfd, STDERR_FILENO);
            if (logfd > STDERR_FILENO) ::close(logfd);
        }
        if (!work_dir.empty()) {
            (void)::chdir(work_dir.c_str());
        }
        ::execvp(c_argv[0], c_argv.data());
        _exit(127);
    }

    const uint32_t launched_pid = static_cast<uint32_t>(pid);
    {
        std::lock_guard<std::mutex> lock(mu_);
        process_handle_ = nullptr;
        process_pid_ = launched_pid;
        port_ = bind_port;
        active_model_ = model.name;
        active_model_path_ = path_to_utf8(model.path);
        active_mmproj_path_ = has_mmproj ? path_to_utf8(model.mmproj) : std::string();
        active_backend_ = backend;
        active_ctx_ = effective_ctx;
        state_ = "loading";
        last_error_.clear();
    }

    config::log_info("engines", "Started llama-server (PID " + std::to_string(launched_pid) +
                     ") for " + model.name + " on 127.0.0.1:" + std::to_string(bind_port));

    // Poll http://127.0.0.1:<port>/health until HTTP 200 (up to 60s) or process exit.
    const std::string health_url = "http://127.0.0.1:" + std::to_string(bind_port) + "/health";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);

    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (process_pid_ != launched_pid) {
                if (error_out) *error_out = "Engine stopped while loading model";
                return false;
            }
            int st = 0;
            pid_t w = 0;
            do {
                w = ::waitpid(pid, &st, WNOHANG);
            } while (w < 0 && errno == EINTR);
            if (w == pid || (w < 0 && errno == ECHILD)) {
                int exit_code = -1;
                if (w == pid) {
                    if (WIFEXITED(st)) {
                        exit_code = WEXITSTATUS(st);
                    } else if (WIFSIGNALED(st)) {
                        exit_code = 128 + WTERMSIG(st);
                    }
                }
                process_pid_ = 0;
                port_ = 0;
                state_ = "error";
                last_error_ = "llama-server exited early with code " + std::to_string(exit_code);
                if (error_out) *error_out = last_error_;
                config::log_error("engines", last_error_);
                return false;
            }
        }

        const auto resp = net::http_get(health_url, {}, 2000);
        if (resp.status == 200) {
            std::lock_guard<std::mutex> lock(mu_);
            if (process_pid_ != launched_pid) {
                if (error_out) *error_out = "Engine stopped while loading model";
                return false;
            }
            state_ = "ready";
            last_error_.clear();
            config::log_info("engines", "llama-server is ready on port " + std::to_string(bind_port));
            return true;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }

    // Timed out after 60s — clean up child process.
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (process_pid_ == launched_pid) {
            terminate_posix_process(launched_pid, 3000);
            process_pid_ = 0;
            port_ = 0;
            state_ = "error";
            last_error_ = "Timed out waiting for llama-server /health (60s)";
        }
    }

    if (error_out) *error_out = "Timed out waiting for llama-server /health (60s)";
    config::log_error("engines", "Timed out waiting for llama-server /health (60s)");
    return false;
#endif
}

bool EngineManager::is_running() const {
    std::lock_guard<std::mutex> lock(mu_);
#ifdef _WIN32
    return process_handle_ != nullptr && is_process_alive(process_handle_);
#else
    return process_pid_ != 0 && is_posix_process_alive(process_pid_);
#endif
}

int EngineManager::port() const {
    std::lock_guard<std::mutex> lock(mu_);
    return port_;
}

std::string EngineManager::active_model() const {
    std::lock_guard<std::mutex> lock(mu_);
    return active_model_;
}

std::string EngineManager::active_backend() const {
    std::lock_guard<std::mutex> lock(mu_);
    return active_backend_;
}

json EngineManager::status_json() const {
    std::lock_guard<std::mutex> lock(mu_);
#ifdef _WIN32
    const bool alive = (process_handle_ != nullptr && is_process_alive(process_handle_));
#else
    const bool alive = (process_pid_ != 0 && is_posix_process_alive(process_pid_));
#endif
    std::string st = state_;
    std::string err = last_error_;

    if (state_ == "ready" && !alive) {
        st = "error";
        if (err.empty()) {
            err = "llama-server process exited unexpectedly";
        }
    }

    return json{
        {"running", alive && st == "ready"},
        {"state", st},
        {"model", active_model_},
        {"port", alive ? port_ : 0},
        {"backend", active_backend_},
        {"ctx", active_ctx_},
        {"error", err}
    };
}

} // namespace minillama::engines
