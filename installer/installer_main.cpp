#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr wchar_t kAppName[] = L"MiniLlama";
constexpr wchar_t kAppVersion[] = L"1.2.0-cpp";
constexpr wchar_t kPublisher[] = L"MiniLlama";
constexpr wchar_t kUninstallRegKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\MiniLlama";
constexpr wchar_t kEnvRegKey[] = L"Environment";
constexpr wchar_t kUninstallerExeName[] = L"Uninstall-MiniLlama.exe";

constexpr char kPackMagic[8] = {'M', 'L', 'L', 'M', 'P', 'A', 'C', 'K'};
constexpr uint32_t kPackVersion = 1;
constexpr uint64_t kTrailerSize = 24;
constexpr DWORD kIoBufferSize = 64 * 1024;

// Locally defined COM GUIDs so linking does NOT require -luuid
constexpr GUID kCLSID_ShellLink = {
    0x00021401, 0x0000, 0x0000,
    {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}
};
constexpr GUID kIID_IShellLinkW = {
    0x000214F9, 0x0000, 0x0000,
    {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}
};
constexpr GUID kIID_IPersistFile = {
    0x0000010B, 0x0000, 0x0000,
    {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}
};
constexpr GUID kCLSID_FileOpenDialog = {
    0xDC1C5A9C, 0xE88A, 0x4DDE,
    {0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7}
};
constexpr GUID kIID_IFileOpenDialog = {
    0xD57C7288, 0xD4AD, 0x4768,
    {0xBE, 0x02, 0x9D, 0x96, 0x95, 0x32, 0xD9, 0x60}
};

// ---------------------------------------------------------------------------
// RAII Win32 Handle Wrapper
// ---------------------------------------------------------------------------
class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) : h_(h) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : h_(other.h_) {
        other.h_ = INVALID_HANDLE_VALUE;
    }
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            h_ = other.h_;
            other.h_ = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    bool valid() const { return h_ != INVALID_HANDLE_VALUE && h_ != nullptr; }
    HANDLE get() const { return h_; }

    void reset(HANDLE nh = INVALID_HANDLE_VALUE) {
        if (valid()) {
            CloseHandle(h_);
        }
        h_ = nh;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

// ---------------------------------------------------------------------------
// Console Logger (works in both GUI -mwindows and console subsystem builds)
// ---------------------------------------------------------------------------
class ConsoleLogger {
public:
    void init_if_needed() {
        if (initialized_) return;
        initialized_ = true;

        HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
        if (h_out == nullptr || h_out == INVALID_HANDLE_VALUE) {
            if (AttachConsole(ATTACH_PARENT_PROCESS)) {
                attached_ = true;
                h_out = GetStdHandle(STD_OUTPUT_HANDLE);
            }
        }
        if (h_out != nullptr && h_out != INVALID_HANDLE_VALUE) {
            out_ = h_out;
            DWORD mode = 0;
            is_console_ = (GetConsoleMode(out_, &mode) != 0);
        }

        HANDLE h_err = GetStdHandle(STD_ERROR_HANDLE);
        if (h_err != nullptr && h_err != INVALID_HANDLE_VALUE) {
            err_ = h_err;
            DWORD mode = 0;
            err_is_console_ = (GetConsoleMode(err_, &mode) != 0);
        } else {
            err_ = out_;
            err_is_console_ = is_console_;
        }
    }

    ~ConsoleLogger() {
        if (attached_) {
            FreeConsole();
        }
    }

    void info(std::wstring_view msg) {
        write_line(out_, is_console_, msg);
    }

    void error(std::wstring_view msg) {
        write_line(err_, err_is_console_, msg);
    }

private:
    static void write_line(HANDLE h, bool is_console, std::wstring_view msg) {
        if (h == nullptr || h == INVALID_HANDLE_VALUE) return;
        std::wstring line(msg);
        line.append(L"\r\n");

        if (is_console) {
            DWORD written = 0;
            WriteConsoleW(h, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        } else {
            int utf8_len = WideCharToMultiByte(
                CP_UTF8, 0, line.data(), static_cast<int>(line.size()),
                nullptr, 0, nullptr, nullptr);
            if (utf8_len > 0) {
                std::string utf8(static_cast<std::size_t>(utf8_len), '\0');
                WideCharToMultiByte(
                    CP_UTF8, 0, line.data(), static_cast<int>(line.size()),
                    utf8.data(), utf8_len, nullptr, nullptr);
                DWORD written = 0;
                WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
            }
        }
    }

    bool initialized_ = false;
    bool attached_ = false;
    HANDLE out_ = INVALID_HANDLE_VALUE;
    HANDLE err_ = INVALID_HANDLE_VALUE;
    bool is_console_ = false;
    bool err_is_console_ = false;
};

// ---------------------------------------------------------------------------
// String & Path Helpers
// ---------------------------------------------------------------------------
std::wstring to_lower(std::wstring_view s) {
    std::wstring out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return out;
}

std::wstring trim_ws(std::wstring_view s) {
    std::size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) {
        ++start;
    }
    std::size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) {
        --end;
    }
    return std::wstring(s.substr(start, end - start));
}

std::wstring strip_quotes(std::wstring_view s) {
    std::wstring out = trim_ws(s);
    if (out.size() >= 2 && out.front() == L'"' && out.back() == L'"') {
        out = out.substr(1, out.size() - 2);
    }
    return out;
}

std::wstring normalize_dir_path(std::wstring path) {
    path = strip_quotes(path);
    std::replace(path.begin(), path.end(), L'/', L'\\');

    if (!path.empty()) {
        DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
        if (needed > 0) {
            std::wstring full(needed, L'\0');
            DWORD written = GetFullPathNameW(path.c_str(), needed, full.data(), nullptr);
            if (written > 0 && written < needed) {
                full.resize(written);
                path = std::move(full);
            }
        }
    }

    // Strip trailing backslashes except drive root (e.g., "C:\")
    while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
    }
    if (path.size() == 2 && path[1] == L':') {
        path.push_back(L'\\');
    }
    return path;
}

std::wstring normalize_path_for_compare(std::wstring_view p) {
    std::wstring s = trim_ws(p);
    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') {
        s = s.substr(1, s.size() - 2);
    }
    std::replace(s.begin(), s.end(), L'/', L'\\');
    while (s.size() > 3 && s.back() == L'\\') {
        s.pop_back();
    }
    return to_lower(s);
}

std::wstring join_path(std::wstring_view base, std::wstring_view rel) {
    if (base.empty()) return std::wstring(rel);
    std::wstring out(base);
    if (out.back() != L'\\' && out.back() != L'/') {
        out.push_back(L'\\');
    }
    out.append(rel);
    return out;
}

std::wstring get_parent_dir(std::wstring_view path) {
    std::size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring_view::npos) return {};
    if (pos == 2 && path[1] == L':') {
        return std::wstring(path.substr(0, 3));
    }
    return std::wstring(path.substr(0, pos));
}

std::wstring get_env_var(const wchar_t* name) {
    DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return {};
    std::wstring val(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(name, val.data(), needed);
    if (written == 0 || written >= needed) return {};
    val.resize(written);
    return val;
}

std::wstring get_shell_folder(int csidl) {
    wchar_t buf[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, buf))) {
        return std::wstring(buf);
    }
    return {};
}

std::wstring get_self_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size() - 1) {
            buf.resize(len);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

std::wstring get_default_install_dir() {
    std::wstring local_app_data = get_env_var(L"LOCALAPPDATA");
    if (local_app_data.empty()) {
        local_app_data = get_shell_folder(CSIDL_LOCAL_APPDATA);
    }
    if (local_app_data.empty()) {
        return L"C:\\MiniLlama";
    }
    return normalize_dir_path(join_path(local_app_data, L"Programs\\MiniLlama"));
}

std::wstring get_start_menu_shortcut_path() {
    std::wstring app_data = get_env_var(L"APPDATA");
    if (app_data.empty()) {
        app_data = get_shell_folder(CSIDL_APPDATA);
    }
    if (app_data.empty()) return {};
    return join_path(app_data, L"Microsoft\\Windows\\Start Menu\\Programs\\MiniLlama.lnk");
}

std::wstring get_desktop_shortcut_path() {
    std::wstring desktop = get_shell_folder(CSIDL_DESKTOPDIRECTORY);
    if (desktop.empty()) {
        std::wstring profile = get_env_var(L"USERPROFILE");
        if (!profile.empty()) {
            desktop = join_path(profile, L"Desktop");
        }
    }
    if (desktop.empty()) return {};
    return join_path(desktop, L"MiniLlama.lnk");
}

std::wstring format_win32_error(DWORD code) {
    wchar_t* msg = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD len = FormatMessageW(flags, nullptr, code, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    std::wstring result;
    if (len > 0 && msg != nullptr) {
        result = trim_ws(std::wstring_view(msg, len));
        LocalFree(msg);
    } else {
        result = L"Win32 error " + std::to_wstring(code);
    }
    return result;
}

bool create_directories_recursive(const std::wstring& dir, std::wstring& err) {
    if (dir.empty()) return true;

    DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            return true;
        }
        err = L"Path exists and is not a directory: " + dir;
        return false;
    }

    std::wstring parent = get_parent_dir(dir);
    if (!parent.empty() && parent != dir) {
        if (!create_directories_recursive(parent, err)) {
            return false;
        }
    }

    if (!CreateDirectoryW(dir.c_str(), nullptr)) {
        DWORD code = GetLastError();
        if (code != ERROR_ALREADY_EXISTS) {
            err = L"Failed to create directory \"" + dir + L"\": " + format_win32_error(code);
            return false;
        }
    }
    return true;
}

bool utf8_to_wide_strict(std::string_view utf8, std::wstring& out) {
    if (utf8.empty()) {
        out.clear();
        return true;
    }
    int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()),
        nullptr, 0);
    if (needed <= 0) return false;
    out.resize(static_cast<std::size_t>(needed));
    int written = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS,
        utf8.data(), static_cast<int>(utf8.size()),
        out.data(), needed);
    return written == needed;
}

[[maybe_unused]] std::wstring format_size_human(uint64_t bytes) {
    wchar_t buf[64] = {};
    if (bytes >= 1024ull * 1024ull) {
        double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%.2f MB", mb);
    } else if (bytes >= 1024ull) {
        double kb = static_cast<double>(bytes) / 1024.0;
        swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%.1f KB", kb);
    } else {
        swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%llu B", static_cast<unsigned long long>(bytes));
    }
    return std::wstring(buf);
}

// ---------------------------------------------------------------------------
// MLLMPACK Binary Archive Reader
// ---------------------------------------------------------------------------
struct PackedFileEntry {
    std::wstring rel_path; // normalized with '\'
    uint64_t data_offset = 0;
    uint64_t file_size = 0;
};

