#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "minillama/net.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace minillama::net {

namespace {

constexpr size_t kHashChunkSize = 128 * 1024;

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trim_ascii(const std::string& s) {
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

std::string bytes_to_hex_lower(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[2 * i] = kHex[(data[i] >> 4) & 0x0F];
        out[2 * i + 1] = kHex[data[i] & 0x0F];
    }
    return out;
}

#ifdef _WIN32
constexpr wchar_t kUserAgent[] = L"MiniLlama/1.2.0-cpp";
constexpr size_t kDownloadChunkSize = 128 * 1024;

struct WinHttpHandle {
    HINTERNET h = nullptr;
    WinHttpHandle() = default;
    explicit WinHttpHandle(HINTERNET handle) : h(handle) {}
    ~WinHttpHandle() { reset(); }
    WinHttpHandle(const WinHttpHandle&) = delete;
    WinHttpHandle& operator=(const WinHttpHandle&) = delete;
    WinHttpHandle(WinHttpHandle&& other) noexcept : h(other.h) { other.h = nullptr; }
    WinHttpHandle& operator=(WinHttpHandle&& other) noexcept {
        if (this != &other) {
            reset();
            h = other.h;
            other.h = nullptr;
        }
        return *this;
    }
    void reset(HINTERNET new_h = nullptr) {
        if (h) {
            WinHttpCloseHandle(h);
        }
        h = new_h;
    }
    explicit operator bool() const { return h != nullptr; }
};

struct BCryptAlgHandle {
    BCRYPT_ALG_HANDLE h = nullptr;
    ~BCryptAlgHandle() {
        if (h) {
            BCryptCloseAlgorithmProvider(h, 0);
        }
    }
};

struct BCryptHashHandle {
    BCRYPT_HASH_HANDLE h = nullptr;
    ~BCryptHashHandle() {
        if (h) {
            BCryptDestroyHash(h);
        }
    }
};

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return {};
    }
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::string wide_to_utf8(const wchar_t* data, size_t len) {
    if (!data || len == 0) {
        return {};
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, data, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, data, static_cast<int>(len), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string format_win32_error(const char* stage, DWORD err) {
    wchar_t* msg_buf = nullptr;
    DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                  FORMAT_MESSAGE_IGNORE_INSERTS;
    DWORD len = FormatMessageW(flags, nullptr, err, 0, reinterpret_cast<LPWSTR>(&msg_buf), 0, nullptr);
    if (len == 0) {
        HMODULE winhttp_mod = GetModuleHandleW(L"winhttp.dll");
        if (winhttp_mod) {
            len = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_HMODULE |
                                     FORMAT_MESSAGE_IGNORE_INSERTS,
                                 winhttp_mod, err, 0, reinterpret_cast<LPWSTR>(&msg_buf), 0, nullptr);
        }
    }
    std::string detail;
    if (len > 0 && msg_buf) {
        detail = trim_ascii(wide_to_utf8(msg_buf, len));
        LocalFree(msg_buf);
    }
    std::ostringstream oss;
    oss << stage << " failed (error " << err;
    if (!detail.empty()) {
        oss << ": " << detail;
    }
    oss << ")";
    return oss.str();
}

struct ParsedUrl {
    bool is_https = false;
    std::wstring host;
    INTERNET_PORT port = 0;
    std::wstring path_and_query;
};

bool parse_url(const std::string& url, ParsedUrl& out, std::string& err) {
    std::wstring wurl = utf8_to_wide(url);
    if (wurl.empty()) {
        err = "Empty or invalid UTF-8 URL";
        return false;
    }

    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        err = format_win32_error("WinHttpCrackUrl", GetLastError());
        return false;
    }

    if (uc.nScheme == INTERNET_SCHEME_HTTPS) {
        out.is_https = true;
    } else if (uc.nScheme == INTERNET_SCHEME_HTTP) {
        out.is_https = false;
    } else {
        err = "Unsupported URL scheme (only http:// and https:// are supported)";
        return false;
    }

    if (!uc.lpszHostName || uc.dwHostNameLength == 0) {
        err = "URL missing hostname";
        return false;
    }

    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.port = uc.nPort;
    out.path_and_query.clear();
    if (uc.lpszUrlPath && uc.dwUrlPathLength > 0) {
        out.path_and_query.append(uc.lpszUrlPath, uc.dwUrlPathLength);
    } else {
        out.path_and_query = L"/";
    }
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0) {
        out.path_and_query.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }
    return true;
}

