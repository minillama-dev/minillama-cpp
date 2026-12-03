#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <ctime>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "minillama/lan.hpp"
#include "minillama/comfy.hpp"
#include "minillama/config.hpp"
#include "minillama/models.hpp"
#include "minillama/net.hpp"
#include "minillama/sd_convert.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace minillama::lan {

namespace {

std::mutex g_token_mutex;
std::mutex g_crash_mutex;
std::mutex g_apk_sha_mutex;

struct ApkShaCache {
    std::string path;
    uint64_t size = 0;
    int64_t mtime = 0;
    std::string sha256;
};
ApkShaCache g_apk_sha_cache;

std::string path_to_utf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

#ifdef _WIN32
std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), len - 1, nullptr, nullptr);
    return out;
}
#endif

std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string to_upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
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

bool is_virtual_adapter_name(const std::string& name_lower) {
    static const char* kVirtualTokens[] = {
        "vethernet", "hyper-v", "vmware", "virtualbox", "wsl",
        "loopback", "tailscale", "zerotier", "nordlynx", "wireguard",
        "tap-windows", "openvpn", "docker", "bridge"
    };
    for (const char* tok : kVirtualTokens) {
        if (name_lower.find(tok) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string json_str(const json& obj, const std::string& key, const std::string& fallback = "") {
    if (!obj.is_object() || !obj.contains(key)) return fallback;
    const auto& v = obj[key];
    if (v.is_string()) return v.get<std::string>();
    if (v.is_null()) return fallback;
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
    if (v.is_number_float()) return std::to_string(v.get<double>());
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    return fallback;
}

std::string truncate_head(const std::string& s, size_t max_len) {
    if (s.size() <= max_len) return s;
    return s.substr(0, max_len);
}

std::string truncate_tail(const std::string& s, size_t max_len) {
    if (s.size() <= max_len) return s;
    return s.substr(s.size() - max_len);
}

std::string current_local_iso() {
#ifdef _WIN32
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
                  static_cast<unsigned>(st.wYear),
                  static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay),
                  static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute),
                  static_cast<unsigned>(st.wSecond));
    return std::string(buf);
#else
    std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
    ::localtime_r(&now, &tm_buf);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  tm_buf.tm_year + 1900,
                  tm_buf.tm_mon + 1,
                  tm_buf.tm_mday,
                  tm_buf.tm_hour,
                  tm_buf.tm_min,
                  tm_buf.tm_sec);
    return std::string(buf);
#endif
}

std::pair<int, std::string> read_gradle_default_apk_version() {
    int vc = 2;
    std::string vn = "1.1.0";
    fs::path gradle_file = config::repo_root_dir() / "mobile" / "android" / "app" / "build.gradle.kts";
    std::error_code ec;
    if (!fs::is_regular_file(gradle_file, ec)) {
        return {vc, vn};
    }
    std::ifstream ifs(gradle_file);
    if (!ifs) {
        return {vc, vn};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string txt = oss.str();

    try {
        std::smatch m;
        std::regex re_vc1(R"(minillamaVersionCode[^?]*\?:\s*(\d+))");
        std::regex re_vc2(R"(\bversionCode\s*=\s*(\d+))");
        if (std::regex_search(txt, m, re_vc1) || std::regex_search(txt, m, re_vc2)) {
            vc = std::stoi(m[1].str());
        }
        std::regex re_vn1(R"RE(minillamaVersionName[^?]*\?:\s*"([^"]+)")RE");
        std::regex re_vn2(R"RE(\bversionName\s*=\s*"([^"]+)")RE");
        if (std::regex_search(txt, m, re_vn1) || std::regex_search(txt, m, re_vn2)) {
            vn = m[1].str();
        }
    } catch (...) {
    }
    return {vc, vn};
}

std::string cached_apk_sha256(const fs::path& apk, uint64_t size_bytes) {
    std::error_code ec;
    int64_t mtime = 0;
    auto ft = fs::last_write_time(apk, ec);
    if (!ec) {
        mtime = static_cast<int64_t>(ft.time_since_epoch().count());
    }
    std::string p_str = path_to_utf8(apk);
    {
        std::lock_guard<std::mutex> lk(g_apk_sha_mutex);
        if (g_apk_sha_cache.path == p_str &&
            g_apk_sha_cache.size == size_bytes &&
            g_apk_sha_cache.mtime == mtime &&
            !g_apk_sha_cache.sha256.empty()) {
            return g_apk_sha_cache.sha256;
        }
    }
    std::string digest = net::sha256_file(apk);
    if (!digest.empty()) {
        std::lock_guard<std::mutex> lk(g_apk_sha_mutex);
        g_apk_sha_cache = ApkShaCache{p_str, size_bytes, mtime, digest};
    }
    return digest;
}

std::string format_android_crash_text(const json& entry) {
    std::ostringstream oss;
    oss << "=== Android Phone Report (" << json_str(entry, "received_iso") << ") ===\n";
    oss << "Trigger: " << json_str(entry, "trigger", "unknown")
        << " | Device: " << json_str(entry, "device", "?")
        << " | Android " << json_str(entry, "release", "?")
        << " (API " << json_str(entry, "sdk_int", "?") << ")"
        << " | ABI: " << json_str(entry, "abi", "?") << "\n";
    oss << "RAM: " << json_str(entry, "avail_ram_mb", "?")
        << " MB free / " << json_str(entry, "total_ram_mb", "?") << " MB total\n";

    std::string err = json_str(entry, "error");
    if (!err.empty()) {
        oss << "Error: " << err << "\n";
    }

    if (entry.contains("pending_crash") && entry["pending_crash"].is_object()) {
        const auto& pc = entry["pending_crash"];
        oss << "\n--- Uncaught Exception (thread=" << json_str(pc, "thread", "?") << ") ---\n";
        oss << json_str(pc, "exception") << ": " << json_str(pc, "message") << "\n";
        std::string st = json_str(pc, "stacktrace");
        if (!st.empty()) {
            oss << st;
            if (st.back() != '\n') oss << "\n";
        }
    }

    if (entry.contains("exit_reasons") && entry["exit_reasons"].is_array() && !entry["exit_reasons"].empty()) {
        oss << "\n--- Historical Process Exits (Android OS) ---\n";
        size_t count = 0;
        for (const auto& ex : entry["exit_reasons"]) {
            if (!ex.is_object()) continue;
            if (++count > 6) break;
            oss << "ts=" << json_str(ex, "timestamp")
                << " reason=" << json_str(ex, "reason_name")
                << " status=" << json_str(ex, "status")
                << " pss=" << json_str(ex, "pss_kb") << "KB"
                << " rss=" << json_str(ex, "rss_kb") << "KB"
                << " desc=" << json_str(ex, "description") << "\n";
            std::string tr = json_str(ex, "trace");
            if (!tr.empty()) {
                oss << tr;
                if (tr.back() != '\n') oss << "\n";
            }
        }
    }

    std::string diag = json_str(entry, "diag_log");
    if (!diag.empty()) {
        oss << "\n--- App Inference Breadcrumbs ---\n" << diag;
        if (diag.back() != '\n') oss << "\n";
    }

    std::string logcat = json_str(entry, "app_logcat");
    if (!logcat.empty()) {
        oss << "\n--- App Logcat Tail ---\n" << logcat;
        if (logcat.back() != '\n') oss << "\n";
    }

    return oss.str();
}

bool is_phone_supported_sd_family(const std::string& fam_lower) {
    return fam_lower == "sd10" || fam_lower == "sd15" ||
           fam_lower == "sdxl" || fam_lower == "illustrious";
}

bool is_sd_transfer_ext(const std::string& ext_lower) {
    return ext_lower == ".safetensors" || ext_lower == ".ckpt" || ext_lower == ".gguf";
}

} // namespace

std::vector<std::string> detect_lan_ips() {
#ifdef _WIN32
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG buf_len = 16384;
    std::vector<uint8_t> buffer(buf_len);

    ULONG ret = GetAdaptersAddresses(
        AF_INET, flags, nullptr,
        reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &buf_len);
    if (ret == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(buf_len);
        ret = GetAdaptersAddresses(
            AF_INET, flags, nullptr,
            reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data()), &buf_len);
    }
    if (ret != NO_ERROR) {
        return {};
    }

    struct IpCandidate {
        int priority = 100;
        std::string ip;
    };
    std::vector<IpCandidate> candidates;
    std::set<std::string> seen;

    for (PIP_ADAPTER_ADDRESSES adapter = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buffer.data());
         adapter != nullptr;
         adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }

        std::string desc = to_lower(wide_to_utf8(adapter->Description));
        std::string friendly = to_lower(wide_to_utf8(adapter->FriendlyName));
        bool is_virtual = is_virtual_adapter_name(desc) || is_virtual_adapter_name(friendly);

        for (PIP_ADAPTER_UNICAST_ADDRESS ua = adapter->FirstUnicastAddress;
             ua != nullptr;
             ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) {
                continue;
            }
            const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
            uint32_t ipv4 = ntohl(sin->sin_addr.s_addr);
            uint8_t b0 = static_cast<uint8_t>((ipv4 >> 24) & 0xFFu);
            uint8_t b1 = static_cast<uint8_t>((ipv4 >> 16) & 0xFFu);

            // Skip unspecified (0.x), loopback (127.x), and APIPA link-local (169.254.x)
            if (b0 == 0 || b0 == 127 || (b0 == 169 && b1 == 254)) {
                continue;
            }

            char ip_buf[INET_ADDRSTRLEN] = {};
            if (!inet_ntop(AF_INET, const_cast<in_addr*>(&sin->sin_addr), ip_buf, sizeof(ip_buf))) {
                continue;
            }
            std::string ip_str(ip_buf);
            if (!seen.insert(ip_str).second) {
                continue;
            }

            int prio = 3;
            if (b0 == 192 && b1 == 168) {
                prio = 0;
            } else if (b0 == 10) {
                prio = 1;
            } else if (b0 == 172 && b1 >= 16 && b1 <= 31) {
                prio = 2;
            }
            if (is_virtual) {
                prio += 10;
            }
            candidates.push_back({prio, std::move(ip_str)});
        }
    }

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const IpCandidate& a, const IpCandidate& b) {
                         return a.priority < b.priority;
                     });

    std::vector<std::string> ips;
    ips.reserve(candidates.size());
    for (auto& c : candidates) {
        ips.push_back(std::move(c.ip));
    }
    return ips;