struct PackedArchive {
    uint64_t manifest_offset = 0;
    uint32_t file_count = 0;
    uint64_t total_unpacked_bytes = 0;
    std::vector<PackedFileEntry> entries;
};

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64_le(const uint8_t* p) {
    return static_cast<uint64_t>(p[0]) |
           (static_cast<uint64_t>(p[1]) << 8) |
           (static_cast<uint64_t>(p[2]) << 16) |
           (static_cast<uint64_t>(p[3]) << 24) |
           (static_cast<uint64_t>(p[4]) << 32) |
           (static_cast<uint64_t>(p[5]) << 40) |
           (static_cast<uint64_t>(p[6]) << 48) |
           (static_cast<uint64_t>(p[7]) << 56);
}

bool seek_file(HANDLE h, uint64_t offset) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(offset);
    return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != 0;
}

bool read_exact(HANDLE h, void* dst, DWORD count) {
    auto* ptr = static_cast<uint8_t*>(dst);
    DWORD remaining = count;
    while (remaining > 0) {
        DWORD got = 0;
        if (!ReadFile(h, ptr, remaining, &got, nullptr) || got == 0) {
            return false;
        }
        ptr += got;
        remaining -= got;
    }
    return true;
}

bool write_exact(HANDLE h, const void* src, DWORD count) {
    const auto* ptr = static_cast<const uint8_t*>(src);
    DWORD remaining = count;
    while (remaining > 0) {
        DWORD put = 0;
        if (!WriteFile(h, ptr, remaining, &put, nullptr) || put == 0) {
            return false;
        }
        ptr += put;
        remaining -= put;
    }
    return true;
}

bool validate_and_convert_rel_path(std::string_view raw_utf8, std::wstring& out_rel) {
    if (raw_utf8.empty() || raw_utf8.size() > 0xFFFFu) return false;
    if (raw_utf8.find('\0') != std::string_view::npos ||
        raw_utf8.find(':') != std::string_view::npos) {
        return false;
    }

    std::wstring wpath;
    if (!utf8_to_wide_strict(raw_utf8, wpath)) return false;
    std::replace(wpath.begin(), wpath.end(), L'/', L'\\');

    if (wpath.empty() || wpath.front() == L'\\' || wpath.back() == L'\\') {
        return false;
    }

    std::size_t pos = 0;
    while (pos < wpath.size()) {
        std::size_t sep = wpath.find(L'\\', pos);
        std::wstring_view seg = (sep == std::wstring::npos)
            ? std::wstring_view(wpath).substr(pos)
            : std::wstring_view(wpath).substr(pos, sep - pos);
        if (seg.empty() || seg == L"." || seg == L"..") {
            return false;
        }
        if (sep == std::wstring::npos) break;
        pos = sep + 1;
    }

    out_rel = std::move(wpath);
    return true;
}

bool read_embedded_archive(HANDLE self_file, PackedArchive& archive, std::wstring& err) {
    LARGE_INTEGER size_li{};
    if (!GetFileSizeEx(self_file, &size_li) || size_li.QuadPart < static_cast<LONGLONG>(kTrailerSize)) {
        err = L"Installer binary is too small or unreadable.";
        return false;
    }

    const uint64_t file_size = static_cast<uint64_t>(size_li.QuadPart);
    const uint64_t trailer_offset = file_size - kTrailerSize;

    if (!seek_file(self_file, trailer_offset)) {
        err = L"Failed to seek to MLLMPACK trailer.";
        return false;
    }

    uint8_t trailer[kTrailerSize] = {};
    if (!read_exact(self_file, trailer, static_cast<DWORD>(kTrailerSize))) {
        err = L"Failed to read MLLMPACK trailer.";
        return false;
    }

    if (std::memcmp(trailer + 16, kPackMagic, sizeof(kPackMagic)) != 0) {
        err = L"Embedded MLLMPACK payload not found. This binary appears to be an unpacked installer stub.";
        return false;
    }

    const uint64_t manifest_offset = read_u64_le(trailer + 0);
    const uint32_t file_count = read_u32_le(trailer + 8);
    const uint32_t version = read_u32_le(trailer + 12);

    if (version != kPackVersion) {
        err = L"Unsupported MLLMPACK archive version: " + std::to_wstring(version);
        return false;
    }
    if (file_count == 0 || file_count > 100000u) {
        err = L"Invalid MLLMPACK file count: " + std::to_wstring(file_count);
        return false;
    }
    if (manifest_offset >= trailer_offset) {
        err = L"Corrupted MLLMPACK manifest offset.";
        return false;
    }

    archive = PackedArchive{};
    archive.manifest_offset = manifest_offset;
    archive.file_count = file_count;
    archive.entries.reserve(file_count);

    uint64_t cursor = manifest_offset;
    for (uint32_t i = 0; i < file_count; ++i) {
        if (cursor + 4 > trailer_offset) {
            err = L"Corrupted MLLMPACK archive (truncated entry path length).";
            return false;
        }
        if (!seek_file(self_file, cursor)) {
            err = L"Failed to seek within MLLMPACK payload.";
            return false;
        }

        uint8_t len_buf[4] = {};
        if (!read_exact(self_file, len_buf, 4)) {
            err = L"Failed reading entry path length.";
            return false;
        }
        const uint32_t path_len = read_u32_le(len_buf);
        cursor += 4;

        if (path_len == 0 || path_len > 0xFFFFu || cursor + path_len + 8 > trailer_offset) {
            err = L"Corrupted MLLMPACK archive (invalid entry header).";
            return false;
        }

        std::string raw_path(path_len, '\0');
        if (!read_exact(self_file, raw_path.data(), path_len)) {
            err = L"Failed reading entry path.";
            return false;
        }
        cursor += path_len;

        uint8_t size_buf[8] = {};
        if (!read_exact(self_file, size_buf, 8)) {
            err = L"Failed reading entry size.";
            return false;
        }
        const uint64_t entry_size = read_u64_le(size_buf);
        cursor += 8;

        if (entry_size > trailer_offset - cursor) {
            err = L"Corrupted MLLMPACK archive (entry data exceeds trailer).";
            return false;
        }

        std::wstring rel_path;
        if (!validate_and_convert_rel_path(raw_path, rel_path)) {
            err = L"Corrupted or unsafe relative path inside MLLMPACK archive.";
            return false;
        }

        archive.entries.push_back(PackedFileEntry{
            std::move(rel_path),
            cursor,
            entry_size
        });
        archive.total_unpacked_bytes += entry_size;
        cursor += entry_size;
    }

    if (cursor != trailer_offset) {
        err = L"Corrupted MLLMPACK archive (trailing bytes before trailer).";
        return false;
    }

    return true;
}

bool extract_archive(HANDLE self_file,
                     const PackedArchive& archive,
                     const std::wstring& install_dir,
                     const std::wstring& self_path,
                     ConsoleLogger& log,
                     bool silent,
                     std::wstring& err) {
    if (!create_directories_recursive(install_dir, err)) {
        return false;
    }

    std::vector<uint8_t> buffer(kIoBufferSize);

    for (const auto& entry : archive.entries) {
        std::wstring dst_path = join_path(install_dir, entry.rel_path);
        std::wstring parent = get_parent_dir(dst_path);
        if (!create_directories_recursive(parent, err)) {
            return false;
        }

        UniqueHandle out_file(CreateFileW(
            dst_path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr));
        if (!out_file.valid()) {
            DWORD code = GetLastError();
            err = L"Failed to create \"" + dst_path + L"\": " + format_win32_error(code) +
                  L"\n(If MiniLlama is currently running, please close it and retry.)";
            return false;
        }

        if (!seek_file(self_file, entry.data_offset)) {
            err = L"Failed seeking to payload for \"" + entry.rel_path + L"\".";
            return false;
        }

        uint64_t remaining = entry.file_size;
        while (remaining > 0) {
            DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(remaining, buffer.size()));
            if (!read_exact(self_file, buffer.data(), chunk)) {
                err = L"Failed reading payload for \"" + entry.rel_path + L"\".";
                return false;
            }
            if (!write_exact(out_file.get(), buffer.data(), chunk)) {
                DWORD code = GetLastError();
                err = L"Failed writing \"" + dst_path + L"\": " + format_win32_error(code);
                return false;
            }
            remaining -= chunk;
        }

        if (silent) {
            log.info(L"  Extracted: " + entry.rel_path);
        }
    }

    // Copy self as Uninstall-MiniLlama.exe inside target directory
    std::wstring uninstaller_dst = join_path(install_dir, kUninstallerExeName);
    if (normalize_path_for_compare(self_path) != normalize_path_for_compare(uninstaller_dst)) {
        if (!CopyFileW(self_path.c_str(), uninstaller_dst.c_str(), FALSE)) {
            DWORD code = GetLastError();
            err = L"Failed to copy uninstaller to \"" + uninstaller_dst + L"\": " + format_win32_error(code);
            return false;
        }
        if (silent) {
            log.info(L"  Installed: " + std::wstring(kUninstallerExeName));
        }
    }

    return true;
}

// ---------------------------------------------------------------------------
// Registry: User PATH Management (HKCU\Environment\Path)
// ---------------------------------------------------------------------------
void broadcast_environment_change() {
    DWORD_PTR result = 0;
    SendMessageTimeoutW(
        HWND_BROADCAST,
        WM_SETTINGCHANGE,
        0,
        reinterpret_cast<LPARAM>(L"Environment"),
        SMTO_ABORTIFHUNG,
        5000,
        &result);
}

bool read_reg_string(HKEY root, const wchar_t* subkey, const wchar_t* value_name,
                     std::wstring& out, DWORD* out_type = nullptr) {
    HKEY hkey = nullptr;
    LONG rc = RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE, &hkey);
    if (rc != ERROR_SUCCESS) {
        return false;
    }

    DWORD type = 0;
    DWORD byte_len = 0;
    rc = RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &byte_len);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        RegCloseKey(hkey);
        return false;
    }

    std::wstring buf((byte_len / sizeof(wchar_t)) + 2, L'\0');
    DWORD buf_bytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    rc = RegQueryValueExW(
        hkey, value_name, nullptr, &type,
        reinterpret_cast<LPBYTE>(buf.data()), &buf_bytes);
    RegCloseKey(hkey);
    if (rc != ERROR_SUCCESS) {
        return false;
    }

    std::size_t char_count = buf_bytes / sizeof(wchar_t);
    while (char_count > 0 && buf[char_count - 1] == L'\0') {
        --char_count;
    }
    buf.resize(char_count);
    out = std::move(buf);
    if (out_type) *out_type = type;
    return true;
}