WinHttpHandle open_session(int connect_timeout_ms, int send_timeout_ms, int receive_timeout_ms,
                           std::string& err) {
    WinHttpHandle session(WinHttpOpen(
        kUserAgent,
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0));
    if (!session) {
        session.reset(WinHttpOpen(
            kUserAgent,
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0));
    }
    if (!session) {
        err = format_win32_error("WinHttpOpen", GetLastError());
        return {};
    }

    WinHttpSetTimeouts(session.h, connect_timeout_ms, connect_timeout_ms,
                       send_timeout_ms, receive_timeout_ms);
    return session;
}

bool apply_request_headers(HINTERNET hRequest, const std::map<std::string, std::string>& headers,
                           std::string& err) {
    for (const auto& kv : headers) {
        std::wstring line = utf8_to_wide(kv.first + ": " + kv.second + "\r\n");
        if (!WinHttpAddRequestHeaders(
                hRequest,
                line.c_str(),
                static_cast<DWORD>(line.size()),
                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
            err = format_win32_error("WinHttpAddRequestHeaders", GetLastError());
            return false;
        }
    }
    return true;
}

int query_status_code(HINTERNET hRequest) {
    DWORD status = 0;
    DWORD size = sizeof(status);
    if (WinHttpQueryHeaders(
            hRequest,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status,
            &size,
            WINHTTP_NO_HEADER_INDEX)) {
        return static_cast<int>(status);
    }
    return 0;
}

std::map<std::string, std::string> query_response_headers(HINTERNET hRequest) {
    std::map<std::string, std::string> result;
    DWORD size = 0;
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                        WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || size == 0) {
        return result;
    }

    std::wstring raw(size / sizeof(wchar_t) + 1, L'\0');
    if (!WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                             WINHTTP_HEADER_NAME_BY_INDEX, raw.data(), &size,
                             WINHTTP_NO_HEADER_INDEX)) {
        return result;
    }

    std::string utf8 = wide_to_utf8(raw.c_str(), size / sizeof(wchar_t));
    size_t pos = 0;
    bool first_line = true;
    while (pos < utf8.size()) {
        size_t nl = utf8.find("\r\n", pos);
        std::string line = (nl == std::string::npos) ? utf8.substr(pos) : utf8.substr(pos, nl - pos);
        pos = (nl == std::string::npos) ? utf8.size() : (nl + 2);
        if (first_line) {
            first_line = false;
            continue;
        }
        if (line.empty()) {
            continue;
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        std::string key = to_lower_ascii(trim_ascii(line.substr(0, colon)));
        std::string val = trim_ascii(line.substr(colon + 1));
        if (!key.empty()) {
            result[key] = val;
        }
    }
    return result;
}

uint64_t parse_u64(const std::string& s) {
    if (s.empty()) {
        return 0;
    }
    try {
        return std::stoull(s);
    } catch (...) {
        return 0;
    }
}

uint64_t parse_content_range_total(const std::string& content_range) {
    // Format: "bytes 100-999/1000" or "bytes */1000"
    size_t slash = content_range.find('/');
    if (slash == std::string::npos || slash + 1 >= content_range.size()) {
        return 0;
    }
    std::string total_str = trim_ascii(content_range.substr(slash + 1));
    if (total_str == "*") {
        return 0;
    }
    return parse_u64(total_str);
}

