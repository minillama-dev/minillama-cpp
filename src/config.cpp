#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <windows.h>
#include <shlobj.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>
#else
#include <limits.h>
#include <pwd.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "minillama/config.hpp"

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace minillama::config {

namespace {

std::mutex g_config_mutex;
std::mutex g_log_mutex;

#ifdef _WIN32
std::optional<fs::path> get_env_path(const wchar_t* name) {
    DWORD len = GetEnvironmentVariableW(name, nullptr, 0);
    if (len == 0) {
        return std::nullopt;
    }
    std::wstring buf(len, L'\0');
    DWORD written = GetEnvironmentVariableW(name, buf.data(), len);
    if (written == 0 || written >= len) {
        return std::nullopt;
    }
    buf.resize(written);
    while (!buf.empty() && (buf.back() == L' ' || buf.back() == L'\t' ||
                            buf.back() == L'\r' || buf.back() == L'\n')) {
        buf.pop_back();
    }
    size_t start = 0;
    while (start < buf.size() && (buf[start] == L' ' || buf[start] == L'\t')) {
        ++start;
    }
    if (start > 0) {
        buf.erase(0, start);
    }
    if (buf.empty()) {
        return std::nullopt;
    }
    return fs::path(buf);
}

bool env_flag_enabled(const wchar_t* name) {
    auto val = get_env_path(name);
    if (!val.has_value()) {
        return false;
    }
    std::wstring s = val->wstring();
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return s == L"1" || s == L"true" || s == L"yes" || s == L"on";
}

std::optional<fs::path> shell_folder_path(int csidl) {
    wchar_t buf[MAX_PATH]{};
    HRESULT hr = SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, buf);
    if (SUCCEEDED(hr) && buf[0] != L'\0') {
        return fs::path(buf);
    }
    return std::nullopt;
}

fs::path user_home_dir() {
    if (auto p = get_env_path(L"USERPROFILE")) {
        return *p;
    }
    auto drive = get_env_path(L"HOMEDRIVE");
    auto path = get_env_path(L"HOMEPATH");
    if (drive && path) {
        return fs::path(drive->wstring() + path->wstring());
    }
    if (auto p = shell_folder_path(CSIDL_PROFILE)) {
        return *p;
    }
    if (auto p = get_env_path(L"HOME")) {
        return *p;
    }
    std::error_code ec;
    auto cwd = fs::current_path(ec);
    return ec ? fs::path(".") : cwd;
}

fs::path exe_dir() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            std::error_code ec;
            auto cwd = fs::current_path(ec);
            return ec ? fs::path(".") : cwd;
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return fs::path(buf).parent_path();
        }
        if (buf.size() >= 32768) {
            buf.resize(len);
            return fs::path(buf).parent_path();
        }
        buf.resize(buf.size() * 2);
    }
}
#else
std::optional<fs::path> get_env_path(const char* name) {
    const char* raw = std::getenv(name);
    if (!raw || raw[0] == '\0') {
        return std::nullopt;
    }
    std::string buf(raw);
    while (!buf.empty() && (buf.back() == ' ' || buf.back() == '\t' ||
                            buf.back() == '\r' || buf.back() == '\n')) {
        buf.pop_back();
    }
    size_t start = 0;
    while (start < buf.size() && (buf[start] == ' ' || buf[start] == '\t')) {
        ++start;
    }
    if (start > 0) {
        buf.erase(0, start);
    }
    if (buf.empty()) {
        return std::nullopt;
    }
    return fs::path(buf);
}

bool env_flag_enabled(const char* name) {
    auto val = get_env_path(name);
    if (!val.has_value()) {
        return false;
    }
    std::string s = val->string();
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s == "1" || s == "true" || s == "yes" || s == "on";
}

fs::path user_home_dir() {
    if (auto p = get_env_path("HOME")) {
        return *p;
    }
    if (struct passwd* pw = getpwuid(getuid()); pw && pw->pw_dir && pw->pw_dir[0] != '\0') {
        return fs::path(pw->pw_dir);
    }
    std::error_code ec;
    auto cwd = fs::current_path(ec);
    return ec ? fs::path(".") : cwd;
}

fs::path exe_dir() {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            std::string s(buf.c_str());
            if (!s.empty()) {
                std::error_code ec;
                fs::path resolved = fs::weakly_canonical(fs::path(s), ec);
                if (!ec && !resolved.empty()) {
                    return resolved.parent_path();
                }
                return fs::path(s).parent_path();
            }
        }
    }
