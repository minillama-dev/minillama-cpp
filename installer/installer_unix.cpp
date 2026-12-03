// MiniLlama Self-Extracting Modular GUI & CLI Installer for Linux and macOS
// Uses the exact same MLLMPACK binary trailer format as MiniLlama-Setup.exe.
// Launches a sleek dark-mode local app window (with native Finder/Zenity/KDialog
// folder browser) and automatically falls back to CLI/silent mode on headless shells.

#if !defined(_WIN32)

#include "httplib.h"
#include "json.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kAppVersion = "1.2.0-cpp";
constexpr char kPackMagic[8] = {'M', 'L', 'L', 'M', 'P', 'A', 'C', 'K'};
constexpr uint32_t kPackVersion = 1;
constexpr uint64_t kTrailerSize = 24;

#if defined(__APPLE__)
constexpr bool kIsMac = true;
#if defined(__aarch64__) || defined(__arm64__)
constexpr const char* kPlatformLabel = "macOS · Apple Silicon (ARM64)";
#else
constexpr const char* kPlatformLabel = "macOS · Intel (x86_64)";
#endif
#else
constexpr bool kIsMac = false;
#if defined(__aarch64__) || defined(__arm64__)
constexpr const char* kPlatformLabel = "Linux · ARM64";
#else
constexpr const char* kPlatformLabel = "Linux · x86_64";
#endif
#endif

struct PackEntry {
    std::string rel_path;
    uint64_t data_offset = 0;
    uint64_t file_size = 0;
};

struct InstallOptions {
    std::string install_dir;
    bool install_llm = true;
    bool install_python_comfy = true;
    bool add_to_path = true;
    bool create_launcher = true;
    bool silent = false;
    bool cli_mode = false;
    bool uninstall = false;
};

struct InstallerState {
    std::mutex mu;
    std::string phase = "idle"; // idle | running | done | error
    int progress = 0;
    std::string step = "Ready to install MiniLlama";
    std::string error;
    std::string installed_dir;
    std::string binary_path;
    std::vector<std::string> logs;
    std::atomic<bool> should_exit{false};
};

// ---------------------------------------------------------------------------
// Path & Process Helpers
// ---------------------------------------------------------------------------

std::string get_home_dir() {
    if (const char* env_home = std::getenv("HOME"); env_home && env_home[0] != '\0') {
        return std::string(env_home);
    }
    if (struct passwd* pw = getpwuid(getuid()); pw && pw->pw_dir) {
        return std::string(pw->pw_dir);
    }
    return "/tmp";
}

std::string default_install_dir() {
    const std::string home = get_home_dir();
    if constexpr (kIsMac) {
        return home + "/Applications/MiniLlama";
    } else {
        if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] != '\0') {
            return std::string(xdg) + "/minillama";
        }
        return home + "/.local/share/minillama";
    }
}

std::string expand_tilde(std::string p) {
    if (!p.empty() && p[0] == '~' && (p.size() == 1 || p[1] == '/')) {
        return get_home_dir() + p.substr(1);
    }
    return p;
}

fs::path get_self_exe_path(const char* argv0) {
#if defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::string buf(size, '\0');
        if (_NSGetExecutablePath(buf.data(), &size) == 0) {
            char resolved[PATH_MAX];
            if (realpath(buf.c_str(), resolved) != nullptr) {
                return fs::path(resolved);
            }
            return fs::path(buf.c_str());
        }
    }
#else
    char buf[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return fs::path(buf);
    }
#endif
    std::error_code ec;
    return fs::canonical(fs::path(argv0 ? argv0 : ""), ec);
}

std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') {
            out += "'\\''";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('\'');
    return out;
}

bool command_exists(const std::string& cmd) {
    const std::string probe = "command -v " + shell_quote(cmd) + " >/dev/null 2>&1";
    return std::system(probe.c_str()) == 0;
}

std::string capture_shell(const std::string& cmd) {
    std::string out;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return out;
    char buf[512];
    while (fgets(buf, sizeof(buf), pipe) != nullptr) {
        out += buf;
    }
    pclose(pipe);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return out;
}

void spawn_detached(const std::vector<std::string>& argv) {
    if (argv.empty()) return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        std::vector<char*> cargs;
        cargs.reserve(argv.size() + 1);
        for (const auto& a : argv) cargs.push_back(const_cast<char*>(a.c_str()));
        cargs.push_back(nullptr);
        execvp(cargs[0], cargs.data());
        _exit(127);
    }
}

std::string random_token_hex() {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::uniform_int_distribution<uint64_t> dist;
    std::ostringstream oss;
    oss << std::hex << dist(gen) << dist(gen);
    return oss.str();
}

// ---------------------------------------------------------------------------
// MLLMPACK Self-Extracting Archive Reader
// ---------------------------------------------------------------------------

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64_le(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= (static_cast<uint64_t>(p[i]) << (8 * i));
    }
    return v;
}