HttpResponse execute_http_request(const wchar_t* method,
                                  const std::string& url,
                                  const std::string& body,
                                  const std::map<std::string, std::string>& headers,
                                  int timeout_ms) {
    HttpResponse resp{};

    ParsedUrl parsed{};
    if (!parse_url(url, parsed, resp.error)) {
        return resp;
    }

    WinHttpHandle session = open_session(timeout_ms, timeout_ms, timeout_ms, resp.error);
    if (!session) {
        return resp;
    }

    WinHttpHandle connect(WinHttpConnect(session.h, parsed.host.c_str(), parsed.port, 0));
    if (!connect) {
        resp.error = format_win32_error("WinHttpConnect", GetLastError());
        return resp;
    }

    DWORD req_flags = parsed.is_https ? WINHTTP_FLAG_SECURE : 0;
    WinHttpHandle request(WinHttpOpenRequest(
        connect.h,
        method,
        parsed.path_and_query.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        req_flags));
    if (!request) {
        resp.error = format_win32_error("WinHttpOpenRequest", GetLastError());
        return resp;
    }

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    if (!apply_request_headers(request.h, headers, resp.error)) {
        return resp;
    }

    LPVOID body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
    DWORD body_len = static_cast<DWORD>(body.size());
    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            body_ptr, body_len, body_len, 0)) {
        resp.error = format_win32_error("WinHttpSendRequest", GetLastError());
        return resp;
    }

    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        resp.error = format_win32_error("WinHttpReceiveResponse", GetLastError());
        return resp;
    }

    resp.status = query_status_code(request.h);
    resp.headers = query_response_headers(request.h);

    std::vector<char> chunk(64 * 1024);
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.h, &avail)) {
            resp.error = format_win32_error("WinHttpQueryDataAvailable", GetLastError());
            return resp;
        }
        if (avail == 0) {
            break;
        }
        if (avail > chunk.size()) {
            chunk.resize(std::min<DWORD>(avail, 256 * 1024));
        }
        DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(chunk.size()));
        DWORD read = 0;
        if (!WinHttpReadData(request.h, chunk.data(), to_read, &read)) {
            resp.error = format_win32_error("WinHttpReadData", GetLastError());
            return resp;
        }
        if (read == 0) {
            break;
        }
        resp.body.append(chunk.data(), read);
    }

    return resp;
}

struct Sha256Context {
    BCryptAlgHandle alg;
    BCryptHashHandle hash;
    std::vector<uint8_t> hash_obj;
    DWORD hash_len = 0;