std::vector<std::wstring> split_path_list(std::wstring_view path_value) {
    std::vector<std::wstring> parts;
    std::size_t pos = 0;
    while (pos <= path_value.size()) {
        std::size_t semi = path_value.find(L';', pos);
        std::wstring_view raw = (semi == std::wstring_view::npos)
            ? path_value.substr(pos)
            : path_value.substr(pos, semi - pos);
        std::wstring item = trim_ws(raw);
        if (!item.empty()) {
            parts.push_back(std::move(item));
        }
        if (semi == std::wstring_view::npos) break;
        pos = semi + 1;
    }
    return parts;
}

std::wstring join_path_list(const std::vector<std::wstring>& parts) {
    std::wstring joined;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) joined.push_back(L';');
        joined.append(parts[i]);
    }
    return joined;
}

bool write_user_path_reg(const std::wstring& new_path, std::wstring& err) {
    HKEY hkey = nullptr;
    LONG rc = RegCreateKeyExW(
        HKEY_CURRENT_USER, kEnvRegKey, 0, nullptr, 0,
        KEY_SET_VALUE, nullptr, &hkey, nullptr);
    if (rc != ERROR_SUCCESS) {
        err = L"Failed to open HKCU\\Environment: " + format_win32_error(static_cast<DWORD>(rc));
        return false;
    }

    const DWORD bytes = static_cast<DWORD>((new_path.size() + 1) * sizeof(wchar_t));
    rc = RegSetValueExW(
        hkey, L"Path", 0, REG_EXPAND_SZ,
        reinterpret_cast<const BYTE*>(new_path.c_str()), bytes);
    RegCloseKey(hkey);

    if (rc != ERROR_SUCCESS) {
        err = L"Failed to update HKCU\\Environment\\Path: " + format_win32_error(static_cast<DWORD>(rc));
        return false;
    }
    broadcast_environment_change();
    return true;
}

bool add_to_user_path(const std::wstring& dir, bool& already_present, std::wstring& err) {
    already_present = false;
    std::wstring current_path;
    read_reg_string(HKEY_CURRENT_USER, kEnvRegKey, L"Path", current_path);

    auto entries = split_path_list(current_path);
    const std::wstring target_norm = normalize_path_for_compare(dir);

    for (const auto& entry : entries) {
        if (normalize_path_for_compare(entry) == target_norm) {
            already_present = true;
            return true;
        }
    }

    entries.push_back(dir);
    return write_user_path_reg(join_path_list(entries), err);
}

bool remove_from_user_path(const std::wstring& dir, bool& removed_any, std::wstring& err) {
    removed_any = false;
    std::wstring current_path;
    if (!read_reg_string(HKEY_CURRENT_USER, kEnvRegKey, L"Path", current_path)) {
        return true;
    }

    auto entries = split_path_list(current_path);
    const std::wstring target_norm = normalize_path_for_compare(dir);

    std::vector<std::wstring> kept;
    kept.reserve(entries.size());
    for (auto& entry : entries) {
        if (normalize_path_for_compare(entry) == target_norm) {
            removed_any = true;
        } else {
            kept.push_back(std::move(entry));
        }
    }

    if (!removed_any) {
        return true;
    }
    return write_user_path_reg(join_path_list(kept), err);
}

// ---------------------------------------------------------------------------
// Registry: Windows Installed Apps (Uninstall Key)
// ---------------------------------------------------------------------------
bool set_reg_sz(HKEY hkey, const wchar_t* name, const std::wstring& value) {
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    return RegSetValueExW(
        hkey, name, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(value.c_str()), bytes) == ERROR_SUCCESS;
}

bool set_reg_dword(HKEY hkey, const wchar_t* name, DWORD value) {
    return RegSetValueExW(
        hkey, name, 0, REG_DWORD,
        reinterpret_cast<const BYTE*>(&value), sizeof(value)) == ERROR_SUCCESS;
}

bool register_uninstall_entry(const std::wstring& install_dir,
                              uint64_t total_bytes,
                              std::wstring& err) {
    HKEY hkey = nullptr;
    LONG rc = RegCreateKeyExW(
        HKEY_CURRENT_USER, kUninstallRegKey, 0, nullptr, 0,
        KEY_SET_VALUE, nullptr, &hkey, nullptr);
    if (rc != ERROR_SUCCESS) {
        err = L"Failed to create Uninstall registry key: " + format_win32_error(static_cast<DWORD>(rc));
        return false;
    }

    const std::wstring exe_path = join_path(install_dir, L"minillama.exe");
    const std::wstring uninst_exe = join_path(install_dir, kUninstallerExeName);
    const std::wstring uninst_cmd = L"\"" + uninst_exe + L"\" /UNINSTALL";
    const std::wstring quiet_uninst_cmd = L"\"" + uninst_exe + L"\" /UNINSTALL /S";
    const DWORD est_kb = static_cast<DWORD>(std::max<uint64_t>(1, (total_bytes + 1023ull) / 1024ull));

    bool ok = true;
    ok = ok && set_reg_sz(hkey, L"DisplayName", kAppName);
    ok = ok && set_reg_sz(hkey, L"DisplayVersion", kAppVersion);
    ok = ok && set_reg_sz(hkey, L"Publisher", kPublisher);
    ok = ok && set_reg_sz(hkey, L"InstallLocation", install_dir);
    ok = ok && set_reg_sz(hkey, L"DisplayIcon", exe_path + L",0");
    ok = ok && set_reg_sz(hkey, L"UninstallString", uninst_cmd);
    ok = ok && set_reg_sz(hkey, L"QuietUninstallString", quiet_uninst_cmd);
    ok = ok && set_reg_dword(hkey, L"NoModify", 1);
    ok = ok && set_reg_dword(hkey, L"NoRepair", 1);
    ok = ok && set_reg_dword(hkey, L"EstimatedSize", est_kb);

    RegCloseKey(hkey);
    if (!ok) {
        err = L"Failed writing one or more Uninstall registry values.";
        return false;
    }
    return true;
}

bool unregister_uninstall_entry(std::wstring& err) {
    LONG rc = RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallRegKey);
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
        err = L"Failed deleting Uninstall registry key: " + format_win32_error(static_cast<DWORD>(rc));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// COM Shell Shortcuts (Start Menu & Desktop, zero -luuid dependency)
// ---------------------------------------------------------------------------
bool create_shortcut(const std::wstring& lnk_path,
                     const std::wstring& target_exe,
                     const std::wstring& arguments,
                     const std::wstring& working_dir,
                     const std::wstring& description,
                     std::wstring& err) {
    if (lnk_path.empty()) {
        err = L"Shortcut path could not be resolved.";
        return false;
    }

    std::wstring parent = get_parent_dir(lnk_path);
    if (!create_directories_recursive(parent, err)) {
        return false;
    }

    IShellLinkW* psl = nullptr;
    HRESULT hr = CoCreateInstance(
        kCLSID_ShellLink,
        nullptr,
        CLSCTX_INPROC_SERVER,
        kIID_IShellLinkW,
        reinterpret_cast<void**>(&psl));
    if (FAILED(hr) || psl == nullptr) {
        err = L"Failed to create IShellLinkW COM instance.";
        return false;
    }

    psl->SetPath(target_exe.c_str());
    psl->SetArguments(arguments.c_str());
    psl->SetWorkingDirectory(working_dir.c_str());
    psl->SetDescription(description.c_str());
    psl->SetIconLocation(target_exe.c_str(), 0);

    IPersistFile* ppf = nullptr;
    hr = psl->QueryInterface(kIID_IPersistFile, reinterpret_cast<void**>(&ppf));
    if (FAILED(hr) || ppf == nullptr) {
        psl->Release();
        err = L"Failed to query IPersistFile for shortcut.";
        return false;
    }

    hr = ppf->Save(lnk_path.c_str(), TRUE);
    ppf->Release();
    psl->Release();

    if (FAILED(hr)) {
        err = L"Failed to save shortcut \"" + lnk_path + L"\".";
        return false;
    }
    return true;
}

bool set_windows_autostart(const std::wstring& install_dir, bool enable) {
    // Clean up any legacy Startup folder shortcut to avoid duplicate launches
    wchar_t appdata[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, appdata))) {
        std::wstring legacy = join_path(appdata, L"Microsoft\\Windows\\Start Menu\\Programs\\Startup\\MiniLlama.lnk");
        DeleteFileW(legacy.c_str());
    }
    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER,
                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                        0, nullptr, 0, KEY_SET_VALUE, nullptr, &hkey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    bool ok = false;
    if (enable) {
        const std::wstring app_exe = join_path(install_dir, L"minillama-app.exe");
        const bool has_app = (GetFileAttributesW(app_exe.c_str()) != INVALID_FILE_ATTRIBUTES);
        const std::wstring cmd = has_app
            ? (L"\"" + app_exe + L"\" --daemon")
            : (L"\"" + join_path(install_dir, L"minillama.exe") + L"\" daemon --tray");
        const DWORD bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
        ok = (RegSetValueExW(hkey, L"MiniLlama", 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(cmd.c_str()), bytes) == ERROR_SUCCESS);
    } else {
        LONG rc = RegDeleteValueW(hkey, L"MiniLlama");
        ok = (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
    }
    RegCloseKey(hkey);
    return ok;
}

void stop_running_minillama(const std::wstring& install_dir) {
    const std::wstring app_exe = join_path(install_dir, L"minillama-app.exe");
    if (GetFileAttributesW(app_exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring cmd = L"\"" + app_exe + L"\" --quit";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(app_exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, install_dir.c_str(), &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 2500);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            Sleep(250);
        }
    }
}