bool read_mllmpack_manifest(const fs::path& exe_path, std::vector<PackEntry>& entries, std::string& error) {
    entries.clear();
    std::ifstream ifs(exe_path, std::ios::binary);
    if (!ifs) {
        error = "Failed to open installer executable: " + exe_path.string();
        return false;
    }

    ifs.seekg(0, std::ios::end);
    const std::streamoff end_pos = ifs.tellg();
    if (end_pos < static_cast<std::streamoff>(kTrailerSize)) {
        error = "Installer payload missing (file too small).";
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(end_pos);

    uint8_t trailer[kTrailerSize];
    ifs.seekg(static_cast<std::streamoff>(file_size - kTrailerSize), std::ios::beg);
    ifs.read(reinterpret_cast<char*>(trailer), sizeof(trailer));
    if (!ifs) {
        error = "Failed to read MLLMPACK trailer.";
        return false;
    }

    if (std::memcmp(trailer + 16, kPackMagic, sizeof(kPackMagic)) != 0) {
        error = "No embedded MLLMPACK payload found in this installer binary.";
        return false;
    }

    const uint64_t manifest_offset = read_u64_le(trailer);
    const uint32_t file_count = read_u32_le(trailer + 8);
    const uint32_t version = read_u32_le(trailer + 12);
    if (version != kPackVersion || manifest_offset >= file_size - kTrailerSize || file_count == 0 || file_count > 4096) {
        error = "Corrupt MLLMPACK manifest header.";
        return false;
    }

    uint64_t cursor = manifest_offset;
    const uint64_t payload_end = file_size - kTrailerSize;

    for (uint32_t i = 0; i < file_count; ++i) {
        if (cursor + 4 > payload_end) {
            error = "Truncated MLLMPACK entry header.";
            return false;
        }
        uint8_t len_buf[4];
        ifs.seekg(static_cast<std::streamoff>(cursor), std::ios::beg);
        ifs.read(reinterpret_cast<char*>(len_buf), 4);
        const uint32_t path_len = read_u32_le(len_buf);
        cursor += 4;

        if (path_len == 0 || path_len > 1024 || cursor + path_len + 8 > payload_end) {
            error = "Invalid MLLMPACK entry path length.";
            return false;
        }

        std::string rel(path_len, '\0');
        ifs.read(rel.data(), static_cast<std::streamsize>(path_len));
        cursor += path_len;

        uint8_t sz_buf[8];
        ifs.read(reinterpret_cast<char*>(sz_buf), 8);
        const uint64_t entry_size = read_u64_le(sz_buf);
        cursor += 8;

        if (cursor + entry_size > payload_end) {
            error = "Truncated MLLMPACK entry payload: " + rel;
            return false;
        }

        entries.push_back(PackEntry{std::move(rel), cursor, entry_size});
        cursor += entry_size;
    }

    return true;
}

bool read_pack_entry_bytes(const fs::path& exe_path, const PackEntry& entry, std::string& out) {
    std::ifstream ifs(exe_path, std::ios::binary);
    if (!ifs) return false;
    out.resize(static_cast<size_t>(entry.file_size));
    ifs.seekg(static_cast<std::streamoff>(entry.data_offset), std::ios::beg);
    ifs.read(out.data(), static_cast<std::streamsize>(entry.file_size));
    return static_cast<bool>(ifs);
}

bool extract_pack_entry(const fs::path& exe_path, const PackEntry& entry, const fs::path& dest_path, std::string& error) {
    std::error_code ec;
    if (dest_path.has_parent_path()) {
        fs::create_directories(dest_path.parent_path(), ec);
        if (ec) {
            error = "Failed to create directory: " + dest_path.parent_path().string();
            return false;
        }
    }

    std::ifstream ifs(exe_path, std::ios::binary);
    if (!ifs) {
        error = "Failed to open installer archive for extraction.";
        return false;
    }
    std::ofstream ofs(dest_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        error = "Failed to write file: " + dest_path.string();
        return false;
    }

    ifs.seekg(static_cast<std::streamoff>(entry.data_offset), std::ios::beg);
    std::array<char, 65536> buf{};
    uint64_t remaining = entry.file_size;
    while (remaining > 0) {
        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, buf.size()));
        ifs.read(buf.data(), static_cast<std::streamsize>(chunk));
        if (!ifs) {
            error = "Read error while extracting " + entry.rel_path;
            return false;
        }
        ofs.write(buf.data(), static_cast<std::streamsize>(chunk));
        if (!ofs) {
            error = "Write error while extracting " + dest_path.string();
            return false;
        }
        remaining -= chunk;
    }
    return true;
}

// ---------------------------------------------------------------------------
// State Logging & Subprocess Runner
// ---------------------------------------------------------------------------

void log_line(InstallerState& st, const std::string& msg, bool echo_stdout = false) {
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.logs.push_back(msg);
        if (st.logs.size() > 400) {
            st.logs.erase(st.logs.begin(), st.logs.begin() + 100);
        }
    }
    if (echo_stdout) {
        std::cout << msg << std::endl;
    }
}

void set_progress(InstallerState& st, int pct, const std::string& step_msg, bool echo_stdout = false) {
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.progress = std::clamp(pct, 0, 100);
        st.step = step_msg;
    }
    log_line(st, "[" + std::to_string(std::clamp(pct, 0, 100)) + "%] " + step_msg, echo_stdout);
}

int run_streaming_command(const std::string& cmd, InstallerState& st, bool echo_stdout) {
    const std::string wrapped = cmd + " 2>&1";
    FILE* pipe = popen(wrapped.c_str(), "r");
    if (!pipe) return -1;
    char line[512];
    while (fgets(line, sizeof(line), pipe) != nullptr) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (!s.empty()) {
            log_line(st, "  " + s, echo_stdout);
        }
    }
    const int rc = pclose(pipe);
    if (WIFEXITED(rc)) return WEXITSTATUS(rc);
    return rc;
}

// ---------------------------------------------------------------------------
// PATH, Desktop Shortcut / macOS .app Bundle, and Uninstaller Generation
// ---------------------------------------------------------------------------

void append_path_to_rc_file(const fs::path& rc_path, const std::string& bin_dir, InstallerState& st, bool echo) {
    const std::string marker = "# Added by MiniLlama Installer";
    std::string content;
    {
        std::ifstream ifs(rc_path);
        if (ifs) {
            std::ostringstream oss;
            oss << ifs.rdbuf();
            content = oss.str();
        }
    }
    if (content.find(bin_dir) != std::string::npos || content.find(marker) != std::string::npos) {
        return;
    }
    std::ofstream ofs(rc_path, std::ios::app);
    if (ofs) {
        ofs << "\n" << marker << "\n"
            << "export PATH=\"" << bin_dir << ":$PATH\"\n";
        log_line(st, "  Updated shell profile: " + rc_path.string(), echo);
    }
}