    bool init() {
        if (BCryptOpenAlgorithmProvider(&alg.h, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
            return false;
        }
        DWORD obj_len = 0;
        DWORD cb = 0;
        if (BCryptGetProperty(alg.h, BCRYPT_OBJECT_LENGTH,
                              reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb, 0) < 0) {
            return false;
        }
        if (BCryptGetProperty(alg.h, BCRYPT_HASH_LENGTH,
                              reinterpret_cast<PUCHAR>(&hash_len), sizeof(hash_len), &cb, 0) < 0) {
            return false;
        }
        hash_obj.resize(obj_len);
        if (BCryptCreateHash(alg.h, &hash.h, hash_obj.data(), obj_len, nullptr, 0, 0) < 0) {
            return false;
        }
        return true;
    }

    bool update(const void* data, size_t len) {
        if (len == 0) {
            return true;
        }
        const auto* ptr = static_cast<const uint8_t*>(data);
        size_t remaining = len;
        while (remaining > 0) {
            ULONG step = static_cast<ULONG>(std::min<size_t>(remaining, 0x40000000ULL));
            if (BCryptHashData(hash.h, const_cast<PUCHAR>(ptr), step, 0) < 0) {
                return false;
            }
            ptr += step;
            remaining -= step;
        }
        return true;
    }

    std::string finish() {
        std::vector<uint8_t> digest(hash_len);
        if (BCryptFinishHash(hash.h, digest.data(), hash_len, 0) < 0) {
            return {};
        }
        return bytes_to_hex_lower(digest.data(), digest.size());
    }
};

bool download_file_once(const std::string& url,
                        const fs::path& dest,
                        const fs::path& part_path,
                        uint64_t existing_bytes,
                        const std::map<std::string, std::string>& headers,
                        ProgressFn on_progress,
                        bool& retry_from_zero,
                        std::string& err) {
    retry_from_zero = false;

    ParsedUrl parsed{};
    if (!parse_url(url, parsed, err)) {
        return false;
    }

    WinHttpHandle session = open_session(30000, 30000, 60000, err);
    if (!session) {
        return false;
    }

    WinHttpHandle connect(WinHttpConnect(session.h, parsed.host.c_str(), parsed.port, 0));
    if (!connect) {
        err = format_win32_error("WinHttpConnect", GetLastError());
        return false;
    }

    DWORD req_flags = parsed.is_https ? WINHTTP_FLAG_SECURE : 0;
    WinHttpHandle request(WinHttpOpenRequest(
        connect.h,
        L"GET",
        parsed.path_and_query.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        req_flags));
    if (!request) {
        err = format_win32_error("WinHttpOpenRequest", GetLastError());
        return false;
    }

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    std::map<std::string, std::string> req_headers = headers;
    if (existing_bytes > 0) {
        req_headers["Range"] = "bytes=" + std::to_string(existing_bytes) + "-";
    }
    if (!apply_request_headers(request.h, req_headers, err)) {
        return false;
    }

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        err = format_win32_error("WinHttpSendRequest", GetLastError());
        return false;
    }

    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        err = format_win32_error("WinHttpReceiveResponse", GetLastError());
        return false;
    }

    const int status = query_status_code(request.h);
    const auto resp_headers = query_response_headers(request.h);

    auto hdr_val = [&](const std::string& k) -> std::string {
        auto it = resp_headers.find(k);
        return (it != resp_headers.end()) ? it->second : std::string{};
    };

    if (status == 416 && existing_bytes > 0) {
        const uint64_t total_from_range = parse_content_range_total(hdr_val("content-range"));
        if (total_from_range > 0 && total_from_range == existing_bytes) {
            if (!MoveFileExW(part_path.c_str(), dest.c_str(),
                             MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                err = format_win32_error("MoveFileExW", GetLastError());
                return false;
            }
            if (on_progress) {
                on_progress(existing_bytes, existing_bytes, "done");
            }
            return true;
        }
        std::error_code ec;
        fs::remove(part_path, ec);
        retry_from_zero = true;
        return false;
    }

    bool resume_append = false;
    uint64_t downloaded = 0;
    uint64_t total = 0;
    const uint64_t content_len = parse_u64(hdr_val("content-length"));

    if (status == 206 && existing_bytes > 0) {
        resume_append = true;
        downloaded = existing_bytes;
        total = parse_content_range_total(hdr_val("content-range"));
        if (total == 0 && content_len > 0) {
            total = existing_bytes + content_len;
        }
    } else if (status == 200) {
        resume_append = false;
        downloaded = 0;
        total = content_len;
    } else {
        err = "HTTP " + std::to_string(status) + " while downloading " + url;
        return false;
    }

    std::ios::openmode mode = std::ios::out | std::ios::binary |
                              (resume_append ? std::ios::app : std::ios::trunc);
    std::ofstream ofs(part_path, mode);
    if (!ofs.is_open()) {
        err = "Failed to open partial file for writing: " + part_path.string();
        return false;
    }

    if (on_progress) {
        on_progress(downloaded, total, resume_append ? "resuming" : "downloading");
    }

    std::vector<char> buf(kDownloadChunkSize);
    auto last_report = std::chrono::steady_clock::now();

    for (;;) {
        DWORD bytes_read = 0;
        if (!WinHttpReadData(request.h, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read)) {
            err = format_win32_error("WinHttpReadData", GetLastError());
            ofs.close();
            return false;
        }
        if (bytes_read == 0) {
            break;
        }

        ofs.write(buf.data(), static_cast<std::streamsize>(bytes_read));
        if (!ofs.good()) {
            err = "Failed writing to partial file: " + part_path.string();
            ofs.close();
            return false;
        }

        downloaded += bytes_read;

        if (on_progress) {
            auto now = std::chrono::steady_clock::now();
            if (now - last_report >= std::chrono::milliseconds(200)) {
                on_progress(downloaded, total, "downloading");
                last_report = now;
            }
        }
    }

    ofs.flush();
    if (!ofs.good()) {
        err = "Failed flushing partial file: " + part_path.string();
        ofs.close();
        return false;
    }
    ofs.close();

    if (total > 0 && downloaded < total) {
        err = "Incomplete download: received " + std::to_string(downloaded) +
              " of " + std::to_string(total) + " bytes";
        return false;
    }

    if (!MoveFileExW(part_path.c_str(), dest.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = format_win32_error("MoveFileExW", GetLastError());
        return false;
    }

    if (on_progress) {
        on_progress(downloaded, total > 0 ? total : downloaded, "done");
    }
    return true;
}
#else
constexpr char kUserAgent[] = "MiniLlama/1.2.0-cpp";

// Pure C++20 RFC 6234 SHA-256 implementation (zero external crypto dependencies).
struct Sha256Context {
    static constexpr std::array<uint32_t, 64> kK = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };

    uint32_t state[8]{};
    uint8_t buffer[64]{};
    size_t buf_len = 0;
    uint64_t total_bytes = 0;

    static constexpr uint32_t rotr32(uint32_t x, unsigned n) noexcept {
        return (x >> n) | (x << (32u - n));
    }

    void process_block(const uint8_t block[64]) noexcept {
        uint32_t w[64];
        for (size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (size_t i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state[0];
        uint32_t b = state[1];
        uint32_t c = state[2];
        uint32_t d = state[3];
        uint32_t e = state[4];
        uint32_t f = state[5];
        uint32_t g = state[6];
        uint32_t h = state[7];

        for (size_t i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
            const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }

    bool init() noexcept {
        state[0] = 0x6a09e667u;
        state[1] = 0xbb67ae85u;
        state[2] = 0x3c6ef372u;
        state[3] = 0xa54ff53au;
        state[4] = 0x510e527fu;
        state[5] = 0x9b05688cu;
        state[6] = 0x1f83d9abu;
        state[7] = 0x5be0cd19u;
        buf_len = 0;
        total_bytes = 0;
        return true;
    }

    bool update(const void* data, size_t len) noexcept {
        if (len == 0) {
            return true;
        }
        const auto* ptr = static_cast<const uint8_t*>(data);
        total_bytes += static_cast<uint64_t>(len);

        if (buf_len > 0) {
            const size_t need = 64 - buf_len;
            const size_t take = std::min(len, need);
            std::memcpy(buffer + buf_len, ptr, take);
            buf_len += take;
            ptr += take;
            len -= take;
            if (buf_len == 64) {
                process_block(buffer);
                buf_len = 0;
            }
        }

        while (len >= 64) {
            process_block(ptr);
            ptr += 64;
            len -= 64;
        }

        if (len > 0) {
            std::memcpy(buffer, ptr, len);
            buf_len = len;
        }
        return true;
    }

    std::string finish() {
        const uint64_t total_bits = total_bytes * 8ULL;

        buffer[buf_len++] = 0x80u;
        if (buf_len > 56) {
            std::memset(buffer + buf_len, 0, 64 - buf_len);
            process_block(buffer);
            buf_len = 0;
        }
        std::memset(buffer + buf_len, 0, 56 - buf_len);
        for (int i = 0; i < 8; ++i) {
            buffer[56 + i] = static_cast<uint8_t>((total_bits >> (56 - i * 8)) & 0xFFu);
        }
        process_block(buffer);

        uint8_t digest[32];
        for (size_t i = 0; i < 8; ++i) {
            digest[i * 4]     = static_cast<uint8_t>((state[i] >> 24) & 0xFFu);
            digest[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xFFu);
            digest[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xFFu);
            digest[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xFFu);
        }
        return bytes_to_hex_lower(digest, sizeof(digest));
    }
};

struct TempFileGuard {
    std::string path;
    ~TempFileGuard() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove(path, ec);
        }
    }
};

struct CurlRunResult {
    int exit_code = -1;
    std::string stdout_data;
    std::string stderr_data;
    std::string exec_error;
};

CurlRunResult run_curl(const std::vector<std::string>& args,
                       const std::function<void()>& on_tick = nullptr) {
    CurlRunResult res{};
    int out_pipe[2]{-1, -1};
    int err_pipe[2]{-1, -1};

    if (::pipe(out_pipe) != 0) {
        res.exec_error = std::string("pipe(stdout) failed: ") + std::strerror(errno);
        return res;
    }
    if (::pipe(err_pipe) != 0) {
        res.exec_error = std::string("pipe(stderr) failed: ") + std::strerror(errno);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return res;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        res.exec_error = std::string("fork() failed: ") + std::strerror(errno);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        return res;
    }

    if (pid == 0) {
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) {
            argv.push_back(const_cast<char*>(a.c_str()));
        }
        argv.push_back(nullptr);

        ::execvp("curl", argv.data());
        _exit(127);
    }

    ::close(out_pipe[1]);
    ::close(err_pipe[1]);

    int out_fd = out_pipe[0];
    int err_fd = err_pipe[0];
    char buf[16384];

    while (out_fd >= 0 || err_fd >= 0) {
        struct pollfd fds[2]{};
        nfds_t nfds = 0;
        int out_idx = -1;
        int err_idx = -1;

        if (out_fd >= 0) {
            out_idx = static_cast<int>(nfds);
            fds[nfds].fd = out_fd;
            fds[nfds].events = POLLIN;
            ++nfds;
        }
        if (err_fd >= 0) {
            err_idx = static_cast<int>(nfds);
            fds[nfds].fd = err_fd;
            fds[nfds].events = POLLIN;
            ++nfds;
        }

        int rc = ::poll(fds, nfds, on_tick ? 200 : -1);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (out_idx >= 0 && (fds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = ::read(out_fd, buf, sizeof(buf));
            if (n > 0) {
                res.stdout_data.append(buf, static_cast<size_t>(n));
            } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                ::close(out_fd);
                out_fd = -1;
            }
        }

        if (err_idx >= 0 && (fds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = ::read(err_fd, buf, sizeof(buf));
            if (n > 0) {
                res.stderr_data.append(buf, static_cast<size_t>(n));
            } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                ::close(err_fd);
                err_fd = -1;
            }
        }

        if (on_tick) {
            on_tick();
        }
    }

    if (out_fd >= 0) {
        ::close(out_fd);
    }
    if (err_fd >= 0) {
        ::close(err_fd);
    }

    int wstatus = 0;
    while (::waitpid(pid, &wstatus, 0) < 0) {
        if (errno != EINTR) {
            break;
        }
    }

    if (WIFEXITED(wstatus)) {
        res.exit_code = WEXITSTATUS(wstatus);
    } else if (WIFSIGNALED(wstatus)) {
        res.exit_code = 128 + WTERMSIG(wstatus);
    }
    return res;
}