#else
    std::vector<char> buf(4096);
    for (;;) {
        ssize_t len = ::readlink("/proc/self/exe", buf.data(), buf.size() - 1);
        if (len < 0) {
            break;
        }
        if (static_cast<size_t>(len) < buf.size() - 1) {
            buf[static_cast<size_t>(len)] = '\0';
            return fs::path(buf.data()).parent_path();
        }
        if (buf.size() >= 65536) {
            buf[static_cast<size_t>(len)] = '\0';
            return fs::path(buf.data()).parent_path();
        }
        buf.resize(buf.size() * 2);
    }
#endif
    std::error_code ec;
    auto cwd = fs::current_path(ec);
    return ec ? fs::path(".") : cwd;
}
#endif

std::optional<fs::path> search_upward_for_repo(const fs::path& start) {
    if (start.empty()) {
        return std::nullopt;
    }
    std::error_code ec;
    fs::path cur = fs::weakly_canonical(start, ec);
    if (ec || cur.empty()) {
        cur = start;
    }
    for (int depth = 0; depth < 12; ++depth) {
        fs::path marker_cpp = cur / "assets" / "dashboard.html";
        ec.clear();
        if (fs::is_regular_file(marker_cpp, ec)) {
            return cur;
        }
        fs::path marker_py = cur / "minillama" / "assets" / "dashboard.html";
        ec.clear();
        if (fs::is_regular_file(marker_py, ec)) {
            return cur;
        }
        fs::path parent = cur.parent_path();
        if (parent.empty() || parent == cur) {
            break;
        }
        cur = parent;
    }
    return std::nullopt;
}

json default_config() {
    json whitelist = json::array({
        "*.huggingface.co",
        "*.hf.co",
        "*.github.com",
        "*.githubusercontent.com"
    });
    return json{
        {"whitelist", whitelist},
        {"outbound_whitelist", whitelist},
        {"denied_hosts", json::array()},
        {"webui", true},
        {"host", "127.0.0.1"},
        {"port", 11434},
        {"internal_port", 11436},
        {"llama_port", 11436},
        {"fa", true},
        {"flash_attention", true},
        {"cache_type", "f16"},
        {"kv_cache_type", "f16"},
        {"cache_type_custom", false},
        {"performance_profile", "turbo"},
        {"speculation_mode", "auto"},
        {"backend_sampling", false},
        {"process_priority", "normal"},
        {"numa_mode", "auto"},
        {"cache_reuse", 0},
        {"keep_alive", true},
        {"idle_unload_minutes", 0},
        {"max_loaded_models", 1},
        {"split_mode", "layer"},
        {"loop_gpu_placement", "auto"},
        {"backend", "auto"},
        {"engine_choice", json::object()},
        {"engine_prompt", true},
        {"logs", "on"},
        {"lan_mode", false}
    };
}

std::string format_timestamp() {
#ifdef _WIN32
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  static_cast<unsigned>(st.wYear),
                  static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay),
                  static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute),
                  static_cast<unsigned>(st.wSecond),
                  static_cast<unsigned>(st.wMilliseconds));
    return std::string(buf);
#else
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch()) % 1000;
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_val{};
    localtime_r(&t, &tm_val);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03u",
                  tm_val.tm_year + 1900,
                  tm_val.tm_mon + 1,
                  tm_val.tm_mday,
                  tm_val.tm_hour,
                  tm_val.tm_min,
                  tm_val.tm_sec,
                  static_cast<unsigned>(ms.count() < 0 ? 0 : ms.count()));
    return std::string(buf);
#endif
}

void write_log(const char* level, const std::string& tag, const std::string& msg) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    const std::string line = "[" + format_timestamp() + "] [" + level + "] [" + tag + "] " + msg + "\n";

    std::error_code ec;
    const fs::path dir = logs_dir();
    fs::create_directories(dir, ec);
    const fs::path log_file = dir / "minillama-cpp.log";

    std::ofstream ofs(log_file, std::ios::out | std::ios::app | std::ios::binary);
    if (ofs.is_open()) {
        ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
        ofs.flush();
    }