void setup_unix_path(const fs::path& bin_path, InstallerState& st, bool echo) {
    const fs::path home(get_home_dir());
    const fs::path local_bin = home / ".local" / "bin";
    std::error_code ec;
    fs::create_directories(local_bin, ec);

    const fs::path link_local = local_bin / "minillama";
    fs::remove(link_local, ec);
    fs::create_symlink(bin_path, link_local, ec);
    if (!ec) {
        log_line(st, "  Linked command: " + link_local.string() + " -> " + bin_path.string(), echo);
    }

    // Also link /usr/local/bin/minillama if user already has write permission (e.g. Homebrew macOS)
    const fs::path usr_local_bin("/usr/local/bin");
    if (access(usr_local_bin.c_str(), W_OK) == 0) {
        const fs::path link_global = usr_local_bin / "minillama";
        fs::remove(link_global, ec);
        fs::create_symlink(bin_path, link_global, ec);
        if (!ec) {
            log_line(st, "  Linked command: " + link_global.string(), echo);
        }
    }

    const std::string export_dir = local_bin.string();
    if constexpr (kIsMac) {
        append_path_to_rc_file(home / ".zshrc", export_dir, st, echo);
        append_path_to_rc_file(home / ".zprofile", export_dir, st, echo);
        append_path_to_rc_file(home / ".bash_profile", export_dir, st, echo);
    } else {
        append_path_to_rc_file(home / ".bashrc", export_dir, st, echo);
        append_path_to_rc_file(home / ".zshrc", export_dir, st, echo);
        append_path_to_rc_file(home / ".profile", export_dir, st, echo);
    }
}

void create_desktop_launcher(const fs::path& install_dir, const fs::path& bin_path, InstallerState& st, bool echo) {
    const fs::path home(get_home_dir());
    std::error_code ec;

    if constexpr (kIsMac) {
        const fs::path app_bundle = home / "Applications" / "MiniLlama.app";
        const fs::path macos_dir = app_bundle / "Contents" / "MacOS";
        const fs::path res_dir = app_bundle / "Contents" / "Resources";
        fs::create_directories(macos_dir, ec);
        fs::create_directories(res_dir, ec);

        // Copy icon PNG for Resources
        const fs::path icon_src = install_dir / "assets" / "icon-512.png";
        if (fs::is_regular_file(icon_src, ec)) {
            fs::copy_file(icon_src, res_dir / "minillama.png", fs::copy_options::overwrite_existing, ec);
            // Convert PNG -> ICNS cleanly on macOS using built-in sips + iconutil if available
            const fs::path iconset = res_dir / "minillama.iconset";
            fs::create_directories(iconset, ec);
            if (command_exists("sips") && command_exists("iconutil")) {
                const int sizes[] = {16, 32, 64, 128, 256, 512};
                for (int sz : sizes) {
                    const std::string out_png = (iconset / ("icon_" + std::to_string(sz) + "x" + std::to_string(sz) + ".png")).string();
                    const std::string cmd = "sips -z " + std::to_string(sz) + " " + std::to_string(sz) + " " +
                                            shell_quote(icon_src.string()) + " --out " + shell_quote(out_png) + " >/dev/null 2>&1";
                    std::system(cmd.c_str());
                }
                const std::string icns_cmd = "iconutil -c icns " + shell_quote(iconset.string()) +
                                             " -o " + shell_quote((res_dir / "AppIcon.icns").string()) + " >/dev/null 2>&1";
                std::system(icns_cmd.c_str());
            }
            fs::remove_all(iconset, ec);
        }

        // Write Info.plist
        std::ofstream plist(app_bundle / "Contents" / "Info.plist", std::ios::trunc);
        plist << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
              << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
              << "<plist version=\"1.0\">\n<dict>\n"
              << "  <key>CFBundleName</key><string>MiniLlama</string>\n"
              << "  <key>CFBundleDisplayName</key><string>MiniLlama</string>\n"
              << "  <key>CFBundleIdentifier</key><string>com.minillama.desktop</string>\n"
              << "  <key>CFBundleVersion</key><string>" << kAppVersion << "</string>\n"
              << "  <key>CFBundleExecutable</key><string>MiniLlama</string>\n"
              << "  <key>CFBundlePackageType</key><string>APPL</string>\n"
              << "  <key>CFBundleIconFile</key><string>AppIcon</string>\n"
              << "  <key>LSMinimumSystemVersion</key><string>12.0</string>\n"
              << "</dict>\n</plist>\n";

        // Write launcher executable
        const fs::path launcher = macos_dir / "MiniLlama";
        {
            std::ofstream sh(launcher, std::ios::trunc);
            sh << "#!/bin/sh\n"
               << "BIN=" << shell_quote(bin_path.string()) << "\n"
               << "\"$BIN\" start >/dev/null 2>&1 &\n"
               << "sleep 1\n"
               << "open http://127.0.0.1:11434/\n";
        }
        chmod(launcher.c_str(), 0755);
        log_line(st, "  Created macOS app bundle: " + app_bundle.string(), echo);
    } else {
        const fs::path apps_dir = home / ".local" / "share" / "applications";
        const fs::path icons_dir = home / ".local" / "share" / "icons" / "hicolor" / "256x256" / "apps";
        fs::create_directories(apps_dir, ec);
        fs::create_directories(icons_dir, ec);

        const fs::path icon_src = install_dir / "assets" / "minillama.png";
        const fs::path icon_dst = icons_dir / "minillama.png";
        if (fs::is_regular_file(icon_src, ec)) {
            fs::copy_file(icon_src, icon_dst, fs::copy_options::overwrite_existing, ec);
        }

        const fs::path launch_sh = install_dir / "launch-minillama.sh";
        {
            std::ofstream sh(launch_sh, std::ios::trunc);
            sh << "#!/bin/sh\n"
               << "BIN=" << shell_quote(bin_path.string()) << "\n"
               << "exec \"$BIN\" app\n";
        }
        chmod(launch_sh.c_str(), 0755);

        const fs::path desktop_file = apps_dir / "minillama.desktop";
        {
            std::ofstream df(desktop_file, std::ios::trunc);
            df << "[Desktop Entry]\n"
               << "Type=Application\n"
               << "Name=MiniLlama\n"
               << "Comment=Private Local AI Studio (Chat, Images, Music & Video)\n"
               << "Exec=" << launch_sh.string() << "\n"
               << "Icon=" << icon_dst.string() << "\n"
               << "Terminal=false\n"
               << "Categories=Development;Utility;Graphics;AudioVideo;\n";
        }
        chmod(desktop_file.c_str(), 0755);
        if (command_exists("update-desktop-database")) {
            std::system(("update-desktop-database " + shell_quote(apps_dir.string()) + " >/dev/null 2>&1").c_str());
        }
        log_line(st, "  Created Linux desktop launcher: " + desktop_file.string(), echo);
    }
}