#else
    struct ifaddrs* ifaddr = nullptr;
    if (::getifaddrs(&ifaddr) != 0 || !ifaddr) {
        return {};
    }

    struct IpCandidate {
        int priority = 100;
        std::string ip;
    };
    std::vector<IpCandidate> candidates;
    std::set<std::string> seen;

    for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        if ((ifa->ifa_flags & IFF_UP) == 0) {
            continue;
        }
        if ((ifa->ifa_flags & IFF_LOOPBACK) != 0) {
            continue;
        }

        const auto* sin = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
        uint32_t ipv4 = ntohl(sin->sin_addr.s_addr);
        uint8_t b0 = static_cast<uint8_t>((ipv4 >> 24) & 0xFFu);
        uint8_t b1 = static_cast<uint8_t>((ipv4 >> 16) & 0xFFu);

        // Skip unspecified (0.x), loopback (127.x), and APIPA link-local (169.254.x)
        if (b0 == 0 || b0 == 127 || (b0 == 169 && b1 == 254)) {
            continue;
        }

        char ip_buf[INET_ADDRSTRLEN] = {};
        if (!::inet_ntop(AF_INET, &sin->sin_addr, ip_buf, sizeof(ip_buf))) {
            continue;
        }
        std::string ip_str(ip_buf);
        if (!seen.insert(ip_str).second) {
            continue;
        }

        std::string if_name = ifa->ifa_name ? to_lower(ifa->ifa_name) : std::string();
        bool is_virtual = is_virtual_adapter_name(if_name) ||
                          if_name.rfind("veth", 0) == 0 ||
                          if_name.rfind("br-", 0) == 0 ||
                          if_name.rfind("virbr", 0) == 0 ||
                          if_name.rfind("vmnet", 0) == 0 ||
                          if_name.rfind("vboxnet", 0) == 0 ||
                          if_name.rfind("utun", 0) == 0 ||
                          if_name.rfind("tun", 0) == 0 ||
                          if_name.rfind("tap", 0) == 0 ||
                          if_name.rfind("wg", 0) == 0 ||
                          if_name.rfind("awdl", 0) == 0 ||
                          if_name.rfind("llw", 0) == 0 ||
                          if_name.rfind("podman", 0) == 0 ||
                          if_name.rfind("cni", 0) == 0;

        int prio = 3;
        if (b0 == 192 && b1 == 168) {
            prio = 0;
        } else if (b0 == 10) {
            prio = 1;
        } else if (b0 == 172 && b1 >= 16 && b1 <= 31) {
            prio = 2;
        }
        if (is_virtual) {
            prio += 10;
        }
        candidates.push_back({prio, std::move(ip_str)});
    }

    ::freeifaddrs(ifaddr);

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const IpCandidate& a, const IpCandidate& b) {
                         return a.priority < b.priority;
                     });

    std::vector<std::string> ips;
    ips.reserve(candidates.size());
    for (auto& c : candidates) {
        ips.push_back(std::move(c.ip));
    }
    return ips;
#endif
}

std::string get_or_create_pair_token() {
    std::lock_guard<std::mutex> lk(g_token_mutex);
    json cfg = config::load_config();
    std::string tok = trim(config::get_string(cfg, "lan_pair_token"));
    if (tok.empty()) {
        tok = net::random_hex(16);
        cfg["lan_pair_token"] = tok;
        config::save_config(cfg);
    }
    return tok;
}