int split_curl_status(std::string& output) {
    if (output.empty()) {
        return 0;
    }
    size_t pos = output.rfind('\n');
    std::string code_str;
    if (pos != std::string::npos) {
        code_str = trim_ascii(output.substr(pos + 1));
        output.erase(pos);
    } else {
        code_str = trim_ascii(output);
        if (code_str.size() == 3 &&
            std::isdigit(static_cast<unsigned char>(code_str[0])) &&
            std::isdigit(static_cast<unsigned char>(code_str[1])) &&
            std::isdigit(static_cast<unsigned char>(code_str[2]))) {
            output.clear();
        } else {
            return 0;
        }
    }
    if (code_str.empty()) {
        return 0;
    }
    try {
        return std::stoi(code_str);
    } catch (...) {
        return 0;
    }
}

HttpResponse execute_curl_http(const std::string& method,
                               const std::string& url,
                               const std::string& body,
                               const std::map<std::string, std::string>& headers,
                               int timeout_ms) {
    HttpResponse resp{};
    TempFileGuard tmp_body{};

    const int timeout_sec = std::max(1, (timeout_ms + 999) / 1000);
    std::vector<std::string> args = {
        "curl",
        "-sS",
        "-L",
        "-A", kUserAgent,
        "--max-time", std::to_string(timeout_sec)
    };

    if (method == "POST") {
        args.push_back("-X");
        args.push_back("POST");
        bool has_ct = false;
        for (const auto& kv : headers) {
            if (to_lower_ascii(kv.first) == "content-type") {
                has_ct = true;
                break;
            }
        }
        if (!has_ct) {
            args.push_back("-H");
            args.push_back("Content-Type: application/json");
        }
    }

    for (const auto& kv : headers) {
        args.push_back("-H");
        args.push_back(kv.first + ": " + kv.second);
    }

    if (!body.empty()) {
        if (body.size() <= 65536) {
            args.push_back("--data-raw");
            args.push_back(body);
        } else {
            std::string tmpl = "/tmp/minillama_post_XXXXXX";
            std::vector<char> path_buf(tmpl.begin(), tmpl.end());
            path_buf.push_back('\0');
            int fd = ::mkstemp(path_buf.data());
            if (fd < 0) {
                resp.error = std::string("mkstemp failed: ") + std::strerror(errno);
                return resp;
            }
            tmp_body.path.assign(path_buf.data());
            const char* p = body.data();
            size_t rem = body.size();
            while (rem > 0) {
                ssize_t w = ::write(fd, p, rem);
                if (w < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    ::close(fd);
                    resp.error = std::string("Failed writing POST body temp file: ") + std::strerror(errno);
                    return resp;
                }
                p += w;
                rem -= static_cast<size_t>(w);
            }
            ::close(fd);
            args.push_back("--data-binary");
            args.push_back("@" + tmp_body.path);
        }
    }

    args.push_back("-w");
    args.push_back("\n%{http_code}");
    args.push_back("--");
    args.push_back(url);

    CurlRunResult run = run_curl(args);
    if (!run.exec_error.empty()) {
        resp.error = run.exec_error;
        return resp;
    }

    resp.status = split_curl_status(run.stdout_data);
    resp.body = std::move(run.stdout_data);

    if (run.exit_code != 0) {
        std::string err = trim_ascii(run.stderr_data);
        if (err.empty()) {
            err = (run.exit_code == 127)
                      ? "curl executable not found in PATH"
                      : ("curl exited with code " + std::to_string(run.exit_code));
        }
        resp.error = err;
    } else if (resp.status == 0) {
        std::string err = trim_ascii(run.stderr_data);
        resp.error = err.empty() ? "curl returned HTTP status 0" : err;
    }
    return resp;
}