void write_uninstaller_script(const fs::path& install_dir, InstallerState& st, bool echo) {
    const fs::path uninst = install_dir / "uninstall-minillama.sh";
    std::ofstream sh(uninst, std::ios::trunc);
    sh << "#!/bin/sh\n"
       << "set -e\n"
       << "echo \"Uninstalling MiniLlama from " << install_dir.string() << "...\"\n"
       << shell_quote((install_dir / "minillama").string()) << " autostart off 2>/dev/null || true\n"
       << shell_quote((install_dir / "minillama").string()) << " kill 2>/dev/null || true\n"
       << "rm -f \"$HOME/.local/bin/minillama\"\n"
       << "rm -f /usr/local/bin/minillama 2>/dev/null || true\n"
       << "rm -rf \"$HOME/Applications/MiniLlama.app\"\n"
       << "rm -f \"$HOME/.local/share/applications/minillama.desktop\"\n"
       << "rm -f \"$HOME/.local/share/icons/hicolor/256x256/apps/minillama.png\"\n"
       << "rm -rf " << shell_quote(install_dir.string()) << "\n"
       << "echo \"MiniLlama uninstalled cleanly.\"\n";
    chmod(uninst.c_str(), 0755);
    log_line(st, "  Wrote uninstaller: " + uninst.string(), echo);
}

// ---------------------------------------------------------------------------
// Core Installation Worker
// ---------------------------------------------------------------------------

void perform_installation(const fs::path& self_exe,
                          const std::vector<PackEntry>& entries,
                          const InstallOptions& opts,
                          InstallerState& st,
                          bool echo_stdout) {
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.phase = "running";
        st.error.clear();
        st.progress = 2;
        st.step = "Preparing installation directory...";
        st.logs.clear();
    }

    const fs::path target_dir = fs::path(expand_tilde(opts.install_dir.empty() ? default_install_dir() : opts.install_dir));
    std::error_code ec;
    fs::create_directories(target_dir, ec);
    if (ec) {
        std::lock_guard<std::mutex> lk(st.mu);
        st.phase = "error";
        st.error = "Cannot create install folder: " + target_dir.string() + " (" + ec.message() + ")";
        return;
    }

    set_progress(st, 8, "Extracting MiniLlama runtime & studio assets...", echo_stdout);
    fs::path extracted_bin = target_dir / "minillama";

    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const fs::path dst = target_dir / fs::path(e.rel_path);
        std::string err;
        if (!extract_pack_entry(self_exe, e, dst, err)) {
            std::lock_guard<std::mutex> lk(st.mu);
            st.phase = "error";
            st.error = err;
            return;
        }
        if (e.rel_path == "minillama") {
            chmod(dst.c_str(), 0755);
            extracted_bin = dst;
        }
        const int pct = 8 + static_cast<int>(((i + 1) * 20) / std::max<size_t>(1, entries.size()));
        set_progress(st, pct, "Extracted " + e.rel_path, echo_stdout);
    }

    if (opts.add_to_path) {
        set_progress(st, 32, "Registering 'minillama' command in PATH...", echo_stdout);
        setup_unix_path(extracted_bin, st, echo_stdout);
    }

    if (opts.create_launcher) {
        set_progress(st, 38, kIsMac ? "Creating MiniLlama.app launcher..." : "Creating desktop application entry...", echo_stdout);
        create_desktop_launcher(target_dir, extracted_bin, st, echo_stdout);
    }

    write_uninstaller_script(target_dir, st, echo_stdout);

    if (opts.install_llm) {
        set_progress(st, 45, "Installing local LLM engine (llama.cpp)...", echo_stdout);
        const int rc = run_streaming_command(shell_quote(extracted_bin.string()) + " engine install", st, echo_stdout);
        if (rc != 0) {
            log_line(st, "  Note: llama.cpp auto-download returned code " + std::to_string(rc) + " (you can retry anytime via 'minillama engine install').", echo_stdout);
        }
    }

    if (opts.install_python_comfy) {
        set_progress(st, 68, "Setting up Embedded Python runtime...", echo_stdout);
        const int rc_py = run_streaming_command(shell_quote(extracted_bin.string()) + " python install", st, echo_stdout);
        if (rc_py != 0) {
            log_line(st, "  Note: Embedded Python setup returned code " + std::to_string(rc_py) + ".", echo_stdout);
        }
        set_progress(st, 82, "Installing ComfyUI Media Studio (Image, Music & Video)...", echo_stdout);
        const int rc_cmf = run_streaming_command(shell_quote(extracted_bin.string()) + " comfy install", st, echo_stdout);
        if (rc_cmf != 0) {
            log_line(st, "  Note: ComfyUI setup returned code " + std::to_string(rc_cmf) + " (retry anytime via 'minillama comfy install').", echo_stdout);
        }
    }

    set_progress(st, 95, "Enabling background autostart & launching daemon...", echo_stdout);
    run_streaming_command(shell_quote(extracted_bin.string()) + " autostart on", st, echo_stdout);
    spawn_detached({extracted_bin.string(), "daemon", "--background"});

    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.installed_dir = target_dir.string();
        st.binary_path = extracted_bin.string();
        st.progress = 100;
        st.step = "MiniLlama installed successfully!";
        st.phase = "done";
    }
    log_line(st, "[100%] MiniLlama is ready! Run 'minillama' from any terminal or click Launch.", echo_stdout);
}