json lan_info_json(int http_port) {
    auto ips = detect_lan_ips();
    std::string tok = get_or_create_pair_token();
    json urls = json::array();
    for (const auto& ip : ips) {
        urls.push_back("http://" + ip + ":" + std::to_string(http_port) + "/");
    }
    return json{
        {"ips", ips},
        {"port", http_port},
        {"pair_token", tok},
        {"urls", urls},
    };
}

fs::path find_android_apk() {
    std::error_code ec;
    const std::vector<fs::path> candidates = {
        config::repo_root_dir() / "mobile" / "android" / "app" / "build" / "outputs" / "apk" / "release" / "app-release.apk",
        config::repo_root_dir() / "mobile" / "android" / "app" / "build" / "outputs" / "apk" / "debug" / "app-debug.apk",
        config::data_dir() / "MiniLlama.apk",
    };
    for (const auto& p : candidates) {
        if (!p.empty() && fs::is_regular_file(p, ec)) {
            return p;
        }
    }
    return {};
}

json apk_version_info_json() {
    auto [def_vc, def_vn] = read_gradle_default_apk_version();
    fs::path apk = find_android_apk();
    std::error_code ec;

    if (apk.empty() || !fs::is_regular_file(apk, ec)) {
        return json{
            {"built", false},
            {"version_code", def_vc},
            {"version_name", def_vn},
            {"sha256", ""},
            {"size_bytes", 0},
            {"size_mb", 0.0},
            {"filename", "MiniLlama.apk"},
            {"download_url", "/api/android/minillama.apk"},
        };
    }

    uint64_t size_bytes = fs::file_size(apk, ec);
    if (ec) size_bytes = 0;
    double size_mb = std::round((static_cast<double>(size_bytes) / (1024.0 * 1024.0)) * 100.0) / 100.0;
    std::string sha = cached_apk_sha256(apk, size_bytes);

    int vc = def_vc;
    std::string vn = def_vn;
    fs::path meta_file = apk.parent_path() / "apk-meta.json";
    if (fs::is_regular_file(meta_file, ec)) {
        std::ifstream ifs(meta_file);
        if (ifs) {
            json meta = json::parse(ifs, nullptr, false);
            if (meta.is_object()) {
                int mvc = meta.value("version_code", 0);
                if (mvc > 0) vc = mvc;
                std::string mvn = trim(json_str(meta, "version_name"));
                if (!mvn.empty()) vn = mvn;
            }
        }
    }

    return json{
        {"built", true},
        {"version_code", vc},
        {"version_name", vn},
        {"sha256", sha},
        {"size_bytes", size_bytes},
        {"size_mb", size_mb},
        {"filename", "MiniLlama.apk"},
        {"download_url", "/api/android/minillama.apk"},
    };
}