bool download_file_posix_once(const std::string& url,
                              const fs::path& dest,
                              const fs::path& part_path,
                              uint64_t existing_bytes,
                              bool use_resume,
                              const std::map<std::string, std::string>& headers,
                              ProgressFn on_progress,
                              bool& retry_from_zero,
                              std::string& err) {
    retry_from_zero = false;

    std::vector<std::string> args = {
        "curl",
        "-sS",
        "-L",
        "-A", kUserAgent,
        "--connect-timeout", "30"
    };

    if (use_resume) {
        args.push_back("-C");
        args.push_back("-");
    }

    for (const auto& kv : headers) {
        args.push_back("-H");
        args.push_back(kv.first + ": " + kv.second);
    }

    args.push_back("-o");
    args.push_back(part_path.string());
    args.push_back("-w");
    args.push_back("\n%{http_code}");
    args.push_back("--");
    args.push_back(url);

    if (on_progress) {
        on_progress(existing_bytes, 0, (use_resume && existing_bytes > 0) ? "resuming" : "downloading");
    }

    auto last_report = std::chrono::steady_clock::now();
    std::function<void()> tick_cb;
    if (on_progress) {
        tick_cb = [&]() {
            auto now = std::chrono::steady_clock::now();
            if (now - last_report >= std::chrono::milliseconds(200)) {
                std::error_code ec;
                uint64_t cur = fs::is_regular_file(part_path, ec) ? fs::file_size(part_path, ec) : 0;
                if (ec) {
                    cur = 0;
                }
                on_progress(cur, 0, "downloading");
                last_report = now;
            }
        };
    }

    CurlRunResult run = run_curl(args, tick_cb);
    if (!run.exec_error.empty()) {
        err = run.exec_error;
        return false;
    }

    const int status = split_curl_status(run.stdout_data);

    if (use_resume && existing_bytes > 0 && (status == 416 || run.exit_code == 33)) {
        std::error_code ec;
        fs::remove(part_path, ec);
        retry_from_zero = true;
        return false;
    }

    if (run.exit_code != 0) {
        std::string stderr_msg = trim_ascii(run.stderr_data);
        if (!stderr_msg.empty()) {
            err = stderr_msg;
        } else if (run.exit_code == 127) {
            err = "curl executable not found in PATH";
        } else {
            err = "curl download failed (exit code " + std::to_string(run.exit_code) + ")";
        }
        return false;
    }

    if (status < 200 || status >= 300) {
        err = "HTTP " + std::to_string(status) + " while downloading " + url;
        return false;
    }

    std::error_code ec;
    fs::rename(part_path, dest, ec);
    if (ec) {
        err = "Failed to rename partial file into place: " + ec.message();
        return false;
    }

    uint64_t final_size = fs::file_size(dest, ec);
    if (ec) {
        final_size = 0;
    }
    if (on_progress) {
        on_progress(final_size, final_size, "done");
    }
    return true;
}
#endif

} // namespace