// ---------------------------------------------------------------------------
// Native OS Folder Browser Dialog
// ---------------------------------------------------------------------------

std::string open_native_folder_dialog(const std::string& current_dir) {
    if constexpr (kIsMac) {
        const std::string script =
            "osascript -e 'POSIX path of (choose folder with prompt \"Select MiniLlama Install Folder\")' 2>/dev/null";
        std::string picked = capture_shell(script);
        while (picked.size() > 1 && picked.back() == '/') picked.pop_back();
        return picked;
    } else {
        if (command_exists("zenity")) {
            return capture_shell("zenity --file-selection --directory --title=\"Select MiniLlama Install Folder\" --filename=" +
                                 shell_quote(expand_tilde(current_dir) + "/") + " 2>/dev/null");
        }
        if (command_exists("kdialog")) {
            return capture_shell("kdialog --getexistingdirectory " + shell_quote(expand_tilde(current_dir)) +
                                 " --title \"Select MiniLlama Install Folder\" 2>/dev/null");
        }
        return "";
    }
}

bool launch_gui_window(const std::string& url) {
    if constexpr (kIsMac) {
        const std::vector<std::string> mac_browsers = {
            "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
            "/Applications/Brave Browser.app/Contents/MacOS/Brave Browser",
            "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
            "/Applications/Chromium.app/Contents/MacOS/Chromium",
        };
        for (const auto& b : mac_browsers) {
            if (access(b.c_str(), X_OK) == 0) {
                spawn_detached({b, "--app=" + url, "--window-size=680,760", "--new-window"});
                return true;
            }
        }
        spawn_detached({"open", url});
        return true;
    } else {
        const char* disp = std::getenv("DISPLAY");
        const char* wayland = std::getenv("WAYLAND_DISPLAY");
        if ((!disp || disp[0] == '\0') && (!wayland || wayland[0] == '\0')) {
            return false;
        }
        for (const std::string& b : {"google-chrome", "chromium", "chromium-browser", "brave-browser", "microsoft-edge"}) {
            if (command_exists(b)) {
                spawn_detached({b, "--app=" + url, "--window-size=680,760", "--new-window"});
                return true;
            }
        }
        if (command_exists("xdg-open")) {
            spawn_detached({"xdg-open", url});
            return true;
        }
        return false;
    }
}

// ---------------------------------------------------------------------------
// Stealth Dark Obsidian + Emerald-Sapphire Aurora Installer UI
// ---------------------------------------------------------------------------