bool save_android_crash_report(const json& report, std::string* saved_path_out) {
    std::lock_guard<std::mutex> lk(g_crash_mutex);
    std::error_code ec;
    fs::path logs_dir = config::logs_dir();
    fs::create_directories(logs_dir, ec);
    if (ec) {
        return false;
    }

    fs::path jsonl_path = logs_dir / "android-crashes.jsonl";
    fs::path last_txt_path = logs_dir / "android-last-crash.txt";

    double now_ts = std::chrono::duration<double>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();

    json entry = json::object();
    entry["received_at"] = now_ts;
    entry["received_iso"] = current_local_iso();
    entry["trigger"] = truncate_head(json_str(report, "trigger", "unknown"), 64);
    entry["device"] = truncate_head(json_str(report, "device"), 128);
    entry["sdk_int"] = (report.is_object() && report.contains("sdk_int")) ? report["sdk_int"] : json(nullptr);
    entry["release"] = truncate_head(json_str(report, "release"), 32);
    entry["abi"] = truncate_head(json_str(report, "abi"), 32);
    entry["total_ram_mb"] = (report.is_object() && report.contains("total_ram_mb")) ? report["total_ram_mb"] : json(nullptr);
    entry["avail_ram_mb"] = (report.is_object() && report.contains("avail_ram_mb")) ? report["avail_ram_mb"] : json(nullptr);
    entry["error"] = truncate_head(json_str(report, "error"), 4096);
    entry["pending_crash"] = (report.is_object() && report.contains("pending_crash") && report["pending_crash"].is_object())
                                 ? report["pending_crash"]
                                 : json(nullptr);
    entry["exit_reasons"] = (report.is_object() && report.contains("exit_reasons") && report["exit_reasons"].is_array())
                                ? report["exit_reasons"]
                                : json::array();
    entry["diag_log"] = truncate_tail(json_str(report, "diag_log"), 65536);
    entry["app_logcat"] = truncate_tail(json_str(report, "app_logcat"), 65536);
    entry["models_manifest"] = truncate_head(json_str(report, "models_manifest"), 16384);

    std::vector<std::string> existing_lines;
    if (fs::is_regular_file(jsonl_path, ec)) {
        std::ifstream ifs(jsonl_path);
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!trim(line).empty()) {
                existing_lines.push_back(std::move(line));
            }
        }
    }

    existing_lines.push_back(entry.dump(-1, ' ', false, json::error_handler_t::replace));
    if (existing_lines.size() > 50) {
        existing_lines.erase(existing_lines.begin(),
                             existing_lines.begin() + static_cast<std::ptrdiff_t>(existing_lines.size() - 50));
    }

    {
        std::ofstream ofs(jsonl_path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        for (const auto& ln : existing_lines) {
            ofs << ln << "\n";
        }
    }

    std::string formatted = format_android_crash_text(entry);
    {
        std::ofstream ofs(last_txt_path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        ofs << formatted;
    }

    if (saved_path_out) {
        *saved_path_out = path_to_utf8(last_txt_path);
    }
    config::log_warn("lan", "Received Android phone report (" + entry["trigger"].get<std::string>() +
                            ") from " + entry["device"].get<std::string>() +
                            " -> " + path_to_utf8(last_txt_path));
    return true;
}

json list_android_crash_reports_json(int limit) {
    std::lock_guard<std::mutex> lk(g_crash_mutex);
    fs::path logs_dir = config::logs_dir();
    fs::path jsonl_path = logs_dir / "android-crashes.jsonl";
    fs::path last_txt_path = logs_dir / "android-last-crash.txt";
    std::error_code ec;

    std::vector<json> all_items;
    if (fs::is_regular_file(jsonl_path, ec)) {
        std::ifstream ifs(jsonl_path);
        std::string line;
        while (std::getline(ifs, line)) {
            std::string t = trim(line);
            if (t.empty()) continue;
            json parsed = json::parse(t, nullptr, false);
            if (parsed.is_object()) {
                all_items.push_back(std::move(parsed));
            }
        }
    }

    int eff_limit = std::max(1, limit);
    json reports = json::array();
    size_t start = all_items.size() > static_cast<size_t>(eff_limit)
                       ? all_items.size() - static_cast<size_t>(eff_limit)
                       : 0;
    for (size_t i = all_items.size(); i > start; --i) {
        reports.push_back(all_items[i - 1]);
    }

    std::string last_text;
    if (fs::is_regular_file(last_txt_path, ec)) {
        std::ifstream ifs(last_txt_path, std::ios::binary);
        std::ostringstream oss;
        oss << ifs.rdbuf();
        last_text = oss.str();
    }

    return json{
        {"count", reports.size()},
        {"reports", reports},
        {"last_text", last_text},
        {"last_crash_text", last_text},
        {"last_crash_path", path_to_utf8(last_txt_path)},
        {"jsonl_path", path_to_utf8(jsonl_path)},
    };
}

namespace {

std::mutex g_pair_mutex;
std::string g_pair_code;
double g_pair_expires_at = 0.0;
std::vector<double> g_pair_failures;

double now_unix_seconds() {
    return std::chrono::duration<double>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string detect_mdns_hostname() {
#ifdef _WIN32
    wchar_t buf[256] = {};
    DWORD sz = 255;
    if (GetComputerNameExW(ComputerNameDnsHostname, buf, &sz) && sz > 0) {
        std::string h = trim(wide_to_utf8(buf));
        if (!h.empty()) {
            if (to_lower(h).rfind(".local") == h.size() - 6 && h.size() > 6) return h;
            return h + ".local";
        }
    }
#else
    char buf[256] = {};
    if (::gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0') {
        std::string h = trim(buf);
        if (!h.empty()) {
            if (to_lower(h).rfind(".local") == h.size() - 6 && h.size() > 6) return h;
            return h + ".local";
        }
    }
#endif
    return "minillama.local";
}

std::string ensure_lan_token(bool rotate) {
    std::lock_guard<std::mutex> lk(g_token_mutex);
    json cfg = config::load_config();
    std::string tok = trim(config::get_string(cfg, "lan_token"));
    if (tok.empty()) {
        tok = trim(config::get_string(cfg, "lan_pair_token"));
    }
    double now = now_unix_seconds();
    std::string rot = to_lower(trim(config::get_string(cfg, "lan_token_rotation", "daily")));
    if (rot != "manual") rot = "daily";
    double created = cfg.value("lan_token_created", 0.0);
    bool expired = (rot == "daily" && created > 0.0 && (now - created) >= 86400.0);
    if (rotate || tok.empty() || expired) {
        tok = net::random_hex(24);
        cfg["lan_token"] = tok;
        cfg["lan_pair_token"] = tok;
        cfg["lan_token_created"] = now;
        config::save_config(cfg);
    } else if (!cfg.contains("lan_token")) {
        cfg["lan_token"] = tok;
        if (created <= 0.0) cfg["lan_token_created"] = now;
        config::save_config(cfg);
    }
    return tok;
}

// Compact ISO/IEC 18004 QR Code (versions 1-10, ECC M/L)
struct QrBlockSpec { int count; int dlen; int eclen; };

std::vector<QrBlockSpec> qr_blocks_M(int ver) {
    switch (ver) {
        case 1:  return {{1, 16, 10}};
        case 2:  return {{1, 28, 16}};
        case 3:  return {{1, 44, 26}};
        case 4:  return {{2, 32, 18}};
        case 5:  return {{2, 43, 24}};
        case 6:  return {{4, 27, 16}};
        case 7:  return {{4, 31, 18}};
        case 8:  return {{2, 38, 22}, {2, 39, 22}};
        case 9:  return {{3, 36, 22}, {2, 37, 22}};
        case 10: return {{4, 43, 26}, {1, 44, 26}};
        default: return {{4, 68, 18}, {2, 69, 18}}; // fallback L10
    }
}

std::vector<QrBlockSpec> qr_blocks_L(int ver) {
    switch (ver) {
        case 1:  return {{1, 19, 7}};
        case 2:  return {{1, 34, 10}};
        case 3:  return {{1, 55, 15}};
        case 4:  return {{1, 80, 20}};
        case 5:  return {{1, 108, 26}};
        case 6:  return {{2, 68, 18}};
        case 7:  return {{2, 78, 20}};
        case 8:  return {{2, 97, 24}};
        case 9:  return {{2, 116, 30}};
        default: return {{2, 68, 18}, {2, 69, 18}};
    }
}

std::vector<int> qr_align_coords(int ver) {
    switch (ver) {
        case 2: return {18};
        case 3: return {22};
        case 4: return {26};
        case 5: return {30};
        case 6: return {34};
        case 7: return {6, 22, 38};
        case 8: return {6, 24, 42};
        case 9: return {6, 26, 46};
        case 10: return {6, 28, 50};
        default: return {};
    }
}

struct GfTables {
    int exp[512]{};
    int log[256]{};
    GfTables() {
        int x = 1;
        for (int i = 0; i < 255; ++i) {
            exp[i] = x;
            log[x] = i;
            x <<= 1;
            if (x & 0x100) x ^= 0x11D;
        }
        for (int i = 255; i < 512; ++i) exp[i] = exp[i - 255];
    }
    int mul(int a, int b) const {
        if (a == 0 || b == 0) return 0;
        return exp[log[a & 0xFF] + log[b & 0xFF]];
    }
};

const GfTables& gf() {
    static const GfTables t;
    return t;
}

std::vector<int> rs_encode(const std::vector<int>& data, int degree) {
    const auto& gft = gf();
    std::vector<int> gen = {1};
    for (int i = 0; i < degree; ++i) {
        std::vector<int> nxt(gen.size() + 1, 0);
        for (size_t j = 0; j < gen.size(); ++j) {
            nxt[j] ^= gft.mul(gen[j], gft.exp[i]);
            nxt[j + 1] ^= gen[j];
        }
        gen = std::move(nxt);
    }
    std::reverse(gen.begin(), gen.end());
    std::vector<int> rest(static_cast<size_t>(degree), 0);
    for (int byte : data) {
        int factor = byte ^ rest[0];
        for (int i = 0; i < degree - 1; ++i) rest[i] = rest[i + 1];
        rest[degree - 1] = 0;
        for (int i = 0; i < degree; ++i) {
            rest[i] ^= gft.mul(gen[i + 1], factor);
        }
    }
    return rest;
}

std::vector<std::vector<int>> build_qr_matrix(const std::string& text) {
    bool use_L = false;
    int version = -1;
    std::vector<QrBlockSpec> specs;
    for (int pass = 0; pass < 2 && version < 0; ++pass) {
        use_L = (pass == 1);
        for (int ver = 1; ver <= 10; ++ver) {
            auto sp = use_L ? qr_blocks_L(ver) : qr_blocks_M(ver);
            int cap = 0;
            for (const auto& b : sp) cap += b.count * b.dlen;
            int count_bits = (ver <= 9) ? 8 : 16;
            int needed = (4 + count_bits + 8 * static_cast<int>(text.size()) + 7) / 8;
            if (needed <= cap) {
                version = ver;
                specs = std::move(sp);
                break;
            }
        }
    }
    if (version < 0) return {};

    int cap = 0;
    for (const auto& b : specs) cap += b.count * b.dlen;
    int count_bits = (version <= 9) ? 8 : 16;
    std::vector<int> bits = {0, 1, 0, 0};
    for (int i = 0; i < count_bits; ++i) bits.push_back((static_cast<int>(text.size()) >> (count_bits - 1 - i)) & 1);
    for (unsigned char ch : text) {
        for (int i = 0; i < 8; ++i) bits.push_back((ch >> (7 - i)) & 1);
    }
    int room = cap * 8 - static_cast<int>(bits.size());
    for (int i = 0; i < std::min(4, std::max(0, room)); ++i) bits.push_back(0);
    while (bits.size() % 8 != 0) bits.push_back(0);

    std::vector<int> payload;
    for (size_t i = 0; i < bits.size(); i += 8) {
        int acc = 0;
        for (size_t j = 0; j < 8; ++j) acc = (acc << 1) | bits[i + j];
        payload.push_back(acc);
    }
    const int pad[2] = {0xEC, 0x11};
    for (int i = 0; static_cast<int>(payload.size()) < cap; ++i) payload.push_back(pad[i % 2]);
    payload.resize(static_cast<size_t>(cap));

    std::vector<std::pair<std::vector<int>, std::vector<int>>> blocks;
    size_t offset = 0;
    size_t max_d = 0, max_e = 0;
    for (const auto& b : specs) {
        for (int c = 0; c < b.count; ++c) {
            std::vector<int> chunk(payload.begin() + static_cast<std::ptrdiff_t>(offset),
                                   payload.begin() + static_cast<std::ptrdiff_t>(offset + b.dlen));
            offset += static_cast<size_t>(b.dlen);
            auto ec = rs_encode(chunk, b.eclen);
            max_d = std::max(max_d, chunk.size());
            max_e = std::max(max_e, ec.size());
            blocks.emplace_back(std::move(chunk), std::move(ec));
        }
    }
    std::vector<int> interleaved;
    for (size_t i = 0; i < max_d; ++i) {
        for (const auto& bl : blocks) if (i < bl.first.size()) interleaved.push_back(bl.first[i]);
    }
    for (size_t i = 0; i < max_e; ++i) {
        for (const auto& bl : blocks) if (i < bl.second.size()) interleaved.push_back(bl.second[i]);
    }

    const int n = 21 + 4 * (version - 1);
    std::vector<std::vector<bool>> res(static_cast<size_t>(n), std::vector<bool>(static_cast<size_t>(n), false));
    auto mark = [&](int r, int c) {
        if (r >= 0 && r < n && c >= 0 && c < n) res[r][c] = true;
    };
    auto mark_finder = [&](int r0, int c0) {
        for (int r = r0 - 1; r < r0 + 8; ++r)
            for (int c = c0 - 1; c < c0 + 8; ++c) mark(r, c);
    };
    mark_finder(0, 0);
    mark_finder(0, n - 7);
    mark_finder(n - 7, 0);
    for (int i = 0; i < n; ++i) { mark(6, i); mark(i, 6); }
    for (int r = 0; r < 9; ++r) { mark(8, r); mark(r, 8); }
    for (int r = 0; r < 8; ++r) { mark(8, n - 1 - r); mark(n - 1 - r, 8); }
    mark(8, n - 8);
    auto aligns = qr_align_coords(version);
    for (int r : aligns) {
        for (int c : aligns) {
            if ((r < 9 && c < 9) || (r < 9 && c > n - 10) || (r > n - 10 && c < 9)) continue;
            for (int dr = -2; dr <= 2; ++dr)
                for (int dc = -2; dc <= 2; ++dc) mark(r + dr, c + dc);
        }
    }
    if (version >= 7) {
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 3; ++j) { mark(i, n - 11 + j); mark(n - 11 + j, i); }
    }

    std::vector<int> data_bits;
    for (int byte : interleaved)
        for (int i = 0; i < 8; ++i) data_bits.push_back((byte >> (7 - i)) & 1);

    int ec_bits = use_L ? 0b01 : 0b00;
    std::vector<std::vector<int>> best;
    int best_score = 1000000000;

    for (int mask = 0; mask < 8; ++mask) {
        std::vector<std::vector<int>> grid(static_cast<size_t>(n), std::vector<int>(static_cast<size_t>(n), 0));
        auto fill_finder = [&](int r0, int c0) {
            for (int r = 0; r < 7; ++r)
                for (int c = 0; c < 7; ++c)
                    grid[r0 + r][c0 + c] = (r == 0 || r == 6 || c == 0 || c == 6 || (r >= 2 && r <= 4 && c >= 2 && c <= 4)) ? 1 : 0;
        };
        for (int i = 8; i < n - 8; ++i) {
            grid[6][i] = (i % 2 == 0) ? 1 : 0;
            grid[i][6] = (i % 2 == 0) ? 1 : 0;
        }
        fill_finder(0, 0);
        fill_finder(0, n - 7);
        fill_finder(n - 7, 0);
        grid[n - 8][8] = 1;
        for (int r : aligns) {
            for (int c : aligns) {
                if ((r < 9 && c < 9) || (r < 9 && c > n - 10) || (r > n - 10 && c < 9)) continue;
                for (int dr = -2; dr <= 2; ++dr)
                    for (int dc = -2; dc <= 2; ++dc) {
                        int rr = r + dr, cc = c + dc;
                        if (rr >= 0 && rr < n && cc >= 0 && cc < n) {
                            int m = std::max(std::abs(dr), std::abs(dc));
                            grid[rr][cc] = (m == 0 || m == 2) ? 1 : 0;
                        }
                    }
            }
        }
        if (version >= 7) {
            int vbits = version << 12;
            int v = vbits;
            for (int i = 17; i >= 12; --i) if (v >> i) v ^= (0x1F25 << (i - 12));
            vbits |= v;
            int k = 0;
            for (int i = 0; i < 6; ++i)
                for (int j = 0; j < 3; ++j) {
                    int b = (vbits >> k++) & 1;
                    grid[i][n - 11 + j] = b;
                    grid[n - 11 + j][i] = b;
                }
        }

        size_t idx = 0;
        bool upward = true;
        for (int col = n - 1; col > 0; col -= 2) {
            if (col == 6) --col;
            for (int step = 0; step < n; ++step) {
                int r = upward ? (n - 1 - step) : step;
                for (int dc = 0; dc >= -1; --dc) {
                    int c = col + dc;
                    if (res[r][c]) continue;
                    int bit = (idx < data_bits.size()) ? data_bits[idx++] : 0;
                    bool m = false;
                    switch (mask) {
                        case 0: m = ((r + c) % 2 == 0); break;
                        case 1: m = (r % 2 == 0); break;
                        case 2: m = (c % 3 == 0); break;
                        case 3: m = ((r + c) % 3 == 0); break;
                        case 4: m = (((r / 2) + (c / 3)) % 2 == 0); break;
                        case 5: m = (((r * c) % 2) + ((r * c) % 3) == 0); break;
                        case 6: m = ((((r * c) % 2) + ((r * c) % 3)) % 2 == 0); break;
                        default: m = ((((r + c) % 2) + ((r * c) % 3)) % 2 == 0); break;
                    }
                    grid[r][c] = bit ^ (m ? 1 : 0);
                }
            }
            upward = !upward;
        }

        int fdata = (ec_bits << 3) | mask;
        int fraw = fdata << 10;
        int fv = fraw;
        for (int i = 14; i >= 10; --i) if (fv >> i) fv ^= (0x537 << (i - 10));
        int fbits = (fraw | fv) ^ 0x5412;
        const std::pair<int, int> order_a[15] = {
            {0,8},{1,8},{2,8},{3,8},{4,8},{5,8},{7,8},{8,8},
            {8,7},{8,5},{8,4},{8,3},{8,2},{8,1},{8,0}
        };
        for (int i = 0; i < 15; ++i) {
            int b = (fbits >> i) & 1;
            grid[order_a[i].first][order_a[i].second] = b;
            if (i < 8) grid[8][n - 1 - i] = b;
            else grid[n - 15 + i][8] = b;
        }

        int score = 0;
        for (int r = 0; r < n; ++r) {
            int run = 1;
            for (int c = 1; c < n; ++c) {
                if (grid[r][c] == grid[r][c - 1]) ++run;
                else { if (run >= 5) score += 3 + (run - 5); run = 1; }
            }
            if (run >= 5) score += 3 + (run - 5);
        }
        for (int c = 0; c < n; ++c) {
            int run = 1;
            for (int r = 1; r < n; ++r) {
                if (grid[r][c] == grid[r - 1][c]) ++run;
                else { if (run >= 5) score += 3 + (run - 5); run = 1; }
            }
            if (run >= 5) score += 3 + (run - 5);
        }
        for (int r = 0; r < n - 1; ++r)
            for (int c = 0; c < n - 1; ++c)
                if (grid[r][c] == grid[r][c+1] && grid[r][c] == grid[r+1][c] && grid[r][c] == grid[r+1][c+1])
                    score += 3;

        if (score < best_score) {
            best_score = score;
            best = std::move(grid);
        }
    }
    return best;
}

} // namespace

json pairing_code_json(bool refresh) {
    std::lock_guard<std::mutex> lk(g_pair_mutex);
    double now = now_unix_seconds();
    if (refresh || g_pair_code.empty() || now >= g_pair_expires_at) {
        std::string hex = net::random_hex(4);
        uint32_t v = 0;
        for (char c : hex) {
            v = (v << 4) | static_cast<uint32_t>((c >= '0' && c <= '9') ? (c - '0') : (10 + std::tolower(static_cast<unsigned char>(c)) - 'a'));
        }
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%06u", static_cast<unsigned>(v % 1000000u));
        g_pair_code = buf;
        g_pair_expires_at = now + 600.0;
    }
    int ttl = std::max(0, static_cast<int>(g_pair_expires_at - now));
    return json{
        {"code", g_pair_code},
        {"expires_at", g_pair_expires_at},
        {"ttl", ttl},
    };
}

bool verify_pairing_code(const std::string& raw_code, std::string& token_out) {
    json cfg = config::load_config();
    if (!config::get_bool(cfg, "lan_mode", false)) {
        return false;
    }
    std::string candidate;
    for (char c : raw_code) {
        if (std::isdigit(static_cast<unsigned char>(c))) candidate.push_back(c);
    }
    double now = now_unix_seconds();
    {
        std::lock_guard<std::mutex> lk(g_pair_mutex);
        g_pair_failures.erase(
            std::remove_if(g_pair_failures.begin(), g_pair_failures.end(),
                           [now](double ts) { return ts <= now - 60.0; }),
            g_pair_failures.end());
        if (g_pair_failures.size() >= 10) {
            return false;
        }
        if (g_pair_code.empty() || now >= g_pair_expires_at || candidate.size() != 6 || candidate != g_pair_code) {
            g_pair_failures.push_back(now);
            return false;
        }
        g_pair_code.clear();
        g_pair_expires_at = 0.0;
        g_pair_failures.clear();
    }
    token_out = ensure_lan_token(false);
    return !token_out.empty();
}

std::string active_lan_token() {
    return ensure_lan_token(false);
}

json minillama_lan_status_json(int http_port) {
    json cfg = config::load_config();
    const bool enabled = config::get_bool(cfg, "lan_mode", false);
    std::string rot = to_lower(trim(config::get_string(cfg, "lan_token_rotation", "daily")));
    if (rot != "manual") rot = "daily";
    const int hport = config::get_int(cfg, "https_port", 11443);

    std::string tok;
    if (enabled) {
        tok = ensure_lan_token(false);
    } else {
        tok = trim(config::get_string(cfg, "lan_token"));
    }

    auto ips = detect_lan_ips();
    std::string ip = ips.empty() ? "" : ips.front();
    std::string mdns = detect_mdns_hostname();

    std::string url_str = (!ip.empty() && enabled)
                              ? ("http://" + ip + ":" + std::to_string(http_port) + "/" + (tok.empty() ? "" : ("?token=" + tok)))
                              : "";
    std::string mdns_url_str = (!mdns.empty() && enabled)
                                   ? ("http://" + mdns + ":" + std::to_string(http_port) + "/" + (tok.empty() ? "" : ("?token=" + tok)))
                                   : "";
    std::string https_url_str = (!ip.empty() && enabled)
                                    ? ("https://" + ip + ":" + std::to_string(hport) + "/" + (tok.empty() ? "" : ("?token=" + tok)))
                                    : "";
    std::string https_mdns_str = (!mdns.empty() && enabled)
                                     ? ("https://" + mdns + ":" + std::to_string(hport) + "/" + (tok.empty() ? "" : ("?token=" + tok)))
                                     : "";

    double created = cfg.value("lan_token_created", 0.0);
    json expires_val = nullptr;
    if (enabled && rot == "daily" && created > 0.0) {
        expires_val = created + 86400.0;
    }

    std::string ports_csv = std::to_string(http_port) + "," + std::to_string(hport);
#ifdef _WIN32
    const std::string add_cmd =
        "netsh advfirewall firewall add rule name=\"MiniLlama LAN dashboard\" dir=in action=allow protocol=TCP localport=" + ports_csv + " profile=private,public remoteip=localsubnet";
    const std::string del_cmd =
        "netsh advfirewall firewall delete rule name=\"MiniLlama LAN dashboard\"";
#else
    const std::string add_cmd =
        "sudo ufw allow from 192.168.0.0/16 to any port " + std::to_string(http_port) + " proto tcp";
    const std::string del_cmd =
        "sudo ufw delete allow from 192.168.0.0/16 to any port " + std::to_string(http_port) + " proto tcp";
#endif
    bool fw_present = enabled;
    bool fw_ok = true;
    std::string fw_err;
#ifdef _WIN32
    if (enabled) {
        static std::mutex fw_mu;
        static double fw_checked_at = 0.0;
        static bool fw_cached_present = true;
        static bool fw_cached_public_ok = true;
        const double now_s = now_unix_seconds();
        bool need_probe = false;
        {
            std::lock_guard<std::mutex> lk(fw_mu);
            if (now_s - fw_checked_at > 15.0) need_probe = true;
        }
        if (need_probe) {
            std::string fw_out;
            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
            HANDLE hRead = nullptr, hWrite = nullptr;
            if (CreatePipe(&hRead, &hWrite, &sa, 0)) {
                SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
                STARTUPINFOW si{};
                si.cb = sizeof(si);
                si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
                si.wShowWindow = SW_HIDE;
                si.hStdOutput = hWrite;
                si.hStdError = hWrite;
                PROCESS_INFORMATION pi{};
                std::wstring cmd = L"netsh advfirewall firewall show rule name=\"MiniLlama LAN dashboard\"";
                std::vector<wchar_t> cbuf(cmd.begin(), cmd.end());
                cbuf.push_back(L'\0');
                if (CreateProcessW(nullptr, cbuf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
                    CloseHandle(hWrite);
                    hWrite = nullptr;
                    char buf[1024];
                    DWORD got = 0;
                    while (ReadFile(hRead, buf, sizeof(buf), &got, nullptr) && got > 0) {
                        fw_out.append(buf, got);
                    }
                    WaitForSingleObject(pi.hProcess, 4000);
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
                if (hWrite) CloseHandle(hWrite);
                CloseHandle(hRead);
            }
            const std::string low = to_lower(fw_out);
            const bool found = !low.empty() &&
                               low.find("no rules match") == std::string::npos &&
                               low.find("keine regeln") == std::string::npos &&
                               (low.find("minillama lan dashboard") != std::string::npos ||
                                low.find("enabled") != std::string::npos ||
                                low.find("aktiviert") != std::string::npos);
            bool allows_public = false;
            if (found) {
                std::istringstream fss(low);
                std::string fline;
                while (std::getline(fss, fline)) {
                    if (fline.find("profil") != std::string::npos) {
                        if (fline.find("public") != std::string::npos ||
                            fline.find("ffentlich") != std::string::npos ||
                            fline.find("any") != std::string::npos ||
                            fline.find("beliebig") != std::string::npos) {
                            allows_public = true;
                        }
                        break;
                    }
                }
            }
            std::lock_guard<std::mutex> lk(fw_mu);
            fw_cached_present = found;
            fw_cached_public_ok = allows_public;
            fw_checked_at = now_s;
        }
        {
            std::lock_guard<std::mutex> lk(fw_mu);
            fw_present = fw_cached_present;
            if (!fw_cached_present) {
                fw_ok = false;
                fw_err = "Windows Firewall rule missing";
            } else if (!fw_cached_public_ok) {
                fw_ok = false;
                fw_err = "Firewall rule allows Private Wi-Fi only (set Wi-Fi to Private or run command below for phone hotspots)";
            }
        }
    }
#endif
    json fw = {
        {"ok", fw_ok},
        {"rule", "MiniLlama LAN dashboard"},
        {"port", std::to_string(http_port)},
        {"ports", ports_csv},
        {"present", fw_present},
        {"command", add_cmd},
        {"add", add_cmd},
        {"delete", del_cmd},
        {"error", fw_err.empty() ? json(nullptr) : json(fw_err)},
    };

    return json{
        {"enabled", enabled},
        {"bind_host", enabled ? "0.0.0.0" : "127.0.0.1"},
        {"port", http_port},
        {"https_port", hport},
        {"https_active", false},
        {"tls_available", false},
        {"ip", ip.empty() ? json(nullptr) : json(ip)},
        {"ips", ips},
        {"mdns_host", mdns},
        {"url", url_str.empty() ? json(nullptr) : json(url_str)},
        {"pair_url", url_str.empty() ? json(nullptr) : json(url_str)},
        {"mdns_url", mdns_url_str.empty() ? json(nullptr) : json(mdns_url_str)},
        {"https_url", https_url_str.empty() ? json(nullptr) : json(https_url_str)},
        {"https_mdns_url", https_mdns_str.empty() ? json(nullptr) : json(https_mdns_str)},
        {"qr", enabled ? json("/minillama/lan/qr") : json(nullptr)},
        {"https_qr", enabled ? json("/minillama/lan/qr?https=1") : json(nullptr)},
        {"pairing_code", enabled ? pairing_code_json(false) : json(nullptr)},
        {"ca_installed", false},
        {"ca_download_url", "/minillama/lan/ca.crt"},
        {"token_set", !tok.empty()},
        {"rotation", rot},
        {"token_expires_at", expires_val},
        {"firewall", fw},
    };
}

json update_minillama_lan(int http_port, const json& patch) {
    {
        std::lock_guard<std::mutex> lk(g_token_mutex);
        json cfg = config::load_config();
        if (patch.is_object()) {
            if (patch.contains("enabled") && patch["enabled"].is_boolean()) {
                cfg["lan_mode"] = patch["enabled"].get<bool>();
            }
            if (patch.contains("rotation") && patch["rotation"].is_string()) {
                std::string r = to_lower(trim(patch["rotation"].get<std::string>()));
                if (r == "daily" || r == "manual") {
                    cfg["lan_token_rotation"] = r;
                }
            }
        }
        config::save_config(cfg);
    }
    const bool do_rotate = patch.is_object() &&
                           (patch.value("rotate", false) || patch.value("rotate_token", false));
    if (do_rotate) {
        ensure_lan_token(true);
        pairing_code_json(true);
    } else if (patch.is_object() && patch.value("enabled", false)) {
        ensure_lan_token(false);
        pairing_code_json(false);
    }
    return minillama_lan_status_json(http_port);
}

std::string qr_svg(const std::string& text, int border) {
    auto mat = build_qr_matrix(text.empty() ? "http://127.0.0.1:11434/" : text);
    if (mat.empty()) {
        return "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 120 40\"><rect width=\"120\" height=\"40\" fill=\"#fff\"/><text x=\"10\" y=\"24\" font-size=\"12\" fill=\"#111\">QR unavailable</text></svg>";
    }
    const int n = static_cast<int>(mat.size());
    const int total = n + border * 2;
    std::ostringstream svg;
    svg << "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 " << total << " " << total
        << "\" width=\"256\" height=\"256\" shape-rendering=\"crispEdges\">"
        << "<rect width=\"" << total << "\" height=\"" << total << "\" fill=\"#ffffff\"/><path fill=\"#000000\" d=\"";
    for (int r = 0; r < n; ++r) {
        for (int c = 0; c < n; ++c) {
            if (mat[r][c]) {
                svg << "M" << (c + border) << "," << (r + border) << "h1v1h-1z";
            }
        }
    }
    svg << "\"/></svg>";
    return svg.str();
}

json pc_transfer_catalog_json() {
    json items = json::array();
    int skipped_split = 0;
    std::error_code ec;

    // 1. Single-file GGUF LLMs (+ optional vision mmproj)
    for (const auto& m : models::list_models()) {
        if (!fs::is_regular_file(m.path, ec)) {
            continue;
        }
        if (m.is_split) {
            ++skipped_split;
            continue;
        }
        bool has_mm = !m.mmproj.empty() && fs::is_regular_file(m.mmproj, ec);
        uint64_t sz = m.size_bytes > 0 ? m.size_bytes : fs::file_size(m.path, ec);
        uint64_t mm_sz = has_mm ? (m.mmproj_size_bytes > 0 ? m.mmproj_size_bytes : fs::file_size(m.mmproj, ec)) : 0;
        std::string enc_name = net::url_encode(m.name);

        items.push_back(json{
            {"id", "pc_llm:" + m.name},
            {"name", m.name},
            {"kind", "llm"},
            {"family", has_mm ? "gguf_vlm" : "gguf_llm"},
            {"vision", has_mm},
            {"arch", m.arch},
            {"size_bytes", sz},
            {"mmproj_size_bytes", mm_sz},
            {"filename", path_to_utf8(m.path.filename())},
            {"mmproj_filename", has_mm ? path_to_utf8(m.mmproj.filename()) : ""},
            {"download_url", "/api/android/pc-models/download?kind=llm&name=" + enc_name},
            {"mmproj_url", has_mm ? ("/api/android/pc-models/download?kind=mmproj&name=" + enc_name) : ""},
        });
    }

    // 2. Stable Diffusion checkpoints (SD 1.0 / SD 1.5 / Illustrious / SDXL)
    for (const auto& cm : comfy::list_sd_checkpoints()) {
        if (cm.kind != "image") {
            continue;
        }
        std::string raw_fam = to_lower(cm.family);
        if (!is_phone_supported_sd_family(raw_fam)) {
            continue;
        }
        if (!fs::is_regular_file(cm.path, ec)) {
            continue;
        }
        std::string ext = to_lower(path_to_utf8(cm.path.extension()));
        if (!is_sd_transfer_ext(ext)) {
            continue;
        }

        std::string blob = to_lower(cm.name + " " + cm.file);
        std::string fam = (blob.find("illustrious") != std::string::npos) ? "illustrious" : raw_fam;
        uint64_t sz = cm.size_bytes > 0 ? cm.size_bytes : fs::file_size(cm.path, ec);
        bool convertible = (ext == ".safetensors");
        std::string rel_file = cm.file.empty() ? path_to_utf8(cm.path.filename()) : cm.file;

        items.push_back(json{
            {"id", "pc_sd:" + rel_file},
            {"name", cm.name.empty() ? path_to_utf8(cm.path.stem()) : cm.name},
            {"kind", "sd"},
            {"family", fam},
            {"vision", false},
            {"arch", to_upper(fam)},
            {"size_bytes", sz},
            {"mmproj_size_bytes", 0},
            {"filename", path_to_utf8(cm.path.filename())},
            {"mmproj_filename", ""},
            {"convertible", convertible},
            {"fp8_est_bytes", convertible ? sd_convert::estimate_converted_bytes(sz, "fp8") : sz},
            {"q8_est_bytes", convertible ? sd_convert::estimate_converted_bytes(sz, "q8_0") : sz},
            {"fp4_est_bytes", convertible ? sd_convert::estimate_converted_bytes(sz, "fp4") : sz},
            {"download_url", "/api/android/pc-models/download?kind=sd&file=" + net::url_encode(rel_file)},
            {"mmproj_url", ""},
        });
    }

    return json{
        {"models", items},
        {"skipped_split_gguf", skipped_split},
        {"supported_note", "Lists phone-compatible single-file GGUF LLMs (+ vision mmproj) and Stable Diffusion (SD 1.5, Illustrious, SDXL) checkpoints stored on this PC."},
    };
}

bool resolve_pc_transfer_file(const std::string& kind,
                              const std::string& name_or_file,
                              const std::string& format,
                              fs::path& path_out,
                              std::string& filename_out,
                              std::string* error_out) {
    std::string k = to_lower(trim(kind));
    std::error_code ec;

    if (k == "llm" || k == "mmproj") {
        if (name_or_file.empty()) {
            if (error_out) *error_out = "Missing model name";
            return false;
        }
        for (const auto& m : models::list_models()) {
            if (m.name != name_or_file) {
                continue;
            }
            if (m.is_split) {
                if (error_out) *error_out = "Multi-part split GGUF models are not supported on phone";
                return false;
            }
            fs::path target = (k == "llm") ? m.path : m.mmproj;
            if (!target.empty() && fs::is_regular_file(target, ec)) {
                path_out = target;
                filename_out = path_to_utf8(target.filename());
                return true;
            }
            if (error_out) *error_out = "Requested PC model file not found";
            return false;
        }
        if (error_out) *error_out = "PC LLM '" + name_or_file + "' not found";
        return false;
    }

    if (k == "sd") {
        if (name_or_file.empty()) {
            if (error_out) *error_out = "Missing Stable Diffusion model file";
            return false;
        }
        for (const auto& cm : comfy::list_sd_checkpoints()) {
            if (cm.kind != "image") continue;
            if (!is_phone_supported_sd_family(to_lower(cm.family))) continue;

            std::string base_name = path_to_utf8(cm.path.filename());
            if (cm.file != name_or_file && base_name != name_or_file) {
                continue;
            }
            if (!fs::is_regular_file(cm.path, ec)) {
                continue;
            }
            std::string ext = to_lower(path_to_utf8(cm.path.extension()));
            if (!is_sd_transfer_ext(ext)) {
                continue;
            }

            std::string norm_fmt = sd_convert::normalize_format(format);
            if (norm_fmt != "orig" && ext == ".safetensors") {
                auto conv = sd_convert::convert_sd_for_phone(cm.path, norm_fmt);
                if (!conv.ok) {
                    if (error_out) {
                        *error_out = conv.error.empty() ? "SD conversion failed" : conv.error;
                    }
                    return false;
                }
                path_out = conv.output_path;
                filename_out = conv.output_filename.empty()
                                   ? path_to_utf8(conv.output_path.filename())
                                   : conv.output_filename;
                return true;
            }

            path_out = cm.path;
            filename_out = base_name;
            return true;
        }
        if (error_out) *error_out = "PC Stable Diffusion checkpoint '" + name_or_file + "' not found";
        return false;
    }

    if (error_out) *error_out = "Unsupported model kind: " + kind;
    return false;
}

} // namespace minillama::lan