HttpResponse http_get(const std::string& url,
                      const std::map<std::string, std::string>& headers,
                      int timeout_ms) {
#ifdef _WIN32
    return execute_http_request(L"GET", url, {}, headers, timeout_ms);
#else
    return execute_curl_http("GET", url, {}, headers, timeout_ms);
#endif
}

HttpResponse http_post_json(const std::string& url,
                            const json& payload,
                            const std::map<std::string, std::string>& headers,
                            int timeout_ms) {
    std::map<std::string, std::string> merged = headers;
    bool has_content_type = false;
    for (const auto& kv : merged) {
        if (to_lower_ascii(kv.first) == "content-type") {
            has_content_type = true;
            break;
        }
    }
    if (!has_content_type) {
        merged["Content-Type"] = "application/json";
    }
#ifdef _WIN32
    return execute_http_request(L"POST", url, payload.dump(), merged, timeout_ms);
#else
    return execute_curl_http("POST", url, payload.dump(), merged, timeout_ms);
#endif
}

bool download_file(const std::string& url,
                   const fs::path& dest,
                   const std::map<std::string, std::string>& headers,
                   ProgressFn on_progress,
                   std::string* error_out) {
    std::string err;
    std::error_code ec;
    if (!dest.parent_path().empty()) {
        fs::create_directories(dest.parent_path(), ec);
        if (ec) {
            err = "Failed to create destination directory: " + ec.message();
            if (error_out) {
                *error_out = err;
            }
            return false;
        }
    }

    fs::path part_path = dest;
    part_path += ".part";

    uint64_t existing_bytes = 0;
    ec.clear();
    if (fs::is_regular_file(part_path, ec)) {
        existing_bytes = fs::file_size(part_path, ec);
        if (ec) {
            existing_bytes = 0;
        }
    }

    bool retry_from_zero = false;
#ifdef _WIN32
    if (download_file_once(url, dest, part_path, existing_bytes, headers,
                           on_progress, retry_from_zero, err)) {
        return true;
    }

    if (retry_from_zero) {
        err.clear();
        bool dummy_retry = false;
        if (download_file_once(url, dest, part_path, 0, headers,
                               on_progress, dummy_retry, err)) {
            return true;
        }
    }
#else
    if (download_file_posix_once(url, dest, part_path, existing_bytes, true, headers,
                                 on_progress, retry_from_zero, err)) {
        return true;
    }

    if (retry_from_zero) {
        err.clear();
        bool dummy_retry = false;
        if (download_file_posix_once(url, dest, part_path, 0, false, headers,
                                     on_progress, dummy_retry, err)) {
            return true;
        }
    }
#endif

    if (error_out) {
        *error_out = err;
    }
    return false;
}