void launch_minillama_desktop(const std::wstring& install_dir, bool daemon_only) {
    const std::wstring app_exe = join_path(install_dir, L"minillama-app.exe");
    const bool has_app = (GetFileAttributesW(app_exe.c_str()) != INVALID_FILE_ATTRIBUTES);
    const std::wstring exe = has_app ? app_exe : join_path(install_dir, L"minillama.exe");
    std::wstring cmd = L"\"" + exe + L"\"";
    if (has_app) {
        if (daemon_only) cmd += L" --daemon";
    } else {
        cmd += daemon_only ? L" daemon --tray" : L" app";
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = daemon_only ? SW_HIDE : SW_SHOWNORMAL;
    PROCESS_INFORMATION pi{};
    const DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | (has_app ? 0 : (daemon_only ? CREATE_NO_WINDOW : 0));
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                       flags, nullptr, install_dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

bool create_all_shortcuts(const std::wstring& install_dir, std::wstring& err) {
    HRESULT co_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const bool did_init = SUCCEEDED(co_hr);

    const std::wstring app_exe = join_path(install_dir, L"minillama-app.exe");
    const bool has_app = (GetFileAttributesW(app_exe.c_str()) != INVALID_FILE_ATTRIBUTES);
    const std::wstring target_exe = has_app ? app_exe : join_path(install_dir, L"minillama.exe");
    const std::wstring args = has_app ? L"" : L"app";
    const std::wstring desc = L"MiniLlama — Local AI Desktop App";

    bool ok = true;
    const std::wstring start_menu_lnk = get_start_menu_shortcut_path();
    if (!start_menu_lnk.empty()) {
        ok = create_shortcut(start_menu_lnk, target_exe, args, install_dir, desc, err);
    }

    if (ok) {
        const std::wstring desktop_lnk = get_desktop_shortcut_path();
        if (!desktop_lnk.empty()) {
            ok = create_shortcut(desktop_lnk, target_exe, args, install_dir, desc, err);
        }
    }

    if (did_init) {
        CoUninitialize();
    }
    return ok;
}

void remove_all_shortcuts() {
    const std::wstring start_menu_lnk = get_start_menu_shortcut_path();
    if (!start_menu_lnk.empty()) {
        DeleteFileW(start_menu_lnk.c_str());
    }
    const std::wstring desktop_lnk = get_desktop_shortcut_path();
    if (!desktop_lnk.empty()) {
        DeleteFileW(desktop_lnk.c_str());
    }
}

// ---------------------------------------------------------------------------
// Uninstall Cleanup Helpers
// ---------------------------------------------------------------------------
void schedule_self_delete(const std::wstring& self_exe, const std::wstring& install_dir) {
    wchar_t comspec[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"COMSPEC", comspec, MAX_PATH) == 0) {
        lstrcpynW(comspec, L"C:\\Windows\\System32\\cmd.exe", MAX_PATH);
    }

    std::wstring cmd =
        L"\"" + std::wstring(comspec) +
        L"\" /C ping 127.0.0.1 -n 2 > nul & del /f /q \"" + self_exe +
        L"\" & rmdir \"" + install_dir + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    if (CreateProcessW(
            nullptr,
            cmd.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW | DETACHED_PROCESS,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

void remove_installed_files(const std::wstring& install_dir,
                            const std::wstring& self_path,
                            bool& needs_deferred_self_delete) {
    needs_deferred_self_delete = false;
    std::set<std::wstring> rel_files = {
        L"minillama.exe",
        L"assets\\dashboard.html",
        L"assets\\minillama.png",
        L"assets\\icon-192.png",
        L"assets\\manifest.json",
        L"assets\\sw.js",
    };

    // If this binary contains an MLLMPACK manifest, include all packed entries too
    UniqueHandle self_handle(CreateFileW(
        self_path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (self_handle.valid()) {
        PackedArchive archive;
        std::wstring ignored;
        if (read_embedded_archive(self_handle.get(), archive, ignored)) {
            for (const auto& e : archive.entries) {
                rel_files.insert(e.rel_path);
            }
        }
    }

    std::vector<std::wstring> subdirs_to_prune;
    for (const auto& rel : rel_files) {
        std::wstring full = join_path(install_dir, rel);
        DeleteFileW(full.c_str());

        std::wstring parent = get_parent_dir(full);
        while (!parent.empty() &&
               normalize_path_for_compare(parent) != normalize_path_for_compare(install_dir) &&
               parent.size() > install_dir.size()) {
            subdirs_to_prune.push_back(parent);
            parent = get_parent_dir(parent);
        }
    }

    // Remove deepest subdirectories first (only succeeds if empty)
    std::sort(subdirs_to_prune.begin(), subdirs_to_prune.end(),
              [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
    for (const auto& sub : subdirs_to_prune) {
        RemoveDirectoryW(sub.c_str());
    }
    RemoveDirectoryW(join_path(install_dir, L"assets").c_str());

    const std::wstring uninst_path = join_path(install_dir, kUninstallerExeName);
    if (normalize_path_for_compare(self_path) == normalize_path_for_compare(uninst_path)) {
        needs_deferred_self_delete = true;
    } else {
        DeleteFileW(uninst_path.c_str());
        RemoveDirectoryW(install_dir.c_str());
    }
}

// ---------------------------------------------------------------------------
// CLI Parsing
// ---------------------------------------------------------------------------
struct InstallerOptions {
    bool silent = false;
    bool add_to_path = true;
    bool create_shortcuts = true;
    bool autostart = true;
    bool install_engine = true;
    bool install_comfy = true;
    bool uninstall = false;
    bool show_help = false;
    bool custom_dir = false;
    std::wstring install_dir;
};

bool parse_cli_args(InstallerOptions& opts, std::wstring& err) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        err = L"Failed to parse command-line arguments.";
        return false;
    }

    for (int i = 1; i < argc; ++i) {
        std::wstring_view arg(argv[i]);
        std::wstring lower = to_lower(arg);

        if (lower == L"/s" || lower == L"--silent") {
            opts.silent = true;
        } else if (lower == L"/no-path" || lower == L"--no-path") {
            opts.add_to_path = false;
        } else if (lower == L"/no-shortcut" || lower == L"--no-shortcut") {
            opts.create_shortcuts = false;
        } else if (lower == L"/no-autostart" || lower == L"--no-autostart") {
            opts.autostart = false;
        } else if (lower == L"/no-engine" || lower == L"--no-engine") {
            opts.install_engine = false;
        } else if (lower == L"/no-comfy" || lower == L"--no-comfy" || lower == L"/no-comfyui" || lower == L"--no-comfyui") {
            opts.install_comfy = false;
        } else if (lower == L"/uninstall" || lower == L"--uninstall") {
            opts.uninstall = true;
        } else if (lower == L"/?" || lower == L"/h" || lower == L"/help" || lower == L"--help") {
            opts.show_help = true;
        } else if (lower.rfind(L"/dir=", 0) == 0) {
            std::wstring raw = std::wstring(arg.substr(5));
            opts.install_dir = normalize_dir_path(raw);
            opts.custom_dir = true;
        } else if (lower.rfind(L"--dir=", 0) == 0) {
            std::wstring raw = std::wstring(arg.substr(6));
            opts.install_dir = normalize_dir_path(raw);
            opts.custom_dir = true;
        } else if ((lower == L"/dir" || lower == L"--dir") && i + 1 < argc) {
            opts.install_dir = normalize_dir_path(argv[++i]);
            opts.custom_dir = true;
        } else {
            err = L"Unknown command-line argument: " + std::wstring(arg);
            LocalFree(argv);
            return false;
        }
    }

    LocalFree(argv);

    if (opts.custom_dir && opts.install_dir.empty()) {
        err = L"Install directory specified by /DIR= must not be empty.";
        return false;
    }
    return true;
}

std::wstring build_usage_text() {
    return
        L"MiniLlama Setup (v1.2.0-cpp)\n\n"
        L"Usage:\n"
        L"  MiniLlama-Setup.exe [options]\n\n"
        L"Options:\n"
        L"  /S, --silent          Non-interactive silent install/uninstall\n"
        L"  /DIR=<path>           Custom install directory (also --dir=<path>)\n"
        L"  /NO-PATH              Do not add install directory to user PATH\n"
        L"  /NO-SHORTCUT          Do not create Start Menu / Desktop shortcuts\n"
        L"  /NO-ENGINE            Skip downloading llama.cpp inference engine\n"
        L"  /NO-COMFY             Skip installing Embedded Python + ComfyUI\n"
        L"  /UNINSTALL            Uninstall MiniLlama (also --uninstall)\n"
        L"  /?, --help            Show this help message";
}

// ---------------------------------------------------------------------------
// Main Execution Flows
// ---------------------------------------------------------------------------
int run_uninstall(const InstallerOptions& opts,
                  const std::wstring& self_path,
                  ConsoleLogger& log) {
    std::wstring install_dir = opts.install_dir;
    if (!opts.custom_dir) {
        std::wstring reg_dir;
        if (read_reg_string(HKEY_CURRENT_USER, kUninstallRegKey, L"InstallLocation", reg_dir) &&
            !reg_dir.empty()) {
            install_dir = normalize_dir_path(reg_dir);
        } else {
            install_dir = get_default_install_dir();
        }
    }

    if (!opts.silent) {
        std::wstring prompt =
            L"Uninstall MiniLlama (v" + std::wstring(kAppVersion) + L")?\n\n"
            L"This will remove:\n"
            L"  • Installed files in:\n"
            L"    " + install_dir + L"\n"
            L"  • Start Menu & Desktop shortcuts\n"
            L"  • User PATH entry\n"
            L"  • Windows Installed Apps registration\n\n"
            L"Click OK to uninstall, or Cancel to keep MiniLlama.";
        int choice = MessageBoxW(
            nullptr, prompt.c_str(),
            L"Uninstall MiniLlama",
            MB_OKCANCEL | MB_ICONQUESTION);
        if (choice != IDOK) {
            return 0;
        }
    } else {
        log.info(L"Uninstalling MiniLlama from: " + install_dir);
    }

    stop_running_minillama(install_dir);
    set_windows_autostart(install_dir, false);
    remove_all_shortcuts();
    if (opts.silent) {
        log.info(L"  Stopped MiniLlama and removed autostart, Start Menu, and Desktop shortcuts.");
    }

    std::wstring err;
    bool path_removed = false;
    if (!remove_from_user_path(install_dir, path_removed, err)) {
        if (opts.silent) {
            log.error(L"Warning: " + err);
        }
    } else if (opts.silent && path_removed) {
        log.info(L"  Removed install folder from user PATH.");
    }

    if (!unregister_uninstall_entry(err)) {
        if (opts.silent) {
            log.error(L"Warning: " + err);
        }
    } else if (opts.silent) {
        log.info(L"  Removed Windows Installed Apps registration.");
    }

    bool needs_deferred_self_delete = false;
    remove_installed_files(install_dir, self_path, needs_deferred_self_delete);
    if (opts.silent) {
        log.info(L"MiniLlama has been uninstalled.");
    } else {
        MessageBoxW(
            nullptr,
            (L"MiniLlama has been uninstalled from:\n" + install_dir).c_str(),
            L"MiniLlama Uninstalled",
            MB_OK | MB_ICONINFORMATION);
    }

    if (needs_deferred_self_delete) {
        schedule_self_delete(self_path, install_dir);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Modern Dark-Theme Modular Win32 GUI Installer
// ---------------------------------------------------------------------------
constexpr UINT WM_APP_PROGRESS = WM_APP + 101;
constexpr UINT WM_APP_LOG      = WM_APP + 102;
constexpr UINT WM_APP_DONE     = WM_APP + 103;

constexpr int kIdEditDir       = 201;
constexpr int kIdBtnBrowse     = 202;
constexpr int kIdBtnInstall    = 203;
constexpr int kIdBtnCancel     = 204;
constexpr int kIdEditLog       = 205;

constexpr COLORREF kColBg        = RGB(13, 17, 23);
constexpr COLORREF kColHeaderTop = RGB(20, 26, 39);
constexpr COLORREF kColCard      = RGB(22, 27, 34);
constexpr COLORREF kColCardHover = RGB(30, 38, 50);
constexpr COLORREF kColBorder    = RGB(45, 55, 72);
constexpr COLORREF kColInputBg   = RGB(11, 15, 20);
constexpr COLORREF kColText      = RGB(240, 246, 252);
constexpr COLORREF kColMuted     = RGB(139, 148, 158);
constexpr COLORREF kColAccent    = RGB(124, 108, 246);
constexpr COLORREF kColAccentHov = RGB(145, 131, 250);
constexpr COLORREF kColSuccess   = RGB(46, 160, 67);
constexpr COLORREF kColSuccessHv = RGB(63, 185, 80);
constexpr COLORREF kColDanger    = RGB(248, 81, 73);
constexpr COLORREF kColTrack     = RGB(31, 38, 51);
constexpr COLORREF kColPillBg    = RGB(33, 41, 56);

struct ModuleItem {
    std::wstring title;
    std::wstring subtitle;
    std::wstring size_label;
    uint32_t size_mb = 0;
    bool required = false;
    bool checked = true;
    RECT rc{};
};

struct GuiState {
    HWND hwnd = nullptr;
    HWND hwnd_dir = nullptr;
    HWND hwnd_browse = nullptr;
    HWND hwnd_install = nullptr;
    HWND hwnd_cancel = nullptr;
    HWND hwnd_log = nullptr;

    HFONT font_title = nullptr;
    HFONT font_bold = nullptr;
    HFONT font_reg = nullptr;
    HFONT font_small = nullptr;
    HFONT font_mono = nullptr;

    HBRUSH br_bg = nullptr;
    HBRUSH br_input = nullptr;
    HBRUSH br_card = nullptr;

    int dpi = 96;
    int hover_row = -1;
    int hover_btn = 0;

    std::wstring self_path;
    std::wstring install_dir;
    PackedArchive archive;

    std::vector<ModuleItem> modules;

    bool installing = false;
    bool finished = false;
    bool succeeded = false;
    int progress_pct = 0;
    std::wstring status_text = L"Ready to install MiniLlama";

    std::mutex log_mu;
    std::wstring pending_log;
    std::thread worker;
};

int sx(const GuiState& st, int dip) {
    return MulDiv(dip, st.dpi, 96);
}

void draw_round_rect(HDC hdc, const RECT& r, int radius, COLORREF fill, COLORREF border, int border_w = 1) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, border_w, border);
    HGDIOBJ old_br = SelectObject(hdc, br);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    DeleteObject(br);
    DeleteObject(pen);
}

std::wstring pick_folder_dialog(HWND owner, const std::wstring& initial_dir) {
    std::wstring chosen;
    HRESULT hr_co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool did_co = SUCCEEDED(hr_co);

    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(kCLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                  kIID_IFileOpenDialog, reinterpret_cast<void**>(&dlg));
    if (SUCCEEDED(hr) && dlg != nullptr) {
        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts))) {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        dlg->SetTitle(L"Select MiniLlama Install Folder");
        if (!initial_dir.empty()) {
            IShellItem* init_item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(initial_dir.c_str(), nullptr,
                                                      IID_PPV_ARGS(&init_item))) && init_item) {
                dlg->SetFolder(init_item);
                init_item->Release();
            }
        }
        if (SUCCEEDED(dlg->Show(owner))) {
            IShellItem* res = nullptr;
            if (SUCCEEDED(dlg->GetResult(&res)) && res) {
                PWSTR path_ptr = nullptr;
                if (SUCCEEDED(res->GetDisplayName(SIGDN_FILESYSPATH, &path_ptr)) && path_ptr) {
                    chosen = path_ptr;
                    CoTaskMemFree(path_ptr);
                }
                res->Release();
            }
        }
        dlg->Release();
    } else {
        BROWSEINFOW bi{};
        bi.hwndOwner = owner;
        bi.lpszTitle = L"Select MiniLlama Install Folder";
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
        if (pidl) {
            wchar_t buf[MAX_PATH] = {};
            if (SHGetPathFromIDListW(pidl, buf)) {
                chosen = buf;
            }
            CoTaskMemFree(pidl);
        }
    }

    if (did_co) {
        CoUninitialize();
    }
    return chosen;
}

void gui_append_log(GuiState* st, const std::wstring& line) {
    if (!st || !st->hwnd) return;
    {
        std::lock_guard<std::mutex> lk(st->log_mu);
        st->pending_log += line;
        if (line.empty() || line.back() != L'\n') {
            st->pending_log += L"\r\n";
        }
    }
    PostMessageW(st->hwnd, WM_APP_LOG, 0, 0);
}

void gui_set_progress(GuiState* st, int pct, const std::wstring& status) {
    if (!st || !st->hwnd) return;
    auto* msg = new std::wstring(status);
    PostMessageW(st->hwnd, WM_APP_PROGRESS, static_cast<WPARAM>(pct), reinterpret_cast<LPARAM>(msg));
}

bool run_cli_piped_to_gui(const std::wstring& exe_path,
                          const std::wstring& args,
                          const std::wstring& work_dir,
                          GuiState* st) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        return false;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write_pipe;
    si.hStdError = write_pipe;
    si.hStdInput = INVALID_HANDLE_VALUE;

    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe_path + L"\" " + args;
    BOOL ok = CreateProcessW(
        exe_path.c_str(),
        cmd.data(),
        nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
        work_dir.c_str(), &si, &pi);
    CloseHandle(write_pipe);
    if (!ok) {
        CloseHandle(read_pipe);
        return false;
    }

    char chunk[1024];
    std::string accum;
    DWORD got = 0;
    while (ReadFile(read_pipe, chunk, sizeof(chunk) - 1, &got, nullptr) && got > 0) {
        accum.append(chunk, got);
        size_t nl = 0;
        while ((nl = accum.find('\n')) != std::string::npos) {
            std::string line = accum.substr(0, nl);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            accum.erase(0, nl + 1);
            if (!line.empty()) {
                int wlen = MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), nullptr, 0);
                if (wlen > 0) {
                    std::wstring wline(static_cast<size_t>(wlen), L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, line.data(), static_cast<int>(line.size()), wline.data(), wlen);
                    gui_append_log(st, L"  " + wline);
                }
            }
        }
    }
    CloseHandle(read_pipe);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD rc = 1;
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return rc == 0;
}