#ifdef _WIN32
    if (env_flag_enabled(L"MINILLAMA_LOG_STDERR")) {
#else
    if (env_flag_enabled("MINILLAMA_LOG_STDERR")) {
#endif
        std::cerr << line;
        std::cerr.flush();
    }
}

} // namespace

fs::path config_dir() {
#ifdef _WIN32
    if (auto override_dir = get_env_path(L"MINILLAMA_CONFIG_DIR")) {
        return *override_dir;
    }
    if (auto home_override = get_env_path(L"MINILLAMA_HOME")) {
        return *home_override;
    }
    if (auto appdata = get_env_path(L"APPDATA")) {
        return *appdata / "MiniLlama";
    }
    if (auto roaming = shell_folder_path(CSIDL_APPDATA)) {
        return *roaming / "MiniLlama";
    }
    return user_home_dir() / ".config" / "minillama";
#elif defined(__APPLE__)
    if (auto override_dir = get_env_path("MINILLAMA_CONFIG_DIR")) {
        return *override_dir;
    }
    if (auto home_override = get_env_path("MINILLAMA_HOME")) {
        return *home_override;
    }
    return user_home_dir() / "Library" / "Application Support" / "MiniLlama";
#else
    if (auto override_dir = get_env_path("MINILLAMA_CONFIG_DIR")) {
        return *override_dir;
    }
    if (auto home_override = get_env_path("MINILLAMA_HOME")) {
        return *home_override;
    }
    if (auto xdg = get_env_path("XDG_CONFIG_HOME")) {
        return *xdg / "minillama";
    }
    return user_home_dir() / ".config" / "minillama";
#endif
}

fs::path data_dir() {
#ifdef _WIN32
    if (auto override_dir = get_env_path(L"MINILLAMA_DATA_DIR")) {
        return *override_dir;
    }
    if (auto home_override = get_env_path(L"MINILLAMA_HOME")) {
        return *home_override;
    }
    if (auto localappdata = get_env_path(L"LOCALAPPDATA")) {
        return *localappdata / "MiniLlama";
    }
    if (auto local = shell_folder_path(CSIDL_LOCAL_APPDATA)) {
        return *local / "MiniLlama";
    }
    return user_home_dir() / ".local" / "share" / "minillama";
#elif defined(__APPLE__)
    if (auto override_dir = get_env_path("MINILLAMA_DATA_DIR")) {
        return *override_dir;
    }
    if (auto home_override = get_env_path("MINILLAMA_HOME")) {
        return *home_override;
    }
    return user_home_dir() / "Library" / "Application Support" / "MiniLlama";
#else
    if (auto override_dir = get_env_path("MINILLAMA_DATA_DIR")) {
        return *override_dir;
    }
    if (auto home_override = get_env_path("MINILLAMA_HOME")) {
        return *home_override;
    }
    if (auto xdg = get_env_path("XDG_DATA_HOME")) {
        return *xdg / "minillama";
    }
    return user_home_dir() / ".local" / "share" / "minillama";
#endif
}

fs::path models_dir() {
    return data_dir() / "models";
}

fs::path engines_dir() {
    return data_dir() / "engines";
}

fs::path logs_dir() {
    return data_dir() / "logs";
}

fs::path converted_sd_dir() {
    return data_dir() / "phone_converted_sd";
}

fs::path embedded_python_dir() {
    return data_dir() / "python_embed";
}

fs::path comfy_dir() {
    return data_dir() / "comfyui";
}

fs::path repo_root_dir() {
    if (auto found = search_upward_for_repo(exe_dir())) {
        return *found;
    }
    std::error_code ec;
    fs::path cwd = fs::current_path(ec);
    if (!ec) {
        if (auto found = search_upward_for_repo(cwd)) {
            return *found;
        }
    }
    return exe_dir();
}

fs::path assets_dir() {
    std::error_code ec;
    std::vector<fs::path> candidates = {
        exe_dir() / "assets",
        repo_root_dir() / "assets",
        repo_root_dir() / "minillama" / "assets",
    };
#ifdef _WIN32
    if (auto local_app = get_env_path(L"LOCALAPPDATA")) {
        candidates.push_back(*local_app / "Programs" / "MiniLlama" / "assets");
    }
#endif
    for (const auto& c : candidates) {
        ec.clear();
        if (fs::is_regular_file(c / "dashboard.html", ec)) {
            return c;
        }
    }
    for (const auto& c : candidates) {
        ec.clear();
        if (fs::is_directory(c, ec)) {
            return c;
        }
    }
    return exe_dir() / "assets";
}