constexpr const char* kInstallerHtml = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>MiniLlama Installer</title>
<style>
  :root {
    --bg:#06080c; --card:#0d1118; --card2:#131924; --line:rgba(255,255,255,.08);
    --line-hi:rgba(255,255,255,.16); --text:#f1f5f9; --muted:#8695ab;
    --accent:#10b981; --accent2:#3b82f6;
    --grad:linear-gradient(135deg,#10b981 0%,#2dd4bf 48%,#3b82f6 100%);
    font-family:Inter,-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;
  }
  *{box-sizing:border-box}
  body{
    margin:0; min-height:100vh; background:var(--bg); color:var(--text);
    display:grid; place-items:center; padding:20px;
    background-image:radial-gradient(ellipse 560px 340px at 50% 10%, rgba(16,185,129,.12), rgba(59,130,246,.09) 45%, transparent 75%);
  }
  .shell{
    width:min(640px,100%); background:var(--card); border:1px solid var(--line-hi);
    border-radius:24px; box-shadow:0 24px 64px rgba(0,0,0,.62); overflow:hidden;
  }
  .head{
    padding:22px 26px 18px; border-bottom:1px solid var(--line);
    display:flex; align-items:center; justify-content:space-between; gap:14px;
    background:linear-gradient(180deg,rgba(16,185,129,.07),transparent);
  }
  .brand{display:flex;align-items:center;gap:14px}
  .brand img{width:46px;height:46px;border-radius:50%;object-fit:contain}
  .brand h1{margin:0;font-size:20px;font-weight:700;letter-spacing:-.02em}
  .brand p{margin:2px 0 0;font-size:12.5px;color:var(--muted)}
  .pill{
    font-size:11px;font-weight:650;padding:4px 10px;border-radius:999px;
    background:rgba(16,185,129,.14);color:var(--accent);white-space:nowrap;
  }
  .body{padding:22px 26px;display:grid;gap:18px}
  .sec-title{font-size:12px;font-weight:700;letter-spacing:.05em;text-transform:uppercase;color:var(--muted);margin-bottom:8px}
  .dir-row{display:flex;gap:8px}
  input[type=text]{
    flex:1; padding:10px 13px; border-radius:12px; background:var(--card2);
    border:1px solid var(--line-hi); color:var(--text); font-size:13.5px; outline:none;
  }
  input[type=text]:focus{border-color:var(--accent)}
  .mods{display:grid;gap:9px}
  .mod{
    display:flex; align-items:center; gap:13px; padding:12px 14px; border-radius:14px;
    background:var(--card2); border:1px solid var(--line); cursor:pointer; transition:.15s;
  }
  .mod:hover{border-color:var(--line-hi)}
  .mod.on{border-color:rgba(16,185,129,.45);background:rgba(16,185,129,.06)}
  .mod input{width:18px;height:18px;accent-color:var(--accent);flex:0 0 18px}
  .mod-info{flex:1;min-width:0}
  .mod-info strong{display:block;font-size:13.5px}
  .mod-info span{display:block;font-size:12px;color:var(--muted);margin-top:1px}
  .mod-sz{font-size:11px;font-weight:650;color:var(--muted);padding:3px 8px;border-radius:999px;background:rgba(255,255,255,.05)}
  .btn{
    padding:10px 16px; border-radius:12px; font-size:13.5px; font-weight:600; cursor:pointer;
    border:1px solid var(--line-hi); background:var(--card2); color:var(--text); transition:.15s;
  }
  .btn:hover:not(:disabled){background:#1d2536}
  .btn.primary{
    background:var(--accent); border-color:transparent; color:#04150e; font-weight:700;
    box-shadow:0 6px 20px rgba(16,185,129,.26);
  }
  .btn.primary:hover:not(:disabled){background:#34d399}
  .btn:disabled{opacity:.45;cursor:not-allowed}
  .prog-wrap{display:none;gap:10px}
  .prog-wrap.on{display:grid}
  .bar-meta{display:flex;justify-content:space-between;font-size:12.5px;color:var(--text)}
  .bar{height:8px;border-radius:999px;background:#1a2230;overflow:hidden}
  .bar>span{display:block;height:100%;width:0%;background:var(--grad);transition:width .25s ease}
  .log{
    margin:0; padding:11px 13px; border-radius:12px; background:#070a0f; border:1px solid var(--line);
    font-family:ui-monospace,Menlo,Consolas,monospace; font-size:11.5px; color:#9fb0c7;
    max-height:175px; overflow:auto; white-space:pre-wrap; word-break:break-word;
  }
  .foot{
    padding:15px 26px; border-top:1px solid var(--line); background:#0a0d13;
    display:flex; align-items:center; justify-content:space-between; gap:10px;
  }
</style>
</head>
<body>
<div class="shell">
  <div class="head">
    <div class="brand">
      <img src="/logo.png" alt="MiniLlama">
      <div>
        <h1>MiniLlama Installer</h1>
        <p id="plat-sub">Detecting platform…</p>
      </div>
    </div>
    <span class="pill" id="ver-pill">v1.2.0-cpp</span>
  </div>

  <div class="body">
    <div id="config-panel" style="display:grid;gap:18px">
      <div>
        <div class="sec-title">Install Location</div>
        <div class="dir-row">
          <input type="text" id="install-dir" placeholder="Install directory">
          <button class="btn" id="browse-btn" type="button">Browse…</button>
        </div>
      </div>

      <div>
        <div class="sec-title">Select Modules</div>
        <div class="mods">
          <label class="mod on">
            <input type="checkbox" checked disabled>
            <div class="mod-info">
              <strong>MiniLlama Core &amp; Studio Dashboard</strong>
              <span>Native C++20 daemon, CLI, and modern dark studio web UI</span>
            </div>
            <span class="mod-sz">Required</span>
          </label>
          <label class="mod on">
            <input type="checkbox" id="opt-llm" checked>
            <div class="mod-info">
              <strong>Local LLM Engine (llama.cpp)</strong>
              <span>Hardware-accelerated GGUF chat &amp; vision inference</span>
            </div>
            <span class="mod-sz">~180 MB</span>
          </label>
          <label class="mod on">
            <input type="checkbox" id="opt-comfy" checked>
            <div class="mod-info">
              <strong>Embedded Python + ComfyUI Media Studio</strong>
              <span>Local Image (FLUX/SDXL), Music (ACE-Step) &amp; Video (Wan) generation</span>
            </div>
            <span class="mod-sz">~4.5 GB</span>
          </label>
          <label class="mod on">
            <input type="checkbox" id="opt-path" checked>
            <div class="mod-info">
              <strong>Add <code>minillama</code> Command to PATH</strong>
              <span>Run <code>minillama</code> directly from any terminal shell</span>
            </div>
            <span class="mod-sz">CLI</span>
          </label>
          <label class="mod on">
            <input type="checkbox" id="opt-launcher" checked>
            <div class="mod-info">
              <strong id="launcher-title">Desktop Application Launcher</strong>
              <span id="launcher-sub">Adds MiniLlama icon to your Applications menu</span>
            </div>
            <span class="mod-sz">App</span>
          </label>
        </div>
      </div>
    </div>

    <div class="prog-wrap" id="prog-wrap">
      <div class="bar-meta"><strong id="step-txt">Installing…</strong><span id="pct-txt">0%</span></div>
      <div class="bar"><span id="bar-fill"></span></div>
      <pre class="log" id="log-box"></pre>
    </div>
  </div>

  <div class="foot">
    <button class="btn" id="cancel-btn" type="button">Close</button>
    <div style="display:flex;gap:8px">
      <button class="btn primary" id="install-btn" type="button">Install MiniLlama</button>
      <button class="btn primary" id="launch-btn" type="button" style="display:none">Launch MiniLlama →</button>
    </div>
  </div>
</div>
<script>
const tok = new URLSearchParams(location.search).get('t') || '';
const hdr = {'Content-Type':'application/json','X-Installer-Token':tok};
const $ = id => document.getElementById(id);

document.querySelectorAll('.mod input[type=checkbox]').forEach(cb => {
  cb.addEventListener('change', () => cb.closest('.mod').classList.toggle('on', cb.checked));
});

fetch('/api/info', {headers: hdr}).then(r => r.json()).then(d => {
  $('plat-sub').textContent = d.platform;
  $('ver-pill').textContent = 'v' + d.version;
  $('install-dir').value = d.default_dir;
  if (d.is_mac) {
    $('launcher-title').textContent = 'Create MiniLlama.app in ~/Applications';
    $('launcher-sub').textContent = 'Adds double-clickable MiniLlama.app with icon';
  }
});

$('browse-btn').addEventListener('click', async () => {
  $('browse-btn').disabled = true;
  try {
    const r = await fetch('/api/browse', {method:'POST', headers: hdr, body: JSON.stringify({current: $('install-dir').value})});
    const d = await r.json();
    if (d.path) $('install-dir').value = d.path;
  } finally { $('browse-btn').disabled = false; }
});

$('install-btn').addEventListener('click', async () => {
  $('install-btn').disabled = true;
  $('config-panel').style.opacity = '.55';
  $('config-panel').style.pointerEvents = 'none';
  $('prog-wrap').classList.add('on');
  await fetch('/api/install', {
    method:'POST', headers: hdr,
    body: JSON.stringify({
      install_dir: $('install-dir').value.trim(),
      install_llm: $('opt-llm').checked,
      install_python_comfy: $('opt-comfy').checked,
      add_to_path: $('opt-path').checked,
      create_launcher: $('opt-launcher').checked,
    })
  });
  const poll = setInterval(async () => {
    const r = await fetch('/api/status', {headers: hdr});
    const s = await r.json();
    $('step-txt').textContent = s.error ? ('Error: ' + s.error) : s.step;
    $('pct-txt').textContent = s.progress + '%';
    $('bar-fill').style.width = Math.max(2, s.progress) + '%';
    $('log-box').textContent = (s.logs || []).join('\n');
    $('log-box').scrollTop = $('log-box').scrollHeight;
    if (s.phase === 'done') {
      clearInterval(poll);
      $('install-btn').style.display = 'none';
      $('launch-btn').style.display = 'inline-block';
      $('cancel-btn').textContent = 'Finish';
    } else if (s.phase === 'error') {
      clearInterval(poll);
      $('install-btn').disabled = false;
      $('config-panel').style.opacity = '1';
      $('config-panel').style.pointerEvents = 'auto';
    }
  }, 400);
});

$('launch-btn').addEventListener('click', async () => {
  await fetch('/api/launch', {method:'POST', headers: hdr, body:'{}'});
  setTimeout(() => window.close(), 400);
});
$('cancel-btn').addEventListener('click', async () => {
  await fetch('/api/quit', {method:'POST', headers: hdr, body:'{}'});
  setTimeout(() => window.close(), 250);
});
</script>
</body>
</html>
)HTML";

void print_help(const char* argv0) {
    std::cout
        << "MiniLlama Modular Self-Extracting Installer (" << kPlatformLabel << ")\n"
        << "Usage: " << (argv0 ? argv0 : "MiniLlama-Setup") << " [options]\n\n"
        << "Options:\n"
        << "  --dir=<path>      Custom installation directory (default: " << default_install_dir() << ")\n"
        << "  --silent, -y      Non-interactive install with default modules\n"
        << "  --cli             Interactive terminal wizard instead of GUI\n"
        << "  --no-llm          Skip installing llama.cpp engine\n"
        << "  --no-comfy        Skip installing Embedded Python + ComfyUI\n"
        << "  --no-path         Do not add 'minillama' to shell PATH\n"
        << "  --no-launcher     Do not create desktop app launcher\n"
        << "  --uninstall       Remove MiniLlama installation\n"
        << "  --help, -h        Show this help\n";
}

bool ask_yn(const std::string& prompt, bool def_yes) {
    std::cout << prompt << (def_yes ? " [Y/n]: " : " [y/N]: ") << std::flush;
    std::string ans;
    if (!std::getline(std::cin, ans)) return def_yes;
    if (ans.empty()) return def_yes;
    const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(ans[0])));
    return c == 'y';
}

} // namespace