void run_gui_install_worker(GuiState* st) {
    ConsoleLogger dummy_log;
    std::wstring err;

    auto fail = [&](const std::wstring& msg) {
        gui_append_log(st, L"[ERROR] " + msg);
        gui_set_progress(st, st->progress_pct, L"Installation failed");
        auto* em = new std::wstring(msg);
        PostMessageW(st->hwnd, WM_APP_DONE, 0, reinterpret_cast<LPARAM>(em));
    };

    const bool do_engine    = st->modules[1].checked;
    const bool do_comfy     = st->modules[2].checked;
    const bool do_path      = st->modules[3].checked;
    const bool do_shortcuts = st->modules[4].checked;
    const bool do_autostart = (st->modules.size() > 5) ? st->modules[5].checked : true;
    const std::wstring install_dir = st->install_dir;

    stop_running_minillama(install_dir);

    gui_set_progress(st, 8, L"Extracting MiniLlama core & dashboard assets...");
    gui_append_log(st, L"Installing MiniLlama v" + std::wstring(kAppVersion) + L" -> " + install_dir);

    UniqueHandle self_file(CreateFileW(
        st->self_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!self_file.valid()) {
        fail(L"Failed to open installer binary: " + format_win32_error(GetLastError()));
        return;
    }

    if (!extract_archive(self_file.get(), st->archive, install_dir, st->self_path, dummy_log, true, err)) {
        fail(err);
        return;
    }
    gui_append_log(st, L"[OK] Extracted " + std::to_wstring(st->archive.file_count) + L" core files + Uninstall-MiniLlama.exe");

    if (do_path) {
        gui_set_progress(st, 22, L"Adding `minillama` command to user PATH...");
        bool already = false;
        if (!add_to_user_path(install_dir, already, err)) {
            fail(err);
            return;
        }
        gui_append_log(st, already
            ? L"[OK] User PATH already includes " + install_dir
            : L"[OK] Added `minillama` to user PATH (" + install_dir + L")");
    }

    gui_set_progress(st, 30, L"Registering MiniLlama in Windows Installed Apps...");
    if (!register_uninstall_entry(install_dir, st->archive.total_unpacked_bytes, err)) {
        fail(err);
        return;
    }
    gui_append_log(st, L"[OK] Registered MiniLlama in Windows Settings -> Installed Apps");

    if (do_shortcuts) {
        gui_set_progress(st, 38, L"Creating Start Menu & Desktop shortcuts...");
        if (!create_all_shortcuts(install_dir, err)) {
            fail(err);
            return;
        }
        gui_append_log(st, L"[OK] Created Start Menu and Desktop shortcuts");
    }

    const std::wstring exe_path = join_path(install_dir, L"minillama.exe");

    if (do_engine) {
        gui_set_progress(st, 48, L"Downloading optimal llama.cpp engine for your GPU/CPU...");
        gui_append_log(st, L"Setting up llama.cpp inference engine...");
        if (run_cli_piped_to_gui(exe_path, L"engines install", install_dir, st)) {
            gui_append_log(st, L"[OK] llama.cpp engine installed");
        } else {
            gui_append_log(st, L"[WARN] llama.cpp engine setup skipped or failed (you can run `minillama engines install` later)");
        }
    }

    if (do_comfy) {
        gui_set_progress(st, 66, L"Installing portable Embedded Python 3.11...");
        gui_append_log(st, L"Setting up Embedded Python 3.11 for ComfyUI...");
        run_cli_piped_to_gui(exe_path, L"python install", install_dir, st);

        gui_set_progress(st, 82, L"Installing ComfyUI Media Studio...");
        gui_append_log(st, L"Setting up ComfyUI Media Studio...");
        if (run_cli_piped_to_gui(exe_path, L"comfy install", install_dir, st)) {
            gui_append_log(st, L"[OK] ComfyUI Media Studio ready");
        } else {
            gui_append_log(st, L"[WARN] ComfyUI install did not finish cleanly (you can retry via `minillama comfy install`)");
        }
    }

    if (do_autostart) {
        gui_set_progress(st, 95, L"Enabling login autostart & starting background tray...");
        if (set_windows_autostart(install_dir, true)) {
            gui_append_log(st, L"[OK] Enabled automatic login startup (background daemon + system tray)");
        }
    }
    launch_minillama_desktop(install_dir, true);
    gui_append_log(st, L"[OK] MiniLlama background daemon & system tray started");

    gui_set_progress(st, 100, L"MiniLlama installed successfully!");
    gui_append_log(st, L"All done! Click Launch MiniLlama or click the system tray icon anytime.");
    PostMessageW(st->hwnd, WM_APP_DONE, 1, 0);
}

void layout_gui_rects(GuiState& st, int client_w) {
    const int pad = sx(st, 24);
    const int card_w = client_w - pad * 2;
    int y = sx(st, 198);
    const int row_h = sx(st, 46);
    const int row_gap = sx(st, 6);
    for (size_t i = 0; i < st.modules.size(); ++i) {
        st.modules[i].rc = RECT{
            pad + sx(st, 12),
            y,
            pad + card_w - sx(st, 12),
            y + row_h
        };
        y += row_h + row_gap;
    }
}

std::wstring format_total_selected_size(const GuiState& st) {
    uint32_t total_mb = 5;
    for (size_t i = 1; i < st.modules.size(); ++i) {
        if (st.modules[i].checked) total_mb += st.modules[i].size_mb;
    }
    if (total_mb >= 1024) {
        double gb = static_cast<double>(total_mb) / 1024.0;
        wchar_t buf[64];
        swprintf(buf, 64, L"Est. disk: ~%.2f GB", gb);
        return buf;
    }
    return L"Est. disk: ~" + std::to_wstring(total_mb) + L" MB";
}

void paint_gui(GuiState& st, HDC hdc_screen) {
    RECT rc{};
    GetClientRect(st.hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    HDC hdc = CreateCompatibleDC(hdc_screen);
    HBITMAP bmp = CreateCompatibleBitmap(hdc_screen, w, h);
    HGDIOBJ old_bmp = SelectObject(hdc, bmp);

    // 1. Background
    FillRect(hdc, &rc, st.br_bg);
    SetBkMode(hdc, TRANSPARENT);

    // 2. Top header panel
    RECT hdr_rc{0, 0, w, sx(st, 82)};
    HBRUSH br_hdr = CreateSolidBrush(kColHeaderTop);
    FillRect(hdc, &hdr_rc, br_hdr);
    DeleteObject(br_hdr);
    HPEN sep_pen = CreatePen(PS_SOLID, 1, kColBorder);
    HGDIOBJ old_pen = SelectObject(hdc, sep_pen);
    MoveToEx(hdc, 0, hdr_rc.bottom - 1, nullptr);
    LineTo(hdc, w, hdr_rc.bottom - 1);
    SelectObject(hdc, old_pen);
    DeleteObject(sep_pen);

    const int pad = sx(st, 24);

    // Emblem badge
    RECT logo_rc{pad, sx(st, 18), pad + sx(st, 44), sx(st, 62)};
    draw_round_rect(hdc, logo_rc, sx(st, 12), kColAccent, kColAccentHov, 1);
    SelectObject(hdc, st.font_title);
    SetTextColor(hdc, RGB(255, 255, 255));
    DrawTextW(hdc, L"M", -1, &logo_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // Title + Version pill + subtitle
    RECT title_rc{pad + sx(st, 56), sx(st, 16), w - sx(st, 150), sx(st, 44)};
    SelectObject(hdc, st.font_title);
    SetTextColor(hdc, kColText);
    DrawTextW(hdc, L"MiniLlama Setup", -1, &title_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    RECT pill_rc{w - pad - sx(st, 118), sx(st, 22), w - pad, sx(st, 44)};
    draw_round_rect(hdc, pill_rc, sx(st, 11), kColPillBg, kColBorder, 1);
    SelectObject(hdc, st.font_small);
    SetTextColor(hdc, RGB(180, 172, 255));
    DrawTextW(hdc, L"v1.2.0 · C++20", -1, &pill_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    RECT sub_rc{pad + sx(st, 56), sx(st, 44), w - pad, sx(st, 66)};
    SelectObject(hdc, st.font_small);
    SetTextColor(hdc, kColMuted);
    DrawTextW(hdc, L"Standalone local AI workspace · Modular installer & `minillama` CLI", -1, &sub_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // 3. Install Location Card
    RECT dir_card{pad, sx(st, 96), w - pad, sx(st, 164)};
    draw_round_rect(hdc, dir_card, sx(st, 12), kColCard, kColBorder, 1);
    RECT dir_lbl{dir_card.left + sx(st, 14), dir_card.top + sx(st, 8), dir_card.right - sx(st, 14), dir_card.top + sx(st, 26)};
    SelectObject(hdc, st.font_small);
    SetTextColor(hdc, kColMuted);
    DrawTextW(hdc, L"INSTALL LOCATION", -1, &dir_lbl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // Subtle border around edit box
    RECT edit_frame{dir_card.left + sx(st, 13), dir_card.top + sx(st, 29), dir_card.right - sx(st, 106), dir_card.top + sx(st, 57)};
    draw_round_rect(hdc, edit_frame, sx(st, 7), kColInputBg, kColBorder, 1);

    if (!st.installing && !st.finished) {
        // 4. Modular Components Card
        RECT mod_card{pad, sx(st, 174), w - pad, sx(st, 476)};
        draw_round_rect(hdc, mod_card, sx(st, 12), kColCard, kColBorder, 1);

        RECT mod_hdr{mod_card.left + sx(st, 14), mod_card.top + sx(st, 8), mod_card.left + sx(st, 260), mod_card.top + sx(st, 24)};
        SelectObject(hdc, st.font_small);
        SetTextColor(hdc, kColMuted);
        DrawTextW(hdc, L"SELECT MODULES & OPTIONS", -1, &mod_hdr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        std::wstring est = format_total_selected_size(st);
        RECT est_rc{mod_card.right - sx(st, 220), mod_card.top + sx(st, 8), mod_card.right - sx(st, 14), mod_card.top + sx(st, 24)};
        SetTextColor(hdc, RGB(165, 180, 252));
        DrawTextW(hdc, est.c_str(), -1, &est_rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        layout_gui_rects(st, w);
        for (size_t i = 0; i < st.modules.size(); ++i) {
            const auto& m = st.modules[i];
            const bool hov = (static_cast<int>(i) == st.hover_row && !m.required);
            COLORREF row_bg = hov ? kColCardHover : RGB(17, 22, 29);
            COLORREF row_bd = m.checked ? RGB(66, 72, 118) : kColBorder;
            draw_round_rect(hdc, m.rc, sx(st, 8), row_bg, row_bd, 1);

            // Checkbox
            int cb_sz = sx(st, 18);
            int cb_x = m.rc.left + sx(st, 12);
            int cb_y = m.rc.top + (m.rc.bottom - m.rc.top - cb_sz) / 2;
            RECT cb_rc{cb_x, cb_y, cb_x + cb_sz, cb_y + cb_sz};
            COLORREF cb_fill = m.checked ? (m.required ? RGB(88, 80, 180) : kColAccent) : kColInputBg;
            COLORREF cb_bd = m.checked ? kColAccentHov : kColBorder;
            draw_round_rect(hdc, cb_rc, sx(st, 5), cb_fill, cb_bd, 1);

            if (m.checked) {
                HPEN chk_pen = CreatePen(PS_SOLID, sx(st, 2), RGB(255, 255, 255));
                HGDIOBJ op = SelectObject(hdc, chk_pen);
                MoveToEx(hdc, cb_x + sx(st, 4), cb_y + sx(st, 9), nullptr);
                LineTo(hdc, cb_x + sx(st, 8), cb_y + sx(st, 13));
                LineTo(hdc, cb_x + sx(st, 14), cb_y + sx(st, 5));
                SelectObject(hdc, op);
                DeleteObject(chk_pen);
            }

            // Title & subtitle
            RECT tr{cb_rc.right + sx(st, 12), m.rc.top + sx(st, 5), m.rc.right - sx(st, 108), m.rc.top + sx(st, 24)};
            SelectObject(hdc, st.font_bold);
            SetTextColor(hdc, kColText);
            DrawTextW(hdc, m.title.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            RECT sr{cb_rc.right + sx(st, 12), m.rc.top + sx(st, 23), m.rc.right - sx(st, 108), m.rc.bottom - sx(st, 5)};
            SelectObject(hdc, st.font_small);
            SetTextColor(hdc, kColMuted);
            DrawTextW(hdc, m.subtitle.c_str(), -1, &sr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            // Size / status badge on right
            RECT sz_rc{m.rc.right - sx(st, 100), m.rc.top + sx(st, 12), m.rc.right - sx(st, 10), m.rc.bottom - sx(st, 12)};
            draw_round_rect(hdc, sz_rc, sx(st, 8), kColPillBg, kColBorder, 1);
            SelectObject(hdc, st.font_small);
            SetTextColor(hdc, m.required ? RGB(180, 172, 255) : kColMuted);
            DrawTextW(hdc, m.size_label.c_str(), -1, &sz_rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
    } else {
        // 4b. Installing / Finished Card (Progress Bar + Log frame)
        RECT prog_card{pad, sx(st, 174), w - pad, sx(st, 476)};
        draw_round_rect(hdc, prog_card, sx(st, 12), kColCard, kColBorder, 1);

        RECT st_rc{prog_card.left + sx(st, 16), prog_card.top + sx(st, 14), prog_card.right - sx(st, 72), prog_card.top + sx(st, 36)};
        SelectObject(hdc, st.font_bold);
        SetTextColor(hdc, st.finished ? (st.succeeded ? RGB(86, 211, 100) : kColDanger) : kColText);
        DrawTextW(hdc, st.status_text.c_str(), -1, &st_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        std::wstring pct_str = std::to_wstring(st.progress_pct) + L"%";
        RECT pct_rc{prog_card.right - sx(st, 68), prog_card.top + sx(st, 14), prog_card.right - sx(st, 16), prog_card.top + sx(st, 36)};
        SetTextColor(hdc, kColMuted);
        DrawTextW(hdc, pct_str.c_str(), -1, &pct_rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

        RECT bar_bg{prog_card.left + sx(st, 16), prog_card.top + sx(st, 44), prog_card.right - sx(st, 16), prog_card.top + sx(st, 58)};
        draw_round_rect(hdc, bar_bg, sx(st, 7), kColTrack, kColBorder, 1);
        int fill_w = MulDiv(bar_bg.right - bar_bg.left, std::clamp(st.progress_pct, 0, 100), 100);
        if (fill_w > sx(st, 6)) {
            RECT bar_fg{bar_bg.left, bar_bg.top, bar_bg.left + fill_w, bar_bg.bottom};
            COLORREF fc = st.finished ? (st.succeeded ? kColSuccess : kColDanger) : kColAccent;
            draw_round_rect(hdc, bar_fg, sx(st, 7), fc, fc, 1);
        }

        RECT log_frame{prog_card.left + sx(st, 15), prog_card.top + sx(st, 71), prog_card.right - sx(st, 15), prog_card.bottom - sx(st, 14)};
        draw_round_rect(hdc, log_frame, sx(st, 8), kColInputBg, kColBorder, 1);
    }

    // 5. Footer status hint
    RECT foot_rc{pad, sx(st, 492), w - pad - sx(st, 280), sx(st, 532)};
    SelectObject(hdc, st.font_small);
    SetTextColor(hdc, kColMuted);
    const wchar_t* foot_txt = st.finished
        ? (st.succeeded ? L"Command `minillama` is ready in new terminals." : L"Review log above for error details.")
        : (st.installing ? L"Please wait while MiniLlama sets up your components..." : L"No admin privileges required · Installs per-user");
    DrawTextW(hdc, foot_txt, -1, &foot_rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    BitBlt(hdc_screen, 0, 0, w, h, hdc, 0, 0, SRCCOPY);
    SelectObject(hdc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(hdc);
}

void draw_owner_button(const GuiState& st, const DRAWITEMSTRUCT* dis) {
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;
    const int id = static_cast<int>(dis->CtlID);
    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    const bool hovered = (st.hover_btn == id) && !disabled;

    COLORREF bg = kColPillBg;
    COLORREF bd = kColBorder;
    COLORREF fg = kColText;

    if (id == kIdBtnInstall) {
        if (disabled) {
            bg = RGB(52, 56, 72);
            bd = kColBorder;
            fg = kColMuted;
        } else if (st.finished && st.succeeded) {
            bg = pressed ? RGB(35, 134, 54) : (hovered ? kColSuccessHv : kColSuccess);
            bd = kColSuccessHv;
            fg = RGB(255, 255, 255);
        } else {
            bg = pressed ? RGB(102, 86, 224) : (hovered ? kColAccentHov : kColAccent);
            bd = kColAccentHov;
            fg = RGB(255, 255, 255);
        }
    } else {
        if (disabled) {
            bg = RGB(24, 28, 36);
            fg = RGB(90, 98, 110);
        } else if (hovered || pressed) {
            bg = RGB(45, 55, 72);
            bd = RGB(82, 96, 120);
        }
    }

    FillRect(hdc, &rc, (id == kIdBtnBrowse) ? st.br_card : st.br_bg);
    draw_round_rect(hdc, rc, sx(st, 8), bg, bd, 1);

    wchar_t label[128] = {};
    GetWindowTextW(dis->hwndItem, label, 128);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, fg);
    SelectObject(hdc, (id == kIdBtnInstall) ? st.font_bold : st.font_reg);
    DrawTextW(hdc, label, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

LRESULT CALLBACK installer_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<GuiState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        case WM_CREATE: {
            if (!st) return -1;
            st->hwnd = hwnd;

            // Enable Windows 10/11 dark title bar
            BOOL dark = TRUE;
            DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

            st->br_bg    = CreateSolidBrush(kColBg);
            st->br_input = CreateSolidBrush(kColInputBg);
            st->br_card  = CreateSolidBrush(kColCard);

            auto make_font = [&](int pt, int weight, const wchar_t* face) {
                return CreateFontW(-MulDiv(pt, st->dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
            };
            st->font_title = make_font(15, FW_SEMIBOLD, L"Segoe UI");
            st->font_bold  = make_font(10, FW_SEMIBOLD, L"Segoe UI");
            st->font_reg   = make_font(10, FW_NORMAL,   L"Segoe UI");
            st->font_small = make_font(8,  FW_NORMAL,   L"Segoe UI");
            st->font_mono  = make_font(9,  FW_NORMAL,   L"Consolas");

            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int w = rc.right - rc.left;
            const int pad = sx(*st, 24);

            st->hwnd_dir = CreateWindowExW(
                0, L"EDIT", st->install_dir.c_str(),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                pad + sx(*st, 18), sx(*st, 129), w - pad * 2 - sx(*st, 126), sx(*st, 20),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditDir)), nullptr, nullptr);
            SendMessageW(st->hwnd_dir, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_reg), TRUE);

            st->hwnd_browse = CreateWindowExW(
                0, L"BUTTON", L"Browse...",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                w - pad - sx(*st, 98), sx(*st, 125), sx(*st, 84), sx(*st, 28),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnBrowse)), nullptr, nullptr);

            st->hwnd_log = CreateWindowExW(
                0, L"EDIT", L"",
                WS_CHILD | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
                pad + sx(*st, 20), sx(*st, 250), w - pad * 2 - sx(*st, 40), sx(*st, 206),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditLog)), nullptr, nullptr);
            SendMessageW(st->hwnd_log, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_mono), TRUE);

            st->hwnd_cancel = CreateWindowExW(
                0, L"BUTTON", L"Cancel",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                w - pad - sx(*st, 266), sx(*st, 494), sx(*st, 96), sx(*st, 36),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnCancel)), nullptr, nullptr);

            st->hwnd_install = CreateWindowExW(
                0, L"BUTTON", L"Install MiniLlama",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                w - pad - sx(*st, 160), sx(*st, 494), sx(*st, 160), sx(*st, 36),
                hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnInstall)), nullptr, nullptr);

            layout_gui_rects(*st, w);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (st) paint_gui(*st, hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            if (!st) break;
            HDC hdc = reinterpret_cast<HDC>(wp);
            HWND ctl = reinterpret_cast<HWND>(lp);
            SetBkColor(hdc, kColInputBg);
            SetTextColor(hdc, (ctl == st->hwnd_log) ? RGB(170, 186, 204) : kColText);
            return reinterpret_cast<LRESULT>(st->br_input);
        }
        case WM_DRAWITEM: {
            if (st) {
                draw_owner_button(*st, reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
                return TRUE;
            }
            break;
        }
        case WM_MOUSEMOVE: {
            if (!st || st->installing || st->finished) break;
            POINT pt{static_cast<int>(static_cast<short>(LOWORD(lp))),
                     static_cast<int>(static_cast<short>(HIWORD(lp)))};
            int new_hov = -1;
            for (size_t i = 0; i < st->modules.size(); ++i) {
                if (PtInRect(&st->modules[i].rc, pt)) {
                    new_hov = static_cast<int>(i);
                    break;
                }
            }
            if (new_hov != st->hover_row) {
                st->hover_row = new_hov;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (!st || st->installing || st->finished) break;
            POINT pt{static_cast<int>(static_cast<short>(LOWORD(lp))),
                     static_cast<int>(static_cast<short>(HIWORD(lp)))};
            for (size_t i = 0; i < st->modules.size(); ++i) {
                if (PtInRect(&st->modules[i].rc, pt) && !st->modules[i].required) {
                    st->modules[i].checked = !st->modules[i].checked;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    break;
                }
            }
            return 0;
        }
        case WM_COMMAND: {
            if (!st) break;
            const int id = LOWORD(wp);
            if (id == kIdBtnBrowse && !st->installing) {
                wchar_t cur[MAX_PATH] = {};
                GetWindowTextW(st->hwnd_dir, cur, MAX_PATH);
                std::wstring picked = pick_folder_dialog(hwnd, cur);
                if (!picked.empty()) {
                    std::wstring norm = normalize_dir_path(picked);
                    // Append \MiniLlama if user picked a generic parent folder like C:\Apps
                    std::wstring low = to_lower(norm);
                    if (low.find(L"minillama") == std::wstring::npos) {
                        norm = join_path(norm, L"MiniLlama");
                    }
                    st->install_dir = norm;
                    SetWindowTextW(st->hwnd_dir, norm.c_str());
                }
                return 0;
            }
            if (id == kIdBtnCancel) {
                if (!st->installing) {
                    DestroyWindow(hwnd);
                }
                return 0;
            }
            if (id == kIdBtnInstall) {
                if (st->finished && st->succeeded) {
                    launch_minillama_desktop(st->install_dir, false);
                    DestroyWindow(hwnd);
                    return 0;
                }
                if (st->installing) return 0;

                wchar_t dir_buf[1024] = {};
                GetWindowTextW(st->hwnd_dir, dir_buf, 1024);
                std::wstring chosen = normalize_dir_path(dir_buf);
                if (chosen.empty()) {
                    MessageBoxW(hwnd, L"Please enter a valid install directory.", L"MiniLlama Setup", MB_OK | MB_ICONWARNING);
                    return 0;
                }
                st->install_dir = chosen;
                st->installing = true;
                st->progress_pct = 2;
                st->status_text = L"Starting installation...";

                EnableWindow(st->hwnd_dir, FALSE);
                EnableWindow(st->hwnd_browse, FALSE);
                EnableWindow(st->hwnd_install, FALSE);
                EnableWindow(st->hwnd_cancel, FALSE);
                SetWindowTextW(st->hwnd_install, L"Installing...");
                ShowWindow(st->hwnd_log, SW_SHOW);
                InvalidateRect(hwnd, nullptr, FALSE);

                st->worker = std::thread(run_gui_install_worker, st);
                return 0;
            }
            break;
        }
        case WM_APP_PROGRESS: {
            if (!st) break;
            st->progress_pct = static_cast<int>(wp);
            auto* msg_ptr = reinterpret_cast<std::wstring*>(lp);
            if (msg_ptr) {
                st->status_text = *msg_ptr;
                delete msg_ptr;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_APP_LOG: {
            if (!st) break;
            std::wstring chunk;
            {
                std::lock_guard<std::mutex> lk(st->log_mu);
                chunk.swap(st->pending_log);
            }
            if (!chunk.empty() && st->hwnd_log) {
                int len = GetWindowTextLengthW(st->hwnd_log);
                SendMessageW(st->hwnd_log, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
                SendMessageW(st->hwnd_log, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(chunk.c_str()));
            }
            return 0;
        }
        case WM_APP_DONE: {
            if (!st) break;
            if (st->worker.joinable()) st->worker.join();
            st->installing = false;
            st->finished = true;
            st->succeeded = (wp != 0);
            auto* err_ptr = reinterpret_cast<std::wstring*>(lp);
            if (err_ptr) {
                if (!st->succeeded) {
                    MessageBoxW(hwnd, err_ptr->c_str(), L"MiniLlama Setup Error", MB_OK | MB_ICONERROR);
                }
                delete err_ptr;
            }
            EnableWindow(st->hwnd_cancel, TRUE);
            SetWindowTextW(st->hwnd_cancel, L"Close");
            if (st->succeeded) {
                EnableWindow(st->hwnd_install, TRUE);
                SetWindowTextW(st->hwnd_install, L"Launch MiniLlama");
            } else {
                SetWindowTextW(st->hwnd_install, L"Failed");
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_CLOSE: {
            if (st && st->installing) {
                return 0; // Do not close mid-extraction
            }
            DestroyWindow(hwnd);
            return 0;
        }
        case WM_DESTROY: {
            if (st) {
                if (st->worker.joinable()) st->worker.join();
                if (st->font_title) DeleteObject(st->font_title);
                if (st->font_bold)  DeleteObject(st->font_bold);
                if (st->font_reg)   DeleteObject(st->font_reg);
                if (st->font_small) DeleteObject(st->font_small);
                if (st->font_mono)  DeleteObject(st->font_mono);
                if (st->br_bg)      DeleteObject(st->br_bg);
                if (st->br_input)   DeleteObject(st->br_input);
                if (st->br_card)    DeleteObject(st->br_card);
            }
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int run_gui_installer(const InstallerOptions& opts,
                      const std::wstring& self_path,
                      const PackedArchive& archive) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    GuiState st;
    st.self_path = self_path;
    st.install_dir = opts.custom_dir ? opts.install_dir : get_default_install_dir();
    st.archive = archive;
    st.dpi = static_cast<int>(GetDpiForSystem());
    if (st.dpi < 96) st.dpi = 96;

    st.modules = {
        {L"MiniLlama Core (Desktop App, Daemon & `minillama` CLI)", L"Native C++20 engine, dark WebView2 Desktop App, system tray & API", L"Required", 5, true, true, {}},
        {L"Local LLM Engine (llama.cpp)", L"Auto-detects NVIDIA CUDA, Vulkan GPU, or CPU build", L"~180 MB", 180, false, opts.install_engine, {}},
        {L"ComfyUI Media Studio + Embedded Python 3.11", L"Portable Python 3.11 & ComfyUI for Image, Video & Music", L"~4.5 GB", 4600, false, opts.install_comfy, {}},
        {L"Add `minillama` Command to User PATH", L"Run `minillama` directly from PowerShell, CMD, or Terminal", L"PATH", 0, false, opts.add_to_path, {}},
        {L"Create Start Menu & Desktop Shortcuts", L"One-click launch for MiniLlama Desktop App", L"Shortcuts", 0, false, opts.create_shortcuts, {}},
        {L"Start Automatically at Login (Background Tray)", L"Runs daemon & system tray continuously in the background", L"Autostart", 0, false, opts.autostart, {}},
    };

    const wchar_t* cls_name = L"MiniLlamaSetupWindowClass";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = installer_wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    wc.lpszClassName = cls_name;
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT wr{0, 0, sx(st, 660), sx(st, 604)};
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    const int win_w = wr.right - wr.left;
    const int win_h = wr.bottom - wr.top;
    const int scr_w = GetSystemMetrics(SM_CXSCREEN);
    const int scr_h = GetSystemMetrics(SM_CYSCREEN);
    const int pos_x = std::max(0, (scr_w - win_w) / 2);
    const int pos_y = std::max(0, (scr_h - win_h) / 2);

    HWND hwnd = CreateWindowExW(
        0, cls_name, L"MiniLlama Setup",
        style, pos_x, pos_y, win_w, win_h,
        nullptr, nullptr, wc.hInstance, &st);
    if (!hwnd) {
        return 1;
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return st.succeeded || !st.finished ? 0 : 1;
}

int run_install(const InstallerOptions& opts,
                const std::wstring& self_path,
                ConsoleLogger& log) {
    const std::wstring install_dir =
        opts.custom_dir ? opts.install_dir : get_default_install_dir();

    UniqueHandle self_file(CreateFileW(
        self_path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr));
    if (!self_file.valid()) {
        std::wstring err = L"Failed to open installer executable: " + format_win32_error(GetLastError());
        if (opts.silent) {
            log.error(L"Error: " + err);
        } else {
            MessageBoxW(nullptr, err.c_str(), L"MiniLlama Setup Error", MB_OK | MB_ICONERROR);
        }
        return 1;
    }

    PackedArchive archive;
    std::wstring err;
    if (!read_embedded_archive(self_file.get(), archive, err)) {
        if (opts.silent) {
            log.error(L"Error: " + err);
        } else {
            MessageBoxW(nullptr, err.c_str(), L"MiniLlama Setup Error", MB_OK | MB_ICONERROR);
        }
        return 1;
    }

    if (!opts.silent) {
        self_file.reset();
        return run_gui_installer(opts, self_path, archive);
    }

    log.info(L"Installing MiniLlama v" + std::wstring(kAppVersion) +
             L" to: " + install_dir);

    stop_running_minillama(install_dir);

    // 1. Extract embedded files + copy Uninstall-MiniLlama.exe
    if (!extract_archive(self_file.get(), archive, install_dir, self_path, log, opts.silent, err)) {
        if (opts.silent) {
            log.error(L"Error: " + err);
        } else {
            MessageBoxW(nullptr, err.c_str(), L"MiniLlama Setup Error", MB_OK | MB_ICONERROR);
        }
        return 1;
    }

    // 2. Add install dir to user PATH (idempotent)
    if (opts.add_to_path) {
        bool already_in_path = false;
        if (!add_to_user_path(install_dir, already_in_path, err)) {
            if (opts.silent) {
                log.error(L"Error: " + err);
            } else {
                MessageBoxW(nullptr, err.c_str(), L"MiniLlama Setup Error", MB_OK | MB_ICONERROR);
            }
            return 1;
        }
        if (opts.silent) {
            log.info(already_in_path
                         ? L"  User PATH already contains install directory."
                         : L"  Added install directory to user PATH.");
        }
    }

    // 3. Register in Windows Settings -> Installed Apps
    if (!register_uninstall_entry(install_dir, archive.total_unpacked_bytes, err)) {
        if (opts.silent) {
            log.error(L"Error: " + err);
        } else {
            MessageBoxW(nullptr, err.c_str(), L"MiniLlama Setup Error", MB_OK | MB_ICONERROR);
        }
        return 1;
    }
    if (opts.silent) {
        log.info(L"  Registered in Windows Installed Apps.");
    }

    // 4. Create Start Menu and Desktop shortcuts
    if (opts.create_shortcuts) {
        if (!create_all_shortcuts(install_dir, err)) {
            if (opts.silent) {
                log.error(L"Error: " + err);
            } else {
                MessageBoxW(nullptr, err.c_str(), L"MiniLlama Setup Error", MB_OK | MB_ICONERROR);
            }
            return 1;
        }
        if (opts.silent) {
            log.info(L"  Created Start Menu and Desktop shortcuts.");
        }
    }

    // 5. Install llama.cpp inference engine and Embedded Python + ComfyUI Media Studio
    auto run_post_cli = [&](const std::wstring& args, const std::wstring& label) -> bool {
        const std::wstring exe_path = join_path(install_dir, L"minillama.exe");
        std::wstring cmdline = L"\"" + exe_path + L"\" " + args;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        DWORD flags = opts.silent ? CREATE_NO_WINDOW : CREATE_NEW_CONSOLE;
        if (opts.silent) {
            log.info(L"  Running: " + label + L"...");
        }
        if (!CreateProcessW(
                exe_path.c_str(),
                cmdline.data(),
                nullptr, nullptr, FALSE, flags, nullptr,
                install_dir.c_str(), &si, &pi)) {
            if (opts.silent) {
                log.error(L"  Warning: failed to launch " + label);
            }
            return false;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD rc = 1;
        GetExitCodeProcess(pi.hProcess, &rc);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return rc == 0;
    };

    if (opts.install_engine) {
        run_post_cli(L"engines install", L"llama.cpp engine setup");
    }
    if (opts.install_comfy) {
        run_post_cli(L"python install", L"Embedded Python 3.11 setup");
        run_post_cli(L"comfy install", L"ComfyUI Media Studio setup");
    }

    if (opts.autostart) {
        if (set_windows_autostart(install_dir, true) && opts.silent) {
            log.info(L"  Enabled automatic startup on Windows login.");
        }
    }
    launch_minillama_desktop(install_dir, true);
    if (opts.silent) {
        log.info(L"  Started MiniLlama background daemon and system tray.");
    }

    if (opts.silent) {
        log.info(L"MiniLlama v" + std::wstring(kAppVersion) + L" installed successfully!");
        return 0;
    }

    std::wstring done_msg =
        L"MiniLlama v" + std::wstring(kAppVersion) + L" has been installed successfully!\n\n"
        L"Install folder:\n  " + install_dir + L"\n\n"
        L"Launch MiniLlama Desktop App now?";

    int launch = MessageBoxW(
        nullptr,
        done_msg.c_str(),
        L"MiniLlama Setup Complete",
        MB_YESNO | MB_ICONINFORMATION);

    if (launch == IDYES) {
        launch_minillama_desktop(install_dir, false);
    }

    return 0;
}

} // namespace

int main() {
    ConsoleLogger log;
    InstallerOptions opts;
    std::wstring err;

    if (!parse_cli_args(opts, err)) {
        log.init_if_needed();
        log.error(L"Error: " + err);
        MessageBoxW(nullptr, (err + L"\n\n" + build_usage_text()).c_str(),
                    L"MiniLlama Setup", MB_OK | MB_ICONERROR);
        return 1;
    }

    if (opts.silent || opts.show_help) {
        log.init_if_needed();
    }

    if (opts.show_help) {
        if (opts.silent) {
            log.info(build_usage_text());
        } else {
            log.info(build_usage_text());
            MessageBoxW(nullptr, build_usage_text().c_str(),
                        L"MiniLlama Setup", MB_OK | MB_ICONINFORMATION);
        }
        return 0;
    }

    const std::wstring self_path = get_self_exe_path();
    if (self_path.empty()) {
        const std::wstring msg = L"Failed to determine installer executable path.";
        if (opts.silent) {
            log.error(L"Error: " + msg);
        } else {
            MessageBoxW(nullptr, msg.c_str(), L"MiniLlama Setup Error", MB_OK | MB_ICONERROR);
        }
        return 1;
    }

    if (opts.uninstall) {
        return run_uninstall(opts, self_path, log);
    }
    return run_install(opts, self_path, log);
}