fs::path config_file() {
    return config_dir() / "config.json";
}

json load_config() {
    std::lock_guard<std::mutex> lock(g_config_mutex);
    json cfg = default_config();

    const fs::path path = config_file();
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        return cfg;
    }

    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        return cfg;
    }

    json parsed = json::parse(ifs, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
        for (auto it = parsed.begin(); it != parsed.end(); ++it) {
            cfg[it.key()] = it.value();
        }
    }
    return cfg;
}

void save_config(const json& cfg) {
    std::lock_guard<std::mutex> lock(g_config_mutex);

    const fs::path path = config_file();
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);

    fs::path tmp_path = path;
    tmp_path += ".tmp";

    std::string serialized = cfg.dump(2);
    serialized.push_back('\n');

    {
        std::ofstream ofs(tmp_path, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!ofs.is_open()) {
            return;
        }
        ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmp_path, ec);
            return;
        }
    }

#ifdef _WIN32
    if (!MoveFileExW(tmp_path.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        // Fallback: remove destination and rename
        fs::remove(path, ec);
        ec.clear();
        fs::rename(tmp_path, path, ec);
        if (ec) {
            fs::remove(tmp_path, ec);
        }
    }
#else
    ec.clear();
    fs::rename(tmp_path, path, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
    }
#endif
}

std::string get_string(const json& cfg, const std::string& key, const std::string& fallback) {
    if (!cfg.is_object()) {
        return fallback;
    }
    auto it = cfg.find(key);
    if (it == cfg.end() || it->is_null()) {
        return fallback;
    }
    if (it->is_string()) {
        return it->get<std::string>();
    }
    if (it->is_number_integer()) {
        return std::to_string(it->get<int64_t>());
    }
    if (it->is_number_unsigned()) {
        return std::to_string(it->get<uint64_t>());
    }
    if (it->is_boolean()) {
        return it->get<bool>() ? "true" : "false";
    }
    return fallback;
}

int get_int(const json& cfg, const std::string& key, int fallback) {
    if (!cfg.is_object()) {
        return fallback;
    }
    auto it = cfg.find(key);
    if (it == cfg.end() || it->is_null()) {
        return fallback;
    }
    if (it->is_number_integer()) {
        return it->get<int>();
    }
    if (it->is_number_unsigned()) {
        return static_cast<int>(it->get<uint64_t>());
    }
    if (it->is_number_float()) {
        return static_cast<int>(it->get<double>());
    }
    if (it->is_boolean()) {
        return it->get<bool>() ? 1 : 0;
    }
    if (it->is_string()) {
        try {
            return std::stoi(it->get<std::string>());
        } catch (...) {
            return fallback;
        }
    }
    return fallback;
}

bool get_bool(const json& cfg, const std::string& key, bool fallback) {
    if (!cfg.is_object()) {
        return fallback;
    }
    auto it = cfg.find(key);
    if (it == cfg.end() || it->is_null()) {
        return fallback;
    }
    if (it->is_boolean()) {
        return it->get<bool>();
    }
    if (it->is_number_integer()) {
        return it->get<int64_t>() != 0;
    }
    if (it->is_number_unsigned()) {
        return it->get<uint64_t>() != 0;
    }
    if (it->is_string()) {
        std::string s = it->get<std::string>();
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (s == "true" || s == "1" || s == "yes" || s == "on") {
            return true;
        }
        if (s == "false" || s == "0" || s == "no" || s == "off") {
            return false;
        }
    }
    return fallback;
}

void ensure_directories() {
    const std::vector<fs::path> dirs = {
        config_dir(),
        data_dir(),
        models_dir(),
        engines_dir(),
        logs_dir(),
        converted_sd_dir(),
        embedded_python_dir(),
        comfy_dir()
    };
    for (const auto& dir : dirs) {
        std::error_code ec;
        fs::create_directories(dir, ec);
    }
}

void log_info(const std::string& tag, const std::string& msg) {
    write_log("INFO", tag, msg);
}

void log_warn(const std::string& tag, const std::string& msg) {
    write_log("WARN", tag, msg);
}

void log_error(const std::string& tag, const std::string& msg) {
    write_log("ERROR", tag, msg);
}

} // namespace minillama::config