std::string sha256_bytes(const void* data, size_t len) {
    Sha256Context ctx{};
    if (!ctx.init()) {
        return {};
    }
    if (data != nullptr && len > 0) {
        if (!ctx.update(data, len)) {
            return {};
        }
    }
    return ctx.finish();
}

std::string sha256_file(const fs::path& path) {
    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }

    Sha256Context ctx{};
    if (!ctx.init()) {
        return {};
    }

    std::vector<char> buf(kHashChunkSize);
    while (ifs.good()) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        std::streamsize got = ifs.gcount();
        if (got > 0) {
            if (!ctx.update(buf.data(), static_cast<size_t>(got))) {
                return {};
            }
        }
    }
    if (!ifs.eof() && ifs.fail()) {
        return {};
    }
    return ctx.finish();
}

std::string url_encode(const std::string& value) {
    static constexpr char kHexUpper[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHexUpper[(c >> 4) & 0x0F]);
            out.push_back(kHexUpper[c & 0x0F]);
        }
    }
    return out;
}

std::string random_hex(size_t num_bytes) {
    if (num_bytes == 0) {
        return {};
    }
    std::vector<uint8_t> buf(num_bytes);
#ifdef _WIN32
    NTSTATUS status = BCryptGenRandom(
        nullptr,
        buf.data(),
        static_cast<ULONG>(buf.size()),
        BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) {
        return {};
    }
#else
    std::ifstream ifs("/dev/urandom", std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        return {};
    }
    ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
    if (static_cast<size_t>(ifs.gcount()) != buf.size()) {
        return {};
    }
#endif
    return bytes_to_hex_lower(buf.data(), buf.size());
}

} // namespace minillama::net