int main(int argc, char** argv) {
    InstallOptions opts;
    opts.install_dir = default_install_dir();

    for (int i = 1; i < argc; ++i) {
        std::string arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            print_help(argv[0]);
            return 0;
        } else if (arg == "--silent" || arg == "-y" || arg == "/S") {
            opts.silent = true;
        } else if (arg == "--cli") {
            opts.cli_mode = true;
        } else if (arg == "--no-llm") {
            opts.install_llm = false;
        } else if (arg == "--no-comfy") {
            opts.install_python_comfy = false;
        } else if (arg == "--no-path") {
            opts.add_to_path = false;
        } else if (arg == "--no-launcher") {
            opts.create_launcher = false;
        } else if (arg == "--uninstall") {
            opts.uninstall = true;
        } else if (arg.rfind("--dir=", 0) == 0) {
            opts.install_dir = arg.substr(6);
        } else if (arg == "--dir" && i + 1 < argc) {
            opts.install_dir = argv[++i];
        }
    }

    if (opts.uninstall) {
        const fs::path dir = fs::path(expand_tilde(opts.install_dir));
        const fs::path script = dir / "uninstall-minillama.sh";
        if (fs::exists(script)) {
            return std::system(shell_quote(script.string()).c_str());
        }
        std::error_code ec;
        fs::remove_all(dir, ec);
        std::cout << "Removed " << dir.string() << "\n";
        return 0;
    }

    const fs::path self_exe = get_self_exe_path(argv[0]);
    std::vector<PackEntry> entries;
    std::string pack_err;
    if (!read_mllmpack_manifest(self_exe, entries, pack_err)) {
        std::cerr << "Installer error: " << pack_err << "\n";
        return 1;
    }

    InstallerState st;

    if (opts.silent) {
        std::cout << "MiniLlama Installer (" << kPlatformLabel << ") -> " << expand_tilde(opts.install_dir) << "\n";
        perform_installation(self_exe, entries, opts, st, true);
        std::lock_guard<std::mutex> lk(st.mu);
        if (st.phase == "error") {
            std::cerr << "Error: " << st.error << "\n";
            return 1;
        }
        return 0;
    }

    // Check if GUI is available; otherwise fall back cleanly to interactive CLI wizard
    bool can_gui = !opts.cli_mode;
    if constexpr (!kIsMac) {
        const char* disp = std::getenv("DISPLAY");
        const char* wayland = std::getenv("WAYLAND_DISPLAY");
        if ((!disp || disp[0] == '\0') && (!wayland || wayland[0] == '\0')) {
            can_gui = false;
        }
    }

    if (!can_gui) {
        std::cout << "\n=== MiniLlama Modular Installer (" << kPlatformLabel << ") ===\n\n";
        std::cout << "Install directory [" << opts.install_dir << "]: " << std::flush;
        std::string custom_dir;
        if (std::getline(std::cin, custom_dir) && !custom_dir.empty()) {
            opts.install_dir = custom_dir;
        }
        opts.install_llm = ask_yn("Install Local LLM Engine (llama.cpp, ~180 MB)?", true);
        opts.install_python_comfy = ask_yn("Install Embedded Python + ComfyUI Media Studio (~4.5 GB)?", true);
        opts.add_to_path = ask_yn("Add 'minillama' command to PATH?", true);
        opts.create_launcher = ask_yn(kIsMac ? "Create ~/Applications/MiniLlama.app?" : "Create desktop launcher?", true);
        std::cout << "\n";
        perform_installation(self_exe, entries, opts, st, true);
        std::lock_guard<std::mutex> lk(st.mu);
        return st.phase == "done" ? 0 : 1;
    }

    // Load embedded Variant 3 logo PNG straight from MLLMPACK for the GUI header
    std::string logo_bytes;
    for (const auto& e : entries) {
        if (e.rel_path == "assets/minillama.png" || e.rel_path == "assets/icon-192.png") {
            if (read_pack_entry_bytes(self_exe, e, logo_bytes)) break;
        }
    }

    const std::string token = random_token_hex();
    httplib::Server svr;
    std::thread worker_thread;

    auto authorized = [&token](const httplib::Request& req) -> bool {
        if (req.get_header_value("X-Installer-Token") == token) return true;
        if (req.has_param("t") && req.get_param_value("t") == token) return true;
        return false;
    };

    svr.Get("/", [&token](const httplib::Request& req, httplib::Response& res) {
        if (!req.has_param("t") || req.get_param_value("t") != token) {
            res.status = 403;
            res.set_content("Forbidden", "text/plain");
            return;
        }
        res.set_content(kInstallerHtml, "text/html; charset=utf-8");
    });

    svr.Get("/logo.png", [&logo_bytes](const httplib::Request&, httplib::Response& res) {
        if (!logo_bytes.empty()) {
            res.set_content(logo_bytes, "image/png");
        } else {
            res.status = 404;
        }
    });

    svr.Get("/api/info", [&](const httplib::Request& req, httplib::Response& res) {
        if (!authorized(req)) { res.status = 403; return; }
        res.set_content(json{
            {"version", kAppVersion},
            {"platform", kPlatformLabel},
            {"is_mac", kIsMac},
            {"default_dir", opts.install_dir},
        }.dump(), "application/json");
    });

    svr.Post("/api/browse", [&](const httplib::Request& req, httplib::Response& res) {
        if (!authorized(req)) { res.status = 403; return; }
        std::string cur = opts.install_dir;
        try {
            auto j = json::parse(req.body);
            if (j.contains("current") && j["current"].is_string()) cur = j["current"].get<std::string>();
        } catch (...) {}
        std::string picked = open_native_folder_dialog(cur);
        res.set_content(json{{"path", picked}}.dump(), "application/json");
    });

    svr.Post("/api/install", [&](const httplib::Request& req, httplib::Response& res) {
        if (!authorized(req)) { res.status = 403; return; }
        {
            std::lock_guard<std::mutex> lk(st.mu);
            if (st.phase == "running") {
                res.status = 409;
                res.set_content(json{{"error", "Already installing"}}.dump(), "application/json");
                return;
            }
        }
        InstallOptions req_opts = opts;
        try {
            auto j = json::parse(req.body);
            if (j.contains("install_dir") && j["install_dir"].is_string() && !j["install_dir"].get<std::string>().empty())
                req_opts.install_dir = j["install_dir"].get<std::string>();
            req_opts.install_llm = j.value("install_llm", true);
            req_opts.install_python_comfy = j.value("install_python_comfy", true);
            req_opts.add_to_path = j.value("add_to_path", true);
            req_opts.create_launcher = j.value("create_launcher", true);
        } catch (...) {}

        if (worker_thread.joinable()) worker_thread.join();
        worker_thread = std::thread([self_exe, entries, req_opts, &st]() {
            perform_installation(self_exe, entries, req_opts, st, false);
        });
        res.set_content(json{{"ok", true}}.dump(), "application/json");
    });

    svr.Get("/api/status", [&](const httplib::Request& req, httplib::Response& res) {
        if (!authorized(req)) { res.status = 403; return; }
        std::lock_guard<std::mutex> lk(st.mu);
        res.set_content(json{
            {"phase", st.phase},
            {"progress", st.progress},
            {"step", st.step},
            {"error", st.error},
            {"installed_dir", st.installed_dir},
            {"logs", st.logs},
        }.dump(), "application/json");
    });

    svr.Post("/api/launch", [&](const httplib::Request& req, httplib::Response& res) {
        if (!authorized(req)) { res.status = 403; return; }
        std::string bin;
        {
            std::lock_guard<std::mutex> lk(st.mu);
            bin = st.binary_path;
        }
        if (!bin.empty()) {
            spawn_detached({bin, "start"});
            std::thread([]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(900));
                if constexpr (kIsMac) spawn_detached({"open", "http://127.0.0.1:11434/"});
                else spawn_detached({"xdg-open", "http://127.0.0.1:11434/"});
            }).detach();
        }
        res.set_content(json{{"ok", true}}.dump(), "application/json");
        std::thread([&svr]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
            svr.stop();
        }).detach();
    });

    svr.Post("/api/quit", [&](const httplib::Request& req, httplib::Response& res) {
        if (!authorized(req)) { res.status = 403; return; }
        res.set_content(json{{"ok", true}}.dump(), "application/json");
        std::thread([&svr]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            svr.stop();
        }).detach();
    });

    const int port = svr.bind_to_any_port("127.0.0.1");
    if (port <= 0) {
        std::cerr << "Failed to start installer UI listener on 127.0.0.1\n";
        return 1;
    }

    const std::string ui_url = "http://127.0.0.1:" + std::to_string(port) + "/?t=" + token;
    std::cout << "MiniLlama Installer GUI running at " << ui_url << "\n";
    launch_gui_window(ui_url);

    svr.listen_after_bind();
    if (worker_thread.joinable()) worker_thread.join();
    return 0;
}

#endif // !_WIN32
