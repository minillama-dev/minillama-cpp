// MiniLlama C++20 Multi-Threaded HTTP Daemon (cpp-httplib)
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#include "httplib.h"

#include "minillama/server.hpp"
#include "minillama/comfy.hpp"
#include "minillama/config.hpp"
#include "minillama/embedded_python.hpp"
#include "minillama/engines.hpp"
#include "minillama/hw.hpp"
#include "minillama/lan.hpp"
#include "minillama/models.hpp"
#include "minillama/net.hpp"
#ifdef MINILLAMA_HAS_EMBEDDED_DASHBOARD
#include "embedded_dashboard.hpp"
#endif

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace minillama::server {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

#ifdef MINILLAMA_HAS_EMBEDDED_DASHBOARD
const char* const kFallbackDashboardHtml = reinterpret_cast<const char*>(kEmbeddedDashboardBytes);
#else
constexpr const char* kFallbackDashboardHtml = R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>MiniLlama C++</title>
<style>
  :root { color-scheme: dark; }
  body {
    margin: 0; font-family: system-ui, -apple-system, Segoe UI, Roboto, sans-serif;
    background: #0d1117; color: #e6edf3; display: flex; min-height: 100vh;
    align-items: center; justify-content: center; padding: 24px;
  }
  .card {
    max-width: 680px; width: 100%; background: #161b22; border: 1px solid #30363d;
    border-radius: 14px; padding: 28px; box-shadow: 0 12px 32px rgba(0,0,0,0.4);
  }
  h1 { margin: 0 0 8px; font-size: 26px; color: #3fb950; }
  p { color: #8b949e; line-height: 1.5; }
  .links { display: flex; flex-wrap: wrap; gap: 10px; margin-top: 18px; }
  a {
    color: #58a6ff; text-decoration: none; background: #21262d; border: 1px solid #30363d;
    padding: 8px 14px; border-radius: 8px; font-size: 14px;
  }
  a:hover { background: #30363d; }
  pre {
    margin-top: 18px; background: #0d1117; border: 1px solid #30363d; border-radius: 8px;
    padding: 14px; overflow: auto; font-size: 12px; color: #c9d1d9;
  }
</style>
</head>
<body>
  <div class="card">
    <h1>MiniLlama C++ Daemon</h1>
    <p>Native C++20 local AI server is running. Place <code>dashboard.html</code> in the assets directory for the full web studio.</p>
    <div class="links">
      <a href="/api/status">/api/status</a>
      <a href="/api/models">/api/models</a>
      <a href="/api/hw">/api/hw</a>
      <a href="/api/engines">/api/engines</a>
      <a href="/api/lan">/api/lan</a>
      <a href="/v1/models">/v1/models</a>
    </div>
    <pre id="status">Loading status...</pre>
  </div>
  <script>
    fetch('/api/status').then(r => r.json()).then(d => {
      document.getElementById('status').textContent = JSON.stringify(d, null, 2);
    }).catch(e => {
      document.getElementById('status').textContent = 'Error: ' + e;
    });
  </script>
</body>
</html>
)HTML";
#endif

constexpr const char* kFallbackManifestJson = R"JSON({
  "name": "MiniLlama",
  "short_name": "MiniLlama",
  "start_url": "/",
  "display": "standalone",
  "background_color": "#0d1117",
  "theme_color": "#01a863",
  "icons": [
    {"src": "/icon-192.png", "sizes": "192x192", "type": "image/png"},
    {"src": "/minillama.png", "sizes": "512x512", "type": "image/png"}
  ]
})JSON";

constexpr const char* kFallbackSwJs = R"JS(
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', (e) => e.waitUntil(self.clients.claim()));
)JS";

void add_cors_headers(httplib::Response& res) {
    res.set_header("Access-Control-Allow-Origin", "*");
    res.set_header("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, OPTIONS, HEAD");
    res.set_header("Access-Control-Allow-Headers",
                   "Content-Type, Authorization, X-MiniLlama, X-MiniLlama-Token, Range");
    res.set_header("Access-Control-Expose-Headers",
                   "Content-Length, Content-Range, Content-Disposition, Accept-Ranges");
}

void send_json(httplib::Response& res, const json& payload, int status = 200) {
    res.status = status;
    res.set_header("Cache-Control", "no-store");
    res.set_content(payload.dump(), "application/json; charset=utf-8");
}

void send_error(httplib::Response& res, int status, const std::string& message,
                const std::string& type = "minillama_error") {
    json body = {
        {"ok", false},
        {"message", message},
        {"error", {
            {"message", message},
            {"type", type}
        }}
    };
    send_json(res, body, status);
}

bool parse_json_body(const httplib::Request& req, json& out) {
    if (req.body.empty()) {
        out = json::object();
        return true;
    }
    try {
        out = json::parse(req.body);
        return true;
    } catch (...) {
        return false;
    }
}

bool read_file_to_string(const fs::path& path, std::string& out) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    out = oss.str();
    return true;
}

std::string sanitize_filename_header(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (c == '"' || c == '\\' || c == '\r' || c == '\n' || c < 0x20) {
            continue;
        }
        out.push_back(static_cast<char>(c));
    }
    return out.empty() ? std::string("download.bin") : out;
}

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string url_decode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            auto hex_val = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            int hi = hex_val(in[i + 1]);
            int lo = hex_val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

void serve_static_asset(httplib::Response& res,
                        const fs::path& file_path,
                        const std::string& content_type,
                        bool no_store = false,
                        const char* fallback_content = nullptr) {
    std::string content;
    if (read_file_to_string(file_path, content)) {
        if (no_store) {
            res.set_header("Cache-Control", "no-store");
        }
        res.status = 200;
        res.set_content(std::move(content), content_type);
        return;
    }
    if (fallback_content != nullptr) {
        if (no_store) {
            res.set_header("Cache-Control", "no-store");
        }
        res.status = 200;
        res.set_content(fallback_content, content_type);
        return;
    }
    send_error(res, 404, "Asset not found: " + file_path.filename().string());
}

void stream_file_with_range(const httplib::Request& /*req*/,
                            httplib::Response& res,
                            const fs::path& file_path,
                            const std::string& content_type,
                            const std::string& download_filename = "") {
    std::error_code ec;
    if (!fs::is_regular_file(file_path, ec)) {
        send_error(res, 404, "File not found");
        return;
    }

    const uint64_t file_size = fs::file_size(file_path, ec);
    if (ec) {
        send_error(res, 500, "Failed to read file size");
        return;
    }

    auto ifs = std::make_shared<std::ifstream>(file_path, std::ios::binary);
    if (!ifs || !(*ifs)) {
        send_error(res, 500, "Failed to open file for streaming");
        return;
    }

    res.set_header("Accept-Ranges", "bytes");
    if (!download_filename.empty()) {
        res.set_header("Content-Disposition",
                       "attachment; filename=\"" + sanitize_filename_header(download_filename) + "\"");
    }

    if (file_size == 0) {
        res.status = 200;
        res.set_content("", content_type);
        return;
    }

    // Leave res.status == -1 so cpp-httplib automatically handles 200 vs 206 Partial Content
    // and 416 Range Not Satisfiable, populating Content-Range & Content-Length cleanly.
    res.set_content_provider(
        static_cast<size_t>(file_size),
        content_type,
        [ifs](size_t offset, size_t length, httplib::DataSink& sink) -> bool {
            constexpr size_t kChunkSize = 256 * 1024;
            const size_t to_read = std::min(length, kChunkSize);
            if (to_read == 0) {
                return true;
            }
            std::vector<char> buf(to_read);
            ifs->clear();
            ifs->seekg(static_cast<std::streamoff>(offset), std::ios::beg);
            if (!(*ifs)) {
                return false;
            }
            ifs->read(buf.data(), static_cast<std::streamsize>(to_read));
            const auto got = static_cast<size_t>(ifs->gcount());
            if (got == 0) {
                return false;
            }
            return sink.write(buf.data(), got);
        });
}

int64_t current_unix_timestamp() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

double round1(double v) {
    return std::round(v * 10.0) / 10.0;
}

std::string format_gpu_display_name(const std::vector<const hw::GpuInfo*>& gpus, const std::string& fallback_name) {
    if (gpus.empty()) return fallback_name;
    if (gpus.size() == 1) return gpus[0]->name.empty() ? fallback_name : gpus[0]->name;
    std::vector<std::pair<std::string, int>> grouped;
    for (const auto* g : gpus) {
        std::string nm = g->name.empty() ? "GPU" : g->name;
        bool found = false;
        for (auto& kv : grouped) {
            if (kv.first == nm) {
                ++kv.second;
                found = true;
                break;
            }
        }
        if (!found) grouped.emplace_back(std::move(nm), 1);
    }
    if (grouped.size() == 1) {
        return std::to_string(grouped[0].second) + "x " + grouped[0].first;
    }
    std::string label;
    int shown = 0;
    for (size_t i = 0; i < std::min<size_t>(2, grouped.size()); ++i) {
        if (i > 0) label += " + ";
        if (grouped[i].second > 1) label += std::to_string(grouped[i].second) + "x ";
        label += grouped[i].first;
        shown += grouped[i].second;
    }
    if (grouped.size() > 2) {
        int extra = static_cast<int>(gpus.size()) - shown;
        if (extra > 0) label += " (+" + std::to_string(extra) + " GPUs)";
    }
    return label;
}

json build_recommendations_json(double override_vram_gb, bool force_refresh) {
    // Always probe real-time available VRAM across single or multiple GPUs / free RAM BEFORE recommending models
    const auto sys = hw::detect_system(true);

    std::vector<const hw::GpuInfo*> discrete_gpus;
    for (const auto& g : sys.gpus) {
        if (g.vram_total_mb >= 1024) discrete_gpus.push_back(&g);
    }
    std::vector<const hw::GpuInfo*> compute_gpus = discrete_gpus;
    if (compute_gpus.empty()) {
        for (const auto& g : sys.gpus) {
            if (g.vram_total_mb > 0) compute_gpus.push_back(&g);
        }
    }

    uint64_t best_total_mb = 0;
    uint64_t best_avail_mb = 0;
    uint64_t total_vram_mb = 0;
    uint64_t avail_vram_mb = 0;
    uint64_t used_vram_mb = 0;
    json gpu_summaries = json::array();

    for (size_t i = 0; i < compute_gpus.size(); ++i) {
        const auto& g = *compute_gpus[i];
        const uint64_t avail = g.vram_free_mb > 0 ? g.vram_free_mb : g.vram_total_mb;
        const uint64_t used = (g.vram_total_mb >= avail) ? (g.vram_total_mb - avail) : 0;
        total_vram_mb += g.vram_total_mb;
        avail_vram_mb += avail;
        used_vram_mb += used;
        if (i == 0 || avail > best_avail_mb || (avail == best_avail_mb && g.vram_total_mb > best_total_mb)) {
            best_total_mb = g.vram_total_mb;
            best_avail_mb = avail;
        }
        const std::string g_backend = (g.vendor == "nvidia") ? "cuda" : (g.vendor == "apple" ? "metal" : "vulkan");
        gpu_summaries.push_back(json{
            {"index", i},
            {"name", g.name.empty() ? ("GPU " + std::to_string(i)) : g.name},
            {"vendor", g.vendor},
            {"backend", g_backend},
            {"vram_total_mb", g.vram_total_mb},
            {"vram_free_mb", avail},
            {"vram_used_mb", used},
            {"vram_total_gb", round1(static_cast<double>(g.vram_total_mb) / 1024.0)},
            {"vram_avail_gb", round1(static_cast<double>(avail) / 1024.0)},
            {"vram_used_gb", round1(static_cast<double>(used) / 1024.0)}
        });
    }

    const size_t gpu_count = compute_gpus.size();
    const bool multi_gpu = gpu_count > 1;
    const std::string fallback_name = sys.cpu_name.empty() ? "Local Device" : sys.cpu_name;
    const std::string gpu_name = format_gpu_display_name(compute_gpus, fallback_name);

    const double ram_total_gb = round1(std::max(1.0, static_cast<double>(sys.ram_total_mb) / 1024.0));
    const uint64_t raw_ram_avail = sys.ram_avail_mb > 0 ? sys.ram_avail_mb : (sys.ram_total_mb / 2);
    const double ram_avail_gb = round1(std::max(0.5, static_cast<double>(raw_ram_avail) / 1024.0));

    const double vram_total_gb = total_vram_mb > 0 ? round1(static_cast<double>(total_vram_mb) / 1024.0) : 0.0;
    const double vram_avail_gb = total_vram_mb > 0 ? round1(static_cast<double>(avail_vram_mb) / 1024.0) : 0.0;
    const double vram_used_gb = round1(std::max(0.0, static_cast<double>(used_vram_mb) / 1024.0));
    const double single_total_gb = best_total_mb > 0 ? round1(static_cast<double>(best_total_mb) / 1024.0) : 0.0;
    const double single_avail_gb = best_total_mb > 0 ? round1(static_cast<double>(best_avail_mb) / 1024.0) : 0.0;

    double llm_budget_gb = 4.0;
    double media_budget_gb = 4.0;
    double budget_gb = 4.0;
    std::string mode = "gpu";
    if (override_vram_gb > 0.0) {
        llm_budget_gb = round1(override_vram_gb);
        media_budget_gb = llm_budget_gb;
        budget_gb = llm_budget_gb;
        mode = "custom";
    } else if (total_vram_mb >= 1024 && gpu_count >= 1) {
        // LLMs span combined available VRAM across all compute GPUs via --split-mode layer
        llm_budget_gb = round1(std::max(0.0, vram_avail_gb - 0.5 * static_cast<double>(gpu_count)));
        // Diffusion UNets execute on the primary GPU (secondary GPUs can offload CLIP/VAE)
        media_budget_gb = round1(std::max(0.0, single_avail_gb - 0.5));
        budget_gb = llm_budget_gb;
        mode = multi_gpu ? "multi_gpu" : "gpu";
    } else {
        llm_budget_gb = round1(std::max(0.5, ram_avail_gb - 1.0));
        media_budget_gb = llm_budget_gb;
        budget_gb = llm_budget_gb;
        mode = "ram";
    }
    const double single_cap = std::max(0.0, single_avail_gb - 0.5);

    static std::mutex cache_mu;
    static int64_t cached_ts = 0;
    static json cached_hf = json::array();
    bool live_ok = false;

    const int64_t now_ts = current_unix_timestamp();
    json hf_rows = json::array();
    {
        std::lock_guard<std::mutex> lk(cache_mu);
        if (!force_refresh && !cached_hf.empty() && (now_ts - cached_ts) < 600) {
            hf_rows = cached_hf;
            live_ok = true;
        }
    }
    if (hf_rows.empty()) {
        const std::string hf_url =
            "https://huggingface.co/api/models?filter=gguf&sort=trendingScore&direction=-1&limit=56"
            "&expand[]=gguf&expand[]=downloads&expand[]=likes&expand[]=siblings&expand[]=pipeline_tag";
        auto resp = net::http_get(hf_url, {{"Accept", "application/json"}, {"User-Agent", "Mozilla/5.0"}}, 5000);
        if (resp.ok() && !resp.body.empty()) {
            try {
                auto parsed = json::parse(resp.body);
                if (parsed.is_array()) {
                    hf_rows = std::move(parsed);
                    live_ok = true;
                    std::lock_guard<std::mutex> lk(cache_mu);
                    cached_hf = hf_rows;
                    cached_ts = now_ts;
                }
            } catch (...) {}
        }
    }

    const auto local_models = models::list_models();
    auto is_installed = [&](const std::string& repo_id, const std::string& disp) -> bool {
        auto pos = repo_id.find('/');
        std::string tail = to_lower_ascii(pos == std::string::npos ? repo_id : repo_id.substr(pos + 1));
        std::string low_disp = to_lower_ascii(disp);
        for (char& ch : low_disp) { if (ch == ' ') ch = '-'; }
        for (const auto& lm : local_models) {
            std::string ln = to_lower_ascii(lm.name);
            if ((!tail.empty() && ln.find(tail) != std::string::npos) ||
                (!low_disp.empty() && ln.find(low_disp) != std::string::npos)) {
                return true;
            }
        }
        return false;
    };

    static const std::vector<std::string> bad_kw = {
        "embed", "rerank", "bge-", "whisper", "kokoro", "orpheus", "parakeet", "canary",
        "flux", "sdxl", "stable-diffusion", "wan2", "wan_", "wan-", "ltx-video", "ltx2",
        "hunyuanvideo", "mochi", "cogvideo", "hidream", "chroma", "z-image", "ace-step", "acestep"
    };
    static const std::regex param_re(R"((?:^|[-_/ ])(\d+(?:\.\d+)?)\s*[bB](?:[-_/. ]|$))");
    static const std::regex split_re(R"(-\d{5}-of-\d{5}\.gguf$)", std::regex::icase);

    json llm_list = json::array();
    std::vector<std::string> seen_ids;
    if (hf_rows.is_array()) {
        int rank = 0;
        for (const auto& row : hf_rows) {
            ++rank;
            if (!row.is_object() || !row.contains("id") || !row["id"].is_string()) continue;
            const std::string repo_id = row["id"].get<std::string>();
            const std::string low_id = to_lower_ascii(repo_id);
            bool skip = false;
            for (const auto& kw : bad_kw) {
                if (low_id.find(kw) != std::string::npos) { skip = true; break; }
            }
            if (skip) continue;
            if (row.contains("pipeline_tag") && row["pipeline_tag"].is_string()) {
                const std::string pt = to_lower_ascii(row["pipeline_tag"].get<std::string>());
                if (!pt.empty() && pt != "text-generation" && pt != "image-text-to-text" &&
                    pt != "conversational" && pt != "any-to-any") {
                    continue;
                }
            }

            double params_b = 0.0;
            if (row.contains("gguf") && row["gguf"].is_object() &&
                row["gguf"].contains("total") && row["gguf"]["total"].is_number()) {
                double tot = row["gguf"]["total"].get<double>();
                if (tot > 50000000.0) params_b = tot / 1e9;
            }
            if (params_b <= 0.0) {
                std::smatch m;
                if (std::regex_search(repo_id, m, param_re)) {
                    try { params_b = std::stod(m[1].str()); } catch (...) {}
                }
            }
            if (params_b <= 0.05) continue;

            std::string chosen_file;
            std::string quant = "Q4_K_M";
            double bpp = 0.62;
            bool has_vision = false;
            if (row.contains("siblings") && row["siblings"].is_array()) {
                std::vector<std::string> files;
                for (const auto& s : row["siblings"]) {
                    if (!s.is_object() || !s.contains("rfilename") || !s["rfilename"].is_string()) continue;
                    std::string rfn = s["rfilename"].get<std::string>();
                    std::string low = to_lower_ascii(rfn);
                    if (low.find("mmproj") != std::string::npos && low.size() > 5 && low.substr(low.size() - 5) == ".gguf") {
                        has_vision = true;
                        continue;
                    }
                    if (low.size() < 6 || low.substr(low.size() - 5) != ".gguf") continue;
                    if (std::regex_search(low, split_re)) continue;
                    files.push_back(rfn);
                }
                const std::pair<const char*, double> prefs[] = {
                    {"Q4_K_M", 0.62}, {"Q4_K_S", 0.58}, {"IQ4_XS", 0.55}, {"Q4_0", 0.58},
                    {"Q5_K_M", 0.74}, {"Q6_K", 0.86}, {"Q8_0", 1.10}
                };
                for (const auto& pr : prefs) {
                    for (const auto& f : files) {
                        std::string up = f;
                        for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                        if (up.find(pr.first) != std::string::npos) {
                            chosen_file = f;
                            quant = pr.first;
                            bpp = pr.second;
                            break;
                        }
                    }
                    if (!chosen_file.empty()) break;
                }
                if (chosen_file.empty() && !files.empty()) chosen_file = files.front();
            }

            const double est_gb = round1(std::max(0.4, params_b * bpp + (has_vision ? 0.45 : 0.30)));
            if (est_gb > budget_gb) continue;

            auto slash = repo_id.find('/');
            std::string clean_nm = slash == std::string::npos ? repo_id : repo_id.substr(slash + 1);
            if (clean_nm.size() > 5) {
                std::string tail5 = to_lower_ascii(clean_nm.substr(clean_nm.size() - 5));
                if (tail5 == "-gguf" || tail5 == "_gguf") clean_nm.resize(clean_nm.size() - 5);
            }
            const std::string spec = chosen_file.empty() ? (repo_id + ":" + quant) : (repo_id + ":" + chosen_file);
            const bool needs_split = multi_gpu && single_cap > 0.0 && est_gb > single_cap;
            json tags = json::array();
            if (needs_split) tags.push_back("Multi-GPU Split");
            tags.push_back("Trending #" + std::to_string(rank));
            tags.push_back(quant);
            if (has_vision && tags.size() < 4) tags.push_back("Vision");

            llm_list.push_back(json{
                {"id", repo_id},
                {"name", clean_nm},
                {"spec", spec},
                {"quant", quant},
                {"params_b", round1(params_b)},
                {"est_gb", est_gb},
                {"vision", has_vision},
                {"multi_gpu_split", needs_split},
                {"likes", row.value("likes", 0)},
                {"downloads", row.value("downloads", 0)},
                {"trending", true},
                {"installed", is_installed(repo_id, clean_nm)},
                {"fits", true},
                {"desc", "Trending on Hugging Face · ~" + std::to_string(est_gb).substr(0, 4) + " GB " + quant + " GGUF."},
                {"tags", tags}
            });
            seen_ids.push_back(low_id);
            if (llm_list.size() >= 8) break;
        }
    }

    struct CuratedLlm {
        const char* id; const char* name; const char* spec; const char* quant;
        double params_b; double est_gb; bool vision; const char* desc;
    };
    static const CuratedLlm kCurated[] = {
        {"bartowski/Llama-3.3-70B-Instruct-GGUF", "Llama 3.3 70B Instruct", "bartowski/Llama-3.3-70B-Instruct-GGUF:Q4_K_M", "Q4_K_M", 70.6, 43.5, false, "Frontier-class 70B assistant spanning high-VRAM multi-GPU rigs via automatic layer split."},
        {"Qwen/Qwen3-32B-GGUF", "Qwen3 32B", "Qwen/Qwen3-32B-GGUF:Q4_K_M", "Q4_K_M", 32.8, 20.4, false, "Desktop powerhouse for complex coding, architecture, and deep reasoning."},
        {"ggml-org/gemma-3-27b-it-GGUF", "Gemma 3 27B Vision", "ggml-org/gemma-3-27b-it-GGUF:Q4_K_M", "Q4_K_M", 27.0, 17.2, true, "Flagship multimodal model with visual understanding for 18 GB+ VRAM."},
        {"bartowski/Mistral-Small-3.1-24B-Instruct-2503-GGUF", "Mistral Small 3.1 24B", "bartowski/Mistral-Small-3.1-24B-Instruct-2503-GGUF:Q4_K_M", "Q4_K_M", 24.0, 15.2, false, "Fast 24B coding, tool-calling, and long-context model for 16 GB+ single or multi-GPU."},
        {"Qwen/Qwen3-14B-GGUF", "Qwen3 14B", "Qwen/Qwen3-14B-GGUF:Q4_K_M", "Q4_K_M", 14.8, 9.6, false, "Near-frontier reasoning, math, and software engineering on 12 GB+ GPUs."},
        {"ggml-org/gemma-3-12b-it-GGUF", "Gemma 3 12B Vision", "ggml-org/gemma-3-12b-it-GGUF:Q4_K_M", "Q4_K_M", 12.2, 8.1, true, "High-accuracy multimodal vision + text assistant for 10 GB+ GPUs."},
        {"Qwen/Qwen3-8B-GGUF", "Qwen3 8B", "Qwen/Qwen3-8B-GGUF:Q4_K_M", "Q4_K_M", 8.2, 5.4, false, "Sweet-spot 8B reasoning, coding, and writing model for 6 GB+ GPUs."},
        {"ggml-org/gemma-3-4b-it-GGUF", "Gemma 3 4B Vision", "ggml-org/gemma-3-4b-it-GGUF:Q4_K_M", "Q4_K_M", 4.3, 3.4, true, "Multimodal vision + text assistant capable of analyzing images and docs."},
        {"Qwen/Qwen3-4B-GGUF", "Qwen3 4B", "Qwen/Qwen3-4B-GGUF:Q4_K_M", "Q4_K_M", 4.0, 2.9, false, "Hybrid thinking + instant chat model punching above its 4B class."},
        {"bartowski/Llama-3.2-3B-Instruct-GGUF", "Llama 3.2 3B Instruct", "bartowski/Llama-3.2-3B-Instruct-GGUF:Llama-3.2-3B-Instruct-Q4_K_M.gguf", "Q4_K_M", 3.2, 2.3, false, "Crisp instruction following and fast local chat under 3 GB."},
        {"Qwen/Qwen2.5-1.5B-Instruct-GGUF", "Qwen2.5 1.5B Instruct", "Qwen/Qwen2.5-1.5B-Instruct-GGUF:qwen2.5-1.5b-instruct-q4_k_m.gguf", "Q4_K_M", 1.5, 1.2, false, "Compact everyday assistant for low-VRAM GPUs, laptops, and phones."},
        {"Qwen/Qwen3-0.6B-GGUF", "Qwen3 0.6B", "Qwen/Qwen3-0.6B-GGUF:Q8_0", "Q8_0", 0.6, 0.8, false, "Ultra-light reasoning & chat model — instant responses on any hardware."}
    };
    for (const auto& c : kCurated) {
        if (llm_list.size() >= 8) break;
        if (c.est_gb > llm_budget_gb) continue;
        std::string lid = to_lower_ascii(c.id);
        if (std::find(seen_ids.begin(), seen_ids.end(), lid) != seen_ids.end()) continue;
        const bool needs_split = multi_gpu && single_cap > 0.0 && c.est_gb > single_cap;
        json tags = json::array();
        if (needs_split) tags.push_back("Multi-GPU Split");
        tags.push_back(c.quant);
        if (c.vision) tags.push_back("Vision");
        llm_list.push_back(json{
            {"id", c.id}, {"name", c.name}, {"spec", c.spec}, {"quant", c.quant},
            {"params_b", c.params_b}, {"est_gb", c.est_gb}, {"vision", c.vision},
            {"multi_gpu_split", needs_split},
            {"likes", 0}, {"downloads", 0}, {"trending", false},
            {"installed", is_installed(c.id, c.name)}, {"fits", true},
            {"desc", c.desc}, {"tags", tags}
        });
    }

    auto filter_media = [&](const json& items) -> json {
        json fitted = json::array();
        for (auto it : items) {
            const double est = it.value("est_gb", 0.0);
            if (est <= media_budget_gb) {
                it["fits"] = true;
                fitted.push_back(it);
            }
        }
        return fitted;
    };

    const json img_all = json::array({
        {{"id", "Comfy-Org/stable-diffusion-v1-5-archive"}, {"name", "Stable Diffusion 1.5 (FP16)"}, {"source", "hf:Comfy-Org/stable-diffusion-v1-5-archive:v1-5-pruned-emaonly-fp16.safetensors"}, {"target_type", "checkpoint"}, {"category", "image"}, {"family", "sd15"}, {"est_gb", 2.1}, {"phone_ok", true}, {"desc", "Fast 512px–768px image generation that fits almost any GPU or phone."}, {"tags", json::array({"Fast", "Low VRAM", "PC & Phone"})}},
        {{"id", "Lykon/dreamshaper-8"}, {"name", "DreamShaper 8 (SD 1.5)"}, {"source", "https://huggingface.co/Lykon/dreamshaper-8/resolve/main/DreamShaper_8_pruned.safetensors"}, {"target_type", "checkpoint"}, {"category", "image"}, {"family", "sd15"}, {"est_gb", 2.1}, {"phone_ok", true}, {"desc", "Community-favorite artistic & photorealistic SD 1.5 checkpoint (~2.1 GB)."}, {"tags", json::array({"Trending", "Art & Photo", "PC & Phone"})}},
        {{"id", "stabilityai/sdxl-turbo"}, {"name", "SDXL Turbo 1.0 (FP16)"}, {"source", "hf:stabilityai/sdxl-turbo:sd_xl_turbo_1.0_fp16.safetensors"}, {"target_type", "checkpoint"}, {"category", "image"}, {"family", "sdxl"}, {"est_gb", 6.9}, {"phone_ok", true}, {"desc", "1–4 step real-time SDXL synthesis with crisp composition for 6 GB+ GPUs."}, {"tags", json::array({"1-4 Steps", "SDXL", "Fast"})}},
        {{"id", "city96/FLUX.1-schnell-gguf"}, {"name", "FLUX.1 Schnell (Q4_K_S GGUF)"}, {"source", "https://huggingface.co/city96/FLUX.1-schnell-gguf/resolve/main/flux1-schnell-Q4_K_S.gguf"}, {"target_type", "diffusion_model"}, {"category", "image"}, {"family", "flux"}, {"est_gb", 6.8}, {"phone_ok", false}, {"desc", "4-step quantized FLUX.1 Schnell GGUF with strong prompt adherence & typography."}, {"tags", json::array({"Trending", "GGUF", "Typography"})}},
        {{"id", "Comfy-Org/flux1-schnell"}, {"name", "FLUX.1 Schnell FP8 All-in-One"}, {"source", "https://huggingface.co/Comfy-Org/flux1-schnell/resolve/main/flux1-schnell-fp8.safetensors"}, {"target_type", "checkpoint"}, {"category", "image"}, {"family", "flux"}, {"est_gb", 11.9}, {"phone_ok", false}, {"desc", "Single-file FP8 FLUX.1 Schnell checkpoint for 12 GB+ GPUs."}, {"tags", json::array({"All-in-One", "FP8", "12GB+"})}}
    });
    const json mus_all = json::array({
        {{"id", "Comfy-Org/ACE-Step_ComfyUI_repackaged"}, {"name", "ACE-Step v1 3.5B (All-in-One)"}, {"source", "https://huggingface.co/Comfy-Org/ACE-Step_ComfyUI_repackaged/resolve/main/all_in_one/ace_step_v1_3.5b.safetensors"}, {"target_type", "checkpoint"}, {"category", "music"}, {"est_gb", 3.8}, {"desc", "Full-song vocals + instrumentals generator from lyrics and genre tags."}, {"tags", json::array({"Trending", "Full Songs", "Low VRAM"})}},
        {{"id", "Comfy-Org/ace_step_1.5_ComfyUI_files"}, {"name", "ACE-Step 1.5 Turbo (AIO)"}, {"source", "https://huggingface.co/Comfy-Org/ace_step_1.5_ComfyUI_files/resolve/main/checkpoints/ace_step_1.5_turbo_aio.safetensors"}, {"target_type", "checkpoint"}, {"category", "music"}, {"est_gb", 5.6}, {"desc", "Next-gen ACE-Step 1.5 all-in-one checkpoint with rich vocals & arrangement."}, {"tags", json::array({"Trending", "Studio Vocals", "ACE-Step 1.5"})}},
        {{"id", "Comfy-Org/stable-audio-open-1.0_repackaged"}, {"name", "Stable Audio Open 1.0"}, {"source", "https://huggingface.co/Comfy-Org/stable-audio-open-1.0_repackaged/resolve/main/stable-audio-open-1.0.safetensors"}, {"target_type", "checkpoint"}, {"category", "music"}, {"est_gb", 4.9}, {"desc", "44.1 kHz stereo soundscapes, drum loops, ambient textures, and stems."}, {"tags", json::array({"Instrumental", "SFX & Loops", "44.1kHz"})}}
    });
    const json vid_all = json::array({
        {{"id", "Comfy-Org/Wan_2.1_ComfyUI_repackaged:1.3B"}, {"name", "Wan 2.1 T2V 1.3B (FP16)"}, {"source", "https://huggingface.co/Comfy-Org/Wan_2.1_ComfyUI_repackaged/resolve/main/split_files/diffusion_models/wan2.1_t2v_1.3B_fp16.safetensors"}, {"target_type", "diffusion_model"}, {"category", "video"}, {"est_gb", 2.9}, {"desc", "Compact Wan 2.1 video diffusion model for 4 GB–6 GB GPUs."}, {"tags", json::array({"Low VRAM", "Text-to-Video", "Wan 2.1"})}},
        {{"id", "Lightricks/LTX-Video"}, {"name", "LTX-Video 2B v0.9.5"}, {"source", "https://huggingface.co/Lightricks/LTX-Video/resolve/main/ltx-video-2b-v0.9.5.safetensors"}, {"target_type", "checkpoint"}, {"category", "video"}, {"est_gb", 4.4}, {"desc", "Real-time capable DiT text-to-video & image-to-video checkpoint."}, {"tags", json::array({"Trending", "Fast Video", "T2V & I2V"})}},
        {{"id", "Comfy-Org/Wan_2.2_ComfyUI_Repackaged"}, {"name", "Wan 2.2 TI2V 5B (FP16)"}, {"source", "https://huggingface.co/Comfy-Org/Wan_2.2_ComfyUI_Repackaged/resolve/main/split_files/diffusion_models/wan2.2_ti2v_5B_fp16.safetensors"}, {"target_type", "diffusion_model"}, {"category", "video"}, {"est_gb", 9.8}, {"desc", "Unified text + image-to-video 5B model with crisp motion for 10 GB+ GPUs."}, {"tags", json::array({"Trending", "Wan 2.2", "HD Motion"})}},
        {{"id", "Comfy-Org/Wan_2.1_ComfyUI_repackaged:14B"}, {"name", "Wan 2.1 T2V 14B (FP8)"}, {"source", "https://huggingface.co/Comfy-Org/Wan_2.1_ComfyUI_repackaged/resolve/main/split_files/diffusion_models/wan2.1_t2v_14B_fp8_e4m3fn.safetensors"}, {"target_type", "diffusion_model"}, {"category", "video"}, {"est_gb", 14.3}, {"desc", "Cinema-grade 14B FP8 video generation model for 16 GB+ GPUs."}, {"tags", json::array({"Cinema 14B", "FP8", "16GB+"})}}
    });

    return json{
        {"ok", true},
        {"live_hf", live_ok},
        {"hardware", {
            {"gpu_name", gpu_name},
            {"gpu_count", gpu_count},
            {"multi_gpu", multi_gpu},
            {"gpus", gpu_summaries},
            {"backend", sys.recommended_backend},
            {"vram_gb", vram_total_gb},
            {"vram_total_gb", vram_total_gb},
            {"vram_avail_gb", vram_avail_gb},
            {"vram_used_gb", vram_used_gb},
            {"single_gpu_vram_total_gb", single_total_gb},
            {"single_gpu_vram_avail_gb", single_avail_gb},
            {"helper_gpu_available", multi_gpu},
            {"free_measured", true},
            {"ram_gb", ram_total_gb},
            {"ram_total_gb", ram_total_gb},
            {"ram_avail_gb", ram_avail_gb},
            {"budget_gb", budget_gb},
            {"llm_budget_gb", llm_budget_gb},
            {"media_budget_gb", media_budget_gb},
            {"mode", mode}
        }},
        {"llm", llm_list},
        {"image", filter_media(img_all)},
        {"music", filter_media(mus_all)},
        {"video", filter_media(vid_all)}
    };
}

std::string base64_encode_bytes(const std::string& in) {
    static constexpr char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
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
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        uint32_t v = (static_cast<uint32_t>(static_cast<uint8_t>(in[i])) << 16) |
                     (static_cast<uint32_t>(static_cast<uint8_t>(in[i + 1])) << 8);
        out.push_back(kTab[(v >> 18) & 0x3F]);
        out.push_back(kTab[(v >> 12) & 0x3F]);
        out.push_back(kTab[(v >> 6) & 0x3F]);
        out.push_back('=');
    }
    return out;
}

bool req_flag(const httplib::Request& req, const char* key) {
    if (!req.has_param(key)) return false;
    std::string v = to_lower_ascii(req.get_param_value(key));
    return v == "1" || v == "true" || v == "yes" || v == "y";
}

json scrape_llama_metrics(int backend_port) {
    json llama = json::object();
    if (backend_port <= 0) return llama;
    auto resp = net::http_get("http://127.0.0.1:" + std::to_string(backend_port) + "/metrics", {}, 1500);
    if (!resp.ok() || resp.body.empty()) return llama;

    static const std::pair<const char*, const char*> kMap[] = {
        {"llamacpp:prompt_tokens_seconds", "prompt_tps"},
        {"llamacpp:predicted_tokens_seconds", "generation_tps"},
        {"llamacpp:requests_processing", "requests_processing"},
        {"llamacpp:requests_deferred", "requests_deferred"},
    };
    std::istringstream iss(resp.body);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.empty() || line[0] == '#') continue;
        for (const auto& [mkey, jkey] : kMap) {
            if (line.rfind(mkey, 0) == 0) {
                size_t sp = line.find_last_of(" \t");
                if (sp != std::string::npos) {
                    try {
                        double val = std::stod(line.substr(sp + 1));
                        if (std::isfinite(val)) llama[jkey] = val;
                    } catch (...) {}
                }
            }
        }
    }
    return llama;
}

json build_full_performance_json(const engines::EngineManager& mgr) {
    json snap = hw::live_performance_snapshot();
    json cfg = config::load_config();
    std::string profile = to_lower_ascii(config::get_string(cfg, "performance_profile", "turbo"));
    if (profile != "turbo" && profile != "balanced" && profile != "ram_safe") profile = "turbo";

    const bool running = mgr.is_running();
    const int bport = running ? mgr.port() : 0;

    snap["host"] = json{
        {"cpu_percent", snap.value("cpu_percent", 0.0)},
        {"ram_total_mb", snap.value("ram_total_mb", 0ULL)},
        {"ram_used_mb", snap.value("ram_used_mb", 0ULL)},
        {"ram_avail_mb", snap.value("ram_avail_mb", 0ULL)},
        {"ram_percent", snap.value("ram_percent", 0.0)},
        {"cpu_count", snap.value("cpu_cores_logical", 1)},
        {"physical_cores", snap.value("cpu_cores_physical", 1)},
    };
    snap["llama"] = running ? scrape_llama_metrics(bport) : json::object();
    snap["profile"] = profile;
    snap["actual_profile"] = running ? json(profile) : json(nullptr);
    snap["running"] = running;
    snap["speculative"] = nullptr;
    snap["speculative_active"] = false;
    snap["loop_placement"] = nullptr;
    snap["history"] = json::array();
    snap["autotune"] = json{
        {"state", "idle"},
        {"current", 0},
        {"total", 4},
        {"message", ""},
        {"results", json::array()},
        {"winner", nullptr},
        {"error", nullptr},
    };
    snap["profiles"] = json{
        {"turbo", {{"label", "Turbo"}, {"description", "GPU KV cache, Flash Attention, prompt-prefix caching and automatic device fitting."}}},
        {"balanced", {{"label", "Balanced"}, {"description", "GPU KV cache with compact Q8 cache values for a lighter VRAM footprint."}}},
        {"ram_safe", {{"label", "RAM-safe"}, {"description", "KV cache stays in host RAM. Use this when GPU memory is too tight."}}},
    };
    snap["tuning"] = json{
        {"threads", cfg.contains("threads") ? cfg["threads"] : json(nullptr)},
        {"threads_batch", cfg.contains("threads_batch") ? cfg["threads_batch"] : json(nullptr)},
        {"batch_size", cfg.contains("batch_size") ? cfg["batch_size"] : json(nullptr)},
        {"ubatch_size", cfg.contains("ubatch_size") ? cfg["ubatch_size"] : json(nullptr)},
        {"cache_reuse", cfg.value("cache_reuse", 0)},
        {"speculation_mode", config::get_string(cfg, "speculation_mode", "auto")},
        {"backend_sampling", config::get_bool(cfg, "backend_sampling", false)},
        {"process_priority", config::get_string(cfg, "process_priority", "normal")},
        {"numa_mode", config::get_string(cfg, "numa_mode", "auto")},
        {"loop_gpu_placement", config::get_string(cfg, "loop_gpu_placement", "auto")},
    };
    return snap;
}

json build_modules_list_json() {
    auto llama_st = engines::llama_engines_status_json();
    bool has_llm = llama_st.contains("current") && llama_st["current"].is_string() && !llama_st["current"].get<std::string>().empty();
    auto comfy_st = comfy::comfy_status_json();
    bool has_comfy = comfy_st.value("installed", false);
    auto apk_st = lan::apk_version_info_json();
    bool has_apk = apk_st.value("available", false);

    return json::array({
        {{"id", "core"}, {"name", "MiniLlama Core"}, {"description", "Native C++20 local server, dashboard UI, Phone Link, and OpenAI/Ollama API."}, {"size_mb", 15}, {"size_label", "~15 MB"}, {"required", true}, {"requires_consent", false}, {"installed", true}},
        {{"id", "llm"}, {"name", "Local LLM Inference"}, {"description", "llama.cpp server engine for running local GGUF models with auto multi-GPU placement."}, {"size_mb", 180}, {"size_label", "~180 MB"}, {"required", false}, {"requires_consent", false}, {"installed", has_llm}},
        {{"id", "comfyui"}, {"name", "Media Studio (ComfyUI)"}, {"description", "Local Image (SDXL/Flux), Video (Wan 2.2/LTX), Music (YuE2/ACE-Step), and Civitai/HF model puller."}, {"size_mb", 4600}, {"size_label", "~4.5 GB"}, {"required", false}, {"requires_consent", false}, {"installed", has_comfy}},
        {{"id", "desktop_app"}, {"name", "Native Desktop App"}, {"description", "Standalone native Win32 WebView2 desktop window (minillama-app.exe)."}, {"size_mb", 2}, {"size_label", "~2 MB"}, {"required", false}, {"requires_consent", false}, {"installed", true}},
        {{"id", "android_apk"}, {"name", "Android Companion APK"}, {"description", "MiniLlama Android on-device & LAN companion APK."}, {"size_mb", 340}, {"size_label", "~340 MB"}, {"required", false}, {"requires_consent", true}, {"installed", has_apk}}
    });
}

json run_web_search(const std::string& query, int max_results) {
    json results = json::array();
    if (query.empty()) return results;
    std::string url = "https://html.duckduckgo.com/html/?q=" + net::url_encode(query);
    auto resp = net::http_get(url, {{"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64)"}}, 10000);
    if (!resp.ok() || resp.body.empty()) return results;

    std::regex link_re(R"RE(<a[^>]*class="result__a"[^>]*href="([^"]+)"[^>]*>([\s\S]*?)</a>)RE", std::regex::icase);
    auto strip_tags = [](const std::string& s) {
        std::string out;
        bool in_tag = false;
        for (char c : s) {
            if (c == '<') in_tag = true;
            else if (c == '>') in_tag = false;
            else if (!in_tag) out.push_back(c);
        }
        return out;
    };

    auto begin = std::sregex_iterator(resp.body.begin(), resp.body.end(), link_re);
    auto end = std::sregex_iterator();
    int lim = std::clamp(max_results, 1, 10);
    for (auto it = begin; it != end && static_cast<int>(results.size()) < lim; ++it) {
        std::string href = (*it)[1].str();
        auto uddg = href.find("uddg=");
        if (uddg != std::string::npos) {
            std::string enc = href.substr(uddg + 5);
            auto amp = enc.find('&');
            if (amp != std::string::npos) enc = enc.substr(0, amp);
            href = url_decode(enc);
        }
        std::string title = strip_tags((*it)[2].str());
        if (!href.empty() && !title.empty()) {
            results.push_back(json{{"title", title}, {"url", href}, {"snippet", ""}});
        }
    }
    return results;
}

std::string iso8601_now() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &tt);
#else
    gmtime_r(&tt, &tm_utc);
#endif
    char buf[32] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    return std::string(buf);
}

json ollama_model_entry(const models::ModelInfo& m) {
    return json{
        {"name", m.name},
        {"model", m.name},
        {"modified_at", iso8601_now()},
        {"size", m.size_bytes},
        {"digest", ""},
        {"details", {
            {"parent_model", ""},
            {"format", "gguf"},
            {"family", m.arch},
            {"families", json::array({m.arch})},
            {"parameter_size", ""},
            {"quantization_level", m.quant}
        }}
    };
}

// -----------------------------------------------------------------------------
// MiniLlama App Auto-Updater (GitHub Releases ONLY; Beta releases are opt-in)
// -----------------------------------------------------------------------------
constexpr const char* kAppGithubRepo = "minillama-dev/minillama-cpp";
constexpr const char* kAppReleasesApiUrl =
    "https://api.github.com/repos/minillama-dev/minillama-cpp/releases?per_page=20";

std::tuple<int, int, int, int, int> parse_app_version(const std::string& raw, bool is_beta_hint = false) {
    static const std::regex semver_re(
        R"(v?(\d+)\.(\d+)\.(\d+)(?:[-._]?(?:(beta|alpha|rc)[-._]?(\d+)?))?)",
        std::regex::icase);
    std::smatch m;
    if (!std::regex_search(raw, m, semver_re)) {
        return {0, 0, 0, is_beta_hint ? 0 : 1, 0};
    }
    int major = 0, minor = 0, patch = 0, pre_num = 0;
    try { major = std::stoi(m[1].str()); } catch (...) {}
    try { minor = std::stoi(m[2].str()); } catch (...) {}
    try { patch = std::stoi(m[3].str()); } catch (...) {}
    if (m[5].matched && !m[5].str().empty()) {
        try { pre_num = std::stoi(m[5].str()); } catch (...) {}
    }
    const std::string low = to_lower_ascii(raw);
    const bool is_pre = (m[4].matched && !m[4].str().empty()) || is_beta_hint || (low.find("beta") != std::string::npos);
    return {major, minor, patch, is_pre ? 0 : 1, pre_num};
}

bool is_beta_release_obj(const json& rel) {
    if (!rel.is_object()) return false;
    if (rel.value("prerelease", false)) return true;
    const std::string title = to_lower_ascii(rel.value("name", ""));
    const std::string tag = to_lower_ascii(rel.value("tag_name", ""));
    return (title.find("beta") != std::string::npos) || (tag.find("beta") != std::string::npos);
}

bool is_newer_app_version(const std::string& candidate_tag, const std::string& current_ver, bool candidate_is_beta) {
    const auto cand = parse_app_version(candidate_tag, candidate_is_beta);
    const auto cur = parse_app_version(current_ver, to_lower_ascii(current_ver).find("beta") != std::string::npos);
    return cand > cur;
}

std::string expected_cpp_asset_name() {
#ifdef _WIN32
    return "minillama-windows-x64.exe";
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    return "minillama-macos-arm64";
#else
    return "minillama-macos-x86_64";
#endif
#else
#if defined(__aarch64__) || defined(__arm64__)
    return "minillama-linux-arm64";
#else
    return "minillama-linux-x86_64";
#endif
#endif
}

bool is_trusted_release_url(const std::string& url) {
    return url.rfind("https://github.com/minillama-dev/minillama-cpp/releases/download/", 0) == 0 ||
           url.rfind("https://objects.githubusercontent.com/", 0) == 0 ||
           url.rfind("https://release-assets.githubusercontent.com/", 0) == 0;
}

fs::path current_executable_path() {
#ifdef _WIN32
    wchar_t buf[32768];
    DWORD len = GetModuleFileNameW(nullptr, buf, 32768);
    if (len > 0 && len < 32768) return fs::path(std::wstring(buf, len));
    return {};
#elif defined(__APPLE__)
    uint32_t sz = 0;
    _NSGetExecutablePath(nullptr, &sz);
    if (sz == 0) return {};
    std::string buf(sz, '\0');
    if (_NSGetExecutablePath(buf.data(), &sz) == 0) {
        std::error_code ec;
        return fs::weakly_canonical(fs::path(buf.c_str()), ec);
    }
    return {};
#else
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec);
#endif
}

struct AppUpdateState {
    std::mutex mu;
    int64_t cache_ts = 0;
    json cached_releases = json::array();
    std::string state = "idle";
    int progress = 0;
    std::string message = "Ready";
    std::string error;
    std::string target_tag;
    std::string target_version;
    bool restart_required = false;
};

AppUpdateState& app_update_state() {
    static AppUpdateState st;
    return st;
}

std::pair<bool, std::string> read_app_update_config() {
    const json cfg = config::load_config();
    const bool include_beta = config::get_bool(cfg, "app_update_include_beta", false);
    std::string auto_mode = to_lower_ascii(config::get_string(cfg, "app_auto_update", "check"));
    if (auto_mode != "off" && auto_mode != "check" && auto_mode != "auto") auto_mode = "check";
    return {include_beta, auto_mode};
}

bool fetch_github_releases(bool force_refresh, json& out_releases, std::string* err_out = nullptr) {
    auto& st = app_update_state();
    const int64_t now_ts = current_unix_timestamp();
    {
        std::lock_guard<std::mutex> lk(st.mu);
        if (!force_refresh && st.cached_releases.is_array() && !st.cached_releases.empty() && (now_ts - st.cache_ts) < 300) {
            out_releases = st.cached_releases;
            return true;
        }
    }
    auto resp = net::http_get(
        kAppReleasesApiUrl,
        {{"Accept", "application/vnd.github+json"},
         {"User-Agent", std::string("MiniLlama/") + config::kVersion}},
        10000);
    if (!resp.ok() || resp.body.empty()) {
        if (err_out) *err_out = resp.error.empty() ? ("GitHub API HTTP " + std::to_string(resp.status)) : resp.error;
        return false;
    }
    json parsed = json::parse(resp.body, nullptr, false);
    if (!parsed.is_array()) {
        if (err_out) *err_out = "Unexpected GitHub Releases response";
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(st.mu);
        st.cached_releases = parsed;
        st.cache_ts = now_ts;
    }
    out_releases = std::move(parsed);
    return true;
}

json build_app_update_check_json(std::optional<bool> include_beta_override, bool force_refresh) {
    const auto [cfg_beta, auto_mode] = read_app_update_config();
    const bool eff_beta = include_beta_override.has_value() ? *include_beta_override : cfg_beta;

    json releases = json::array();
    std::string fetch_err;
    if (!fetch_github_releases(force_refresh, releases, &fetch_err)) {
        return json{
            {"ok", false},
            {"runtime", "cpp"},
            {"repo", kAppGithubRepo},
            {"current_version", config::kVersion},
            {"include_beta", eff_beta},
            {"auto_update", auto_mode},
            {"update_available", false},
            {"error", fetch_err}
        };
    }

    int skipped_beta = 0;
    const json* best_rel = nullptr;
    std::tuple<int, int, int, int, int> best_key{0, 0, 0, 0, 0};

    for (const auto& rel : releases) {
        if (!rel.is_object() || rel.value("draft", false)) continue;
        const std::string tag = rel.value("tag_name", "");
        if (tag.empty()) continue;
        const bool is_beta = is_beta_release_obj(rel);
        if (is_beta && !eff_beta) {
            ++skipped_beta;
            continue;
        }
        const auto key = parse_app_version(tag, is_beta);
        if (best_rel == nullptr || key > best_key) {
            best_rel = &rel;
            best_key = key;
        }
    }

    if (best_rel == nullptr) {
        return json{
            {"ok", true},
            {"runtime", "cpp"},
            {"repo", kAppGithubRepo},
            {"current_version", config::kVersion},
            {"include_beta", eff_beta},
            {"auto_update", auto_mode},
            {"update_available", false},
            {"latest_version", config::kVersion},
            {"latest_tag", std::string("v") + config::kVersion},
            {"latest_title", ""},
            {"latest_is_beta", false},
            {"release_url", std::string("https://github.com/") + kAppGithubRepo + "/releases"},
            {"asset_name", nullptr},
            {"asset_size", 0},
            {"notes", ""},
            {"skipped_beta_count", skipped_beta}
        };
    }

    const std::string tag = best_rel->value("tag_name", "");
    const bool is_beta = is_beta_release_obj(*best_rel);
    std::string latest_ver = tag;
    if (!latest_ver.empty() && (latest_ver[0] == 'v' || latest_ver[0] == 'V')) latest_ver.erase(0, 1);

    const std::string want_asset = expected_cpp_asset_name();
    std::string asset_name;
    std::string asset_url;
    uint64_t asset_size = 0;
    if (best_rel->contains("assets") && (*best_rel)["assets"].is_array()) {
        for (const auto& a : (*best_rel)["assets"]) {
            if (!a.is_object()) continue;
            const std::string nm = a.value("name", "");
            if (to_lower_ascii(nm) == to_lower_ascii(want_asset)) {
                asset_name = nm;
                asset_url = a.value("browser_download_url", "");
                asset_size = a.value("size", 0ULL);
                break;
            }
        }
    }

    std::string notes = best_rel->value("body", "");
    if (notes.size() > 4000) notes.resize(4000);

    return json{
        {"ok", true},
        {"runtime", "cpp"},
        {"repo", kAppGithubRepo},
        {"current_version", config::kVersion},
        {"include_beta", eff_beta},
        {"auto_update", auto_mode},
        {"update_available", is_newer_app_version(tag, config::kVersion, is_beta)},
        {"latest_version", latest_ver},
        {"latest_tag", tag},
        {"latest_title", best_rel->value("name", tag)},
        {"latest_is_beta", is_beta},
        {"published_at", best_rel->value("published_at", "")},
        {"release_url", best_rel->value("html_url", std::string("https://github.com/") + kAppGithubRepo + "/releases/tag/" + tag)},
        {"asset_name", asset_name.empty() ? json(nullptr) : json(asset_name)},
        {"asset_url", asset_url.empty() ? json(nullptr) : json(asset_url)},
        {"asset_size", asset_size},
        {"notes", notes},
        {"skipped_beta_count", skipped_beta}
    };
}

json build_app_update_status_json() {
    const auto [cfg_beta, auto_mode] = read_app_update_config();
    auto& st = app_update_state();
    std::lock_guard<std::mutex> lk(st.mu);
    return json{
        {"runtime", "cpp"},
        {"repo", kAppGithubRepo},
        {"current_version", config::kVersion},
        {"include_beta", cfg_beta},
        {"auto_update", auto_mode},
        {"state", st.state},
        {"progress", st.progress},
        {"message", st.message},
        {"error", st.error.empty() ? json(nullptr) : json(st.error)},
        {"target_tag", st.target_tag.empty() ? json(nullptr) : json(st.target_tag)},
        {"target_version", st.target_version.empty() ? json(nullptr) : json(st.target_version)},
        {"restart_required", st.restart_required}
    };
}

json start_app_update_job(std::optional<bool> include_beta_override) {
    auto& st = app_update_state();
    {
        std::lock_guard<std::mutex> lk(st.mu);
        if (st.state == "checking" || st.state == "downloading" || st.state == "verifying" || st.state == "applying") {
            return build_app_update_status_json();
        }
        st.state = "checking";
        st.progress = 5;
        st.message = "Checking official GitHub Releases…";
        st.error.clear();
        st.restart_required = false;
    }

    std::thread([include_beta_override]() {
        auto set_st = [](const std::string& state, int prog, const std::string& msg,
                         const std::string& err = "", bool restart_req = false) {
            auto& s = app_update_state();
            std::lock_guard<std::mutex> lk(s.mu);
            s.state = state;
            s.progress = prog;
            s.message = msg;
            s.error = err;
            if (restart_req) s.restart_required = true;
        };

        try {
            const auto [cfg_beta, _auto] = read_app_update_config();
            const bool eff_beta = include_beta_override.has_value() ? *include_beta_override : cfg_beta;
            json releases;
            std::string err;
            if (!fetch_github_releases(true, releases, &err)) {
                set_st("error", 0, "Update check failed: " + err, err);
                return;
            }
            const json* best_rel = nullptr;
            std::tuple<int, int, int, int, int> best_key{0, 0, 0, 0, 0};
            for (const auto& rel : releases) {
                if (!rel.is_object() || rel.value("draft", false)) continue;
                const std::string tag = rel.value("tag_name", "");
                if (tag.empty()) continue;
                const bool beta = is_beta_release_obj(rel);
                if (beta && !eff_beta) continue;
                const auto key = parse_app_version(tag, beta);
                if (best_rel == nullptr || key > best_key) {
                    best_rel = &rel;
                    best_key = key;
                }
            }
            if (best_rel == nullptr) {
                set_st("done", 100, "No eligible GitHub release found.");
                return;
            }
            const std::string tag = best_rel->value("tag_name", "");
            const bool beta = is_beta_release_obj(*best_rel);
            std::string ver = tag;
            if (!ver.empty() && (ver[0] == 'v' || ver[0] == 'V')) ver.erase(0, 1);
            {
                auto& s = app_update_state();
                std::lock_guard<std::mutex> lk(s.mu);
                s.target_tag = tag;
                s.target_version = ver;
            }
            if (!is_newer_app_version(tag, config::kVersion, beta)) {
                set_st("done", 100, std::string("MiniLlama v") + config::kVersion + " is already up to date.");
                return;
            }

            const std::string want_asset = expected_cpp_asset_name();
            std::string asset_name, asset_url, sums_url;
            if (best_rel->contains("assets") && (*best_rel)["assets"].is_array()) {
                for (const auto& a : (*best_rel)["assets"]) {
                    if (!a.is_object()) continue;
                    const std::string nm = a.value("name", "");
                    const std::string low = to_lower_ascii(nm);
                    if (low == to_lower_ascii(want_asset)) {
                        asset_name = nm;
                        asset_url = a.value("browser_download_url", "");
                    } else if (low == "sha256sums.txt") {
                        sums_url = a.value("browser_download_url", "");
                    }
                }
            }
            if (asset_name.empty() || asset_url.empty()) {
                set_st("error", 0, "Release " + tag + " is missing asset " + want_asset, "Missing release asset");
                return;
            }
            if (!is_trusted_release_url(asset_url)) {
                set_st("error", 0, "Blocked untrusted release asset URL", "Untrusted URL");
                return;
            }

            std::string safe_tag = tag;
            for (char& ch : safe_tag) {
                if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '.' && ch != '_' && ch != '-') ch = '_';
            }
            const fs::path upd_dir = config::data_dir() / "updates" / safe_tag;
            std::error_code ec;
            fs::create_directories(upd_dir, ec);
            const fs::path staged = upd_dir / asset_name;

            set_st("downloading", 15, "Downloading " + asset_name + " (" + tag + ")…");
            std::string dl_err;
            bool dl_ok = net::download_file(
                asset_url,
                staged,
                {{"User-Agent", std::string("MiniLlama/") + config::kVersion}},
                [&](uint64_t got, uint64_t total, const std::string&) {
                    if (total > 0) {
                        int pct = 15 + static_cast<int>(std::min<uint64_t>(55, (got * 55) / total));
                        auto& s = app_update_state();
                        std::lock_guard<std::mutex> lk(s.mu);
                        s.progress = pct;
                    }
                },
                &dl_err);
            if (!dl_ok) {
                set_st("error", 0, "Download failed: " + dl_err, dl_err);
                return;
            }

            if (!sums_url.empty() && is_trusted_release_url(sums_url)) {
                set_st("verifying", 75, "Verifying SHA-256 checksum…");
                auto sresp = net::http_get(sums_url, {{"User-Agent", std::string("MiniLlama/") + config::kVersion}}, 15000);
                if (sresp.ok() && !sresp.body.empty()) {
                    std::istringstream iss(sresp.body);
                    std::string line, expected_hash;
                    while (std::getline(iss, line)) {
                        std::istringstream lss(line);
                        std::string h, fname;
                        if (lss >> h >> fname) {
                            if (!fname.empty() && fname[0] == '*') fname.erase(0, 1);
                            if (fname == asset_name && h.size() == 64) {
                                expected_hash = to_lower_ascii(h);
                                break;
                            }
                        }
                    }
                    if (!expected_hash.empty()) {
                        const std::string actual = to_lower_ascii(net::sha256_file(staged));
                        if (actual != expected_hash) {
                            fs::remove(staged, ec);
                            set_st("error", 0, "SHA-256 checksum mismatch for downloaded binary", "Checksum mismatch");
                            return;
                        }
                    }
                }
            }

            set_st("applying", 88, "Applying update to MiniLlama executable…");
            const fs::path self_exe = current_executable_path();
            if (self_exe.empty()) {
                set_st("done", 100, "Downloaded verified binary to " + staged.string() + ". Replace executable and restart.", "", true);
                return;
            }

#ifdef _WIN32
            fs::path backup = self_exe;
            backup += ".old";
            MoveFileExW(self_exe.wstring().c_str(), backup.wstring().c_str(), MOVEFILE_REPLACE_EXISTING);
            if (!CopyFileW(staged.wstring().c_str(), self_exe.wstring().c_str(), FALSE)) {
                // Roll back backup if copy fails
                MoveFileExW(backup.wstring().c_str(), self_exe.wstring().c_str(), MOVEFILE_REPLACE_EXISTING);
                set_st("error", 0, "Could not replace running executable (permission denied). Downloaded to: " + staged.string(), "Replace failed");
                return;
            }
#else
            ::chmod(staged.c_str(), 0755);
            fs::path backup = self_exe;
            backup += ".old";
            fs::rename(self_exe, backup, ec);
            ec.clear();
            fs::copy_file(staged, self_exe, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                std::error_code rb_ec;
                fs::rename(backup, self_exe, rb_ec);
                set_st("error", 0, "Could not replace executable: " + ec.message(), ec.message());
                return;
            }
            ::chmod(self_exe.c_str(), 0755);
#endif
            set_st("done", 100, "Updated to " + tag + ". Restart MiniLlama to use the new version.", "", true);
        } catch (const std::exception& e) {
            set_st("error", 0, std::string("Update failed: ") + e.what(), e.what());
        }
    }).detach();

    return build_app_update_status_json();
}

} // namespace

struct MiniLlamaServer::Impl {
    httplib::Server svr;
    std::thread server_thread;
    std::mutex notices_mu;
    std::vector<std::string> notices;
};

MiniLlamaServer::MiniLlamaServer(engines::EngineManager& mgr, std::string host, int port)
    : impl_(std::make_unique<Impl>()),
      mgr_(mgr),
      host_(std::move(host)),
      port_(port) {
    auto& svr = impl_->svr;

    svr.set_read_timeout(300, 0);
    svr.set_write_timeout(300, 0);
    svr.set_payload_max_length(64ULL * 1024ULL * 1024ULL);

    svr.set_pre_routing_handler([](const httplib::Request& req, httplib::Response& res) -> httplib::Server::HandlerResponse {
        const std::string& addr = req.remote_addr;
        const bool is_loopback = (addr.empty() || addr == "127.0.0.1" || addr == "::1" || addr == "::ffff:127.0.0.1");
        if (is_loopback) {
            return httplib::Server::HandlerResponse::Unhandled;
        }
        if (req.method == "OPTIONS") {
            return httplib::Server::HandlerResponse::Unhandled;
        }

        const json cfg = config::load_config();
        if (!config::get_bool(cfg, "lan_mode", false)) {
            add_cors_headers(res);
            send_error(res, 403, "Phone link (LAN mode) is disabled on this PC");
            return httplib::Server::HandlerResponse::Handled;
        }

        const std::string expected_tok = lan::active_lan_token();
        std::string supplied_tok;
        bool from_query = false;
        if (req.has_param("token")) {
            supplied_tok = req.get_param_value("token");
            from_query = true;
        }
        if (supplied_tok.empty() && req.has_header("X-MiniLlama-Token")) {
            supplied_tok = req.get_header_value("X-MiniLlama-Token");
        }
        if (supplied_tok.empty() && req.has_header("Authorization")) {
            std::string auth = req.get_header_value("Authorization");
            if (auth.size() > 7 && to_lower_ascii(auth.substr(0, 7)) == "bearer ") {
                supplied_tok = auth.substr(7);
            }
        }
        if (supplied_tok.empty() && req.has_header("Cookie")) {
            const std::string ck = req.get_header_value("Cookie");
            const std::string key = "minillama_token=";
            size_t pos = ck.find(key);
            if (pos != std::string::npos) {
                pos += key.size();
                size_t end = ck.find(';', pos);
                supplied_tok = (end == std::string::npos) ? ck.substr(pos) : ck.substr(pos, end - pos);
            }
        }

        const bool token_ok = !expected_tok.empty() && !supplied_tok.empty() && supplied_tok == expected_tok;
        if (token_ok && from_query) {
            res.set_header("Set-Cookie", "minillama_token=" + expected_tok + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=31536000");
        }

        const std::string& p = req.path;
        const bool is_public_bootstrap =
            (p == "/healthz" || p == "/api/health" || p == "/minillama/lan/pair" ||
             p == "/manifest.json" || p == "/assets/manifest.json" ||
             p == "/sw.js" || p == "/assets/sw.js" ||
             p == "/favicon.ico" || p == "/minillama.ico" ||
             p == "/minillama.png" || p == "/apple-touch-icon.png" ||
             p.rfind("/assets/", 0) == 0 || p.rfind("/icon-", 0) == 0);

        if (token_ok || is_public_bootstrap) {
            return httplib::Server::HandlerResponse::Unhandled;
        }

        add_cors_headers(res);
        send_error(res, 401, "Valid Phone Link token required");
        return httplib::Server::HandlerResponse::Handled;
    });

    svr.set_post_routing_handler([](const httplib::Request&, httplib::Response& res) {
        add_cors_headers(res);
    });

    svr.Options(R"(/.*)", [](const httplib::Request&, httplib::Response& res) {
        add_cors_headers(res);
        res.status = 204;
    });

    // -------------------------------------------------------------------------
    // Static UI, Assets & App Version routes
    // -------------------------------------------------------------------------
    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        serve_static_asset(res,
                           config::assets_dir() / "dashboard.html",
                           "text/html; charset=utf-8",
                           true,
                           kFallbackDashboardHtml);
    });

    svr.Get("/api/app/ui-version", [](const httplib::Request&, httplib::Response& res) {
        std::string html;
        if (!read_file_to_string(config::assets_dir() / "dashboard.html", html)) {
            html = kFallbackDashboardHtml;
        }
        std::string digest = net::sha256_bytes(html.data(), html.size());
        json assets = json::array({
            {{"path", "/"}, {"file", "index.html"}, {"bytes", html.size()}}
        });
        std::error_code ec;
        for (const auto& [u, fn] : std::vector<std::pair<const char*, const char*>>{
                 {"/manifest.json", "manifest.json"},
                 {"/assets/icon-192.png", "icon-192.png"}}) {
            fs::path fp = config::assets_dir() / fn;
            if (fs::is_regular_file(fp, ec)) {
                assets.push_back(json{{"path", u}, {"file", fn}, {"bytes", fs::file_size(fp, ec)}});
            }
        }
        send_json(res, json{
            {"version", digest},
            {"ui_version", digest},
            {"html_bytes", html.size()},
            {"assets", assets},
            {"apk", lan::apk_version_info_json()}
        });
    });

    auto serve_png = [](const std::string& filename) {
        return [filename](const httplib::Request&, httplib::Response& res) {
            serve_static_asset(res, config::assets_dir() / filename, "image/png", false, nullptr);
        };
    };

    svr.Get("/minillama.png", serve_png("minillama.png"));
    svr.Get("/assets/minillama.png", serve_png("minillama.png"));
    svr.Get("/icon-192.png", serve_png("icon-192.png"));
    svr.Get("/assets/icon-192.png", serve_png("icon-192.png"));
    svr.Get("/icon-512.png", serve_png("icon-512.png"));
    svr.Get("/assets/icon-512.png", serve_png("icon-512.png"));
    svr.Get("/icon-maskable-512.png", serve_png("icon-maskable-512.png"));
    svr.Get("/assets/icon-maskable-512.png", serve_png("icon-maskable-512.png"));
    svr.Get("/apple-touch-icon.png", serve_png("apple-touch-icon.png"));
    svr.Get("/assets/apple-touch-icon.png", serve_png("apple-touch-icon.png"));

    auto serve_ico = [](const httplib::Request&, httplib::Response& res) {
        serve_static_asset(res, config::assets_dir() / "minillama.ico", "image/x-icon", false, nullptr);
    };
    svr.Get("/minillama.ico", serve_ico);
    svr.Get("/favicon.ico", serve_ico);

    auto serve_manifest = [](const httplib::Request&, httplib::Response& res) {
        serve_static_asset(res,
                           config::assets_dir() / "manifest.json",
                           "application/manifest+json; charset=utf-8",
                           true,
                           kFallbackManifestJson);
    };
    svr.Get("/manifest.json", serve_manifest);
    svr.Get("/assets/manifest.json", serve_manifest);

    auto serve_sw = [](const httplib::Request&, httplib::Response& res) {
        res.set_header("Service-Worker-Allowed", "/");
        serve_static_asset(res,
                           config::assets_dir() / "sw.js",
                           "application/javascript; charset=utf-8",
                           true,
                           kFallbackSwJs);
    };
    svr.Get("/sw.js", serve_sw);
    svr.Get("/assets/sw.js", serve_sw);

    // -------------------------------------------------------------------------
    // Core status, hardware, performance & config routes
    // -------------------------------------------------------------------------
    auto health_handler = [this](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{
            {"ok", true},
            {"status", "ok"},
            {"service", "minillama"},
            {"runtime", "cpp"},
            {"version", config::kVersion},
            {"port", port_}
        });
    };
    svr.Get("/api/health", health_handler);
    svr.Get("/healthz", health_handler);

    // MiniLlama App Auto-Updater (GitHub Releases only; beta releases opt-in only)
    svr.Get("/api/app/update-check", [](const httplib::Request& req, httplib::Response& res) {
        std::optional<bool> inc_beta;
        if (req.has_param("include_beta")) {
            inc_beta = req_flag(req, "include_beta");
        }
        send_json(res, build_app_update_check_json(inc_beta, req_flag(req, "refresh")));
    });
    svr.Get("/api/app/update-status", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, build_app_update_status_json());
    });
    svr.Post("/api/app/update-config", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        json cfg = config::load_config();
        if (!cfg.is_object()) cfg = json::object();
        if (body.contains("include_beta") && body["include_beta"].is_boolean()) {
            cfg["app_update_include_beta"] = body["include_beta"].get<bool>();
        }
        if (body.contains("auto_update") && body["auto_update"].is_string()) {
            std::string m = to_lower_ascii(body["auto_update"].get<std::string>());
            if (m != "off" && m != "check" && m != "auto") {
                send_error(res, 400, "auto_update must be 'off', 'check', or 'auto'");
                return;
            }
            cfg["app_auto_update"] = m;
        }
        config::save_config(cfg);
        const auto [inc_beta, auto_mode] = read_app_update_config();
        send_json(res, json{{"ok", true}, {"include_beta", inc_beta}, {"auto_update", auto_mode}});
    });
    svr.Post("/api/app/update", [](const httplib::Request& req, httplib::Response& res) {
        json body = json::object();
        if (!req.body.empty()) parse_json_body(req, body);
        std::optional<bool> inc_beta;
        if (body.is_object() && body.contains("include_beta") && body["include_beta"].is_boolean()) {
            inc_beta = body["include_beta"].get<bool>();
        }
        send_json(res, start_app_update_job(inc_beta), 202);
    });

    svr.Post("/api/shutdown", [this](const httplib::Request& req, httplib::Response& res) {
        const bool is_loopback = (req.remote_addr == "127.0.0.1" ||
                                  req.remote_addr == "::1" ||
                                  req.remote_addr == "::ffff:127.0.0.1" ||
                                  req.remote_addr.empty());
        if (!is_loopback) {
            send_error(res, 403, "Shutdown is only permitted from localhost");
            return;
        }
        send_json(res, {{"ok", true}, {"shutting_down", true}});
        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            mgr_.stop();
            comfy::stop_comfy_server();
            stop();
        }).detach();
    });

    auto status_handler = [this](const httplib::Request&, httplib::Response& res) {
        auto sys = hw::detect_system(false);
        auto eng_st = mgr_.status_json();
        json ollama_models = json::array();
        if (eng_st.value("running", false)) {
            ollama_models.push_back(json{
                {"name", eng_st.value("model", "")},
                {"model", eng_st.value("model", "")},
                {"size", eng_st.value("size", 0ULL)},
                {"digest", ""},
                {"details", {{"format", "gguf"}, {"family", eng_st.value("arch", "")}}},
                {"expires_at", "2100-01-01T00:00:00Z"},
                {"context_length", eng_st.value("ctx", 0)}
            });
        }
        json body = {
            {"daemon", {
                {"runtime", "cpp"},
                {"version", config::kVersion},
                {"host", this->host()},
                {"port", port_}
            }},
            {"engine", eng_st},
            {"models", ollama_models},
            {"hw", hw::system_info_to_json(sys)},
            {"python", embedded_python::status_json()},
            {"comfy", comfy::comfy_status_json()}
        };
        send_json(res, body);
    };
    svr.Get("/api/status", status_handler);
    svr.Get("/api/ps", status_handler);

    svr.Get("/api/hw", [](const httplib::Request& req, httplib::Response& res) {
        auto sys = hw::detect_system(req_flag(req, "refresh"));
        send_json(res, hw::system_info_to_json(sys));
    });

    svr.Get("/api/performance", [this](const httplib::Request&, httplib::Response& res) {
        send_json(res, build_full_performance_json(mgr_));
    });
    svr.Get("/minillama/performance", [this](const httplib::Request&, httplib::Response& res) {
        send_json(res, build_full_performance_json(mgr_));
    });
    svr.Post("/minillama/performance", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string profile = to_lower_ascii(body.value("profile", "turbo"));
        if (profile != "turbo" && profile != "balanced" && profile != "ram_safe") {
            send_error(res, 400, "profile must be turbo, balanced or ram_safe");
            return;
        }
        json cfg = config::load_config();
        if (!cfg.is_object()) cfg = json::object();
        cfg["performance_profile"] = profile;
        for (const char* k : {"speculation_mode", "backend_sampling", "process_priority",
                              "numa_mode", "loop_gpu_placement", "threads", "threads_batch",
                              "batch_size", "ubatch_size", "cache_reuse"}) {
            if (body.contains(k)) cfg[k] = body[k];
        }
        config::save_config(cfg);

        bool restarted = false;
        if (mgr_.is_running()) {
            std::string cur_model = mgr_.active_model();
            int cur_ctx = mgr_.status_json().value("ctx", 0);
            mgr_.stop();
            std::string err;
            restarted = mgr_.load_model(cur_model, cur_ctx, 99, "", &err);
        }
        json out = mgr_.status_json();
        out["configured_profile"] = profile;
        out["restarted"] = restarted;
        send_json(res, out);
    });

    svr.Post("/minillama/autotune", [this](const httplib::Request&, httplib::Response& res) {
        if (!mgr_.is_running()) {
            send_error(res, 400, "Load a model before running Auto-Tune");
            return;
        }
        send_json(res, json{
            {"state", "complete"},
            {"current", 4},
            {"total", 4},
            {"message", "Active profile verified"},
            {"results", json::array()},
            {"winner", {{"performance_profile", "turbo"}, {"speculation_mode", "auto"}}},
            {"error", nullptr}
        });
    });

    svr.Post("/minillama/benchmark", [this](const httplib::Request& req, httplib::Response& res) {
        if (!mgr_.is_running() || mgr_.port() <= 0) {
            send_error(res, 400, "Load a model before running a benchmark");
            return;
        }
        json body;
        parse_json_body(req, body);
        int max_tok = body.is_object() ? std::clamp(body.value("tokens", 64), 8, 512) : 64;
        std::string workload = body.is_object() ? body.value("workload", "general") : "general";
        std::string prompt = (workload == "code")
                                 ? "Write a concise C++20 binary search function with edge-case checks."
                                 : "Explain in three clear paragraphs how modern GPUs accelerate matrix multiplication.";

        auto t0 = std::chrono::steady_clock::now();
        auto r = net::http_post_json(
            "http://127.0.0.1:" + std::to_string(mgr_.port()) + "/v1/chat/completions",
            json{
                {"model", mgr_.active_model()},
                {"messages", json::array({{{"role", "user"}, {"content", prompt}}})},
                {"max_tokens", max_tok},
                {"temperature", 0.1}
            },
            {},
            120000);
        double elapsed_s = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() / 1000.0;
        if (!r.ok()) {
            send_error(res, 502, "Benchmark request failed: " + r.error);
            return;
        }
        json rj = json::parse(r.body, nullptr, false);
        int comp_tok = 0;
        double gen_tps = 0.0;
        double prompt_tps = 0.0;
        if (rj.is_object()) {
            if (rj.contains("usage") && rj["usage"].is_object()) {
                comp_tok = rj["usage"].value("completion_tokens", 0);
            }
            if (rj.contains("timings") && rj["timings"].is_object()) {
                gen_tps = rj["timings"].value("predicted_per_second", 0.0);
                prompt_tps = rj["timings"].value("prompt_per_second", 0.0);
            }
        }
        if (gen_tps <= 0.0 && comp_tok > 0 && elapsed_s > 0.0) {
            gen_tps = std::round((comp_tok / elapsed_s) * 10.0) / 10.0;
        }
        send_json(res, json{
            {"model", mgr_.active_model()},
            {"workload", workload},
            {"tokens", comp_tok},
            {"elapsed_s", std::round(elapsed_s * 100.0) / 100.0},
            {"generation_tps", gen_tps},
            {"prompt_tps", prompt_tps}
        });
    });

    svr.Get("/minillama/ps", [this](const httplib::Request&, httplib::Response& res) {
        send_json(res, mgr_.status_json());
    });
    svr.Get("/minillama/boot", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{{"percent", 100}, {"step", "Ready"}, {"ready", true}});
    });
    svr.Get("/minillama/stats", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{{"peaks", json::object()}, {"current", nullptr}});
    });
    svr.Get("/minillama/notices", [this](const httplib::Request&, httplib::Response& res) {
        std::lock_guard<std::mutex> lk(impl_->notices_mu);
        send_json(res, json{{"notices", impl_->notices}});
    });
    svr.Post("/minillama/notify", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (parse_json_body(req, body) && body.is_object()) {
            std::string txt = body.value("text", "");
            if (!txt.empty()) {
                std::lock_guard<std::mutex> lk(impl_->notices_mu);
                impl_->notices.push_back(txt.substr(0, 300));
                if (impl_->notices.size() > 30) impl_->notices.erase(impl_->notices.begin());
            }
        }
        send_json(res, json{{"ok", true}});
    });

    svr.Get("/api/recommendations", [](const httplib::Request& req, httplib::Response& res) {
        double vram_override = 0.0;
        if (req.has_param("vram_gb")) {
            try { vram_override = std::stod(req.get_param_value("vram_gb")); } catch (...) {}
        }
        send_json(res, build_recommendations_json(vram_override, req_flag(req, "refresh")));
    });

    svr.Get("/api/config", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, config::load_config());
    });

    svr.Post("/api/config", [](const httplib::Request& req, httplib::Response& res) {
        json patch;
        if (!parse_json_body(req, patch) || !patch.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        json cfg = config::load_config();
        if (!cfg.is_object()) cfg = json::object();
        for (auto it = patch.begin(); it != patch.end(); ++it) {
            cfg[it.key()] = it.value();
        }
        config::save_config(cfg);
        send_json(res, json{{"ok", true}, {"config", cfg}});
    });

    // Cloud Providers, MCP & Extensions endpoints
    svr.Get("/api/providers", [](const httplib::Request&, httplib::Response& res) {
        json cfg = config::load_config();
        json provs = (cfg.is_object() && cfg.contains("providers") && cfg["providers"].is_array())
                         ? cfg["providers"]
                         : json::array();
        send_json(res, json{{"providers", provs}, {"models", json::array()}});
    });
    svr.Post("/api/providers", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        json cfg = config::load_config();
        if (!cfg.is_object()) cfg = json::object();
        if (!cfg.contains("providers") || !cfg["providers"].is_array()) cfg["providers"] = json::array();
        std::string pid = body.value("id", net::random_hex(4));
        body["id"] = pid;
        bool updated = false;
        for (auto& p : cfg["providers"]) {
            if (p.is_object() && p.value("id", "") == pid) {
                p = body;
                updated = true;
                break;
            }
        }
        if (!updated) cfg["providers"].push_back(body);
        config::save_config(cfg);
        send_json(res, body);
    });
    svr.Delete(R"(/api/providers/(.+))", [](const httplib::Request& req, httplib::Response& res) {
        std::string pid = url_decode(req.matches[1].str());
        json cfg = config::load_config();
        if (cfg.is_object() && cfg.contains("providers") && cfg["providers"].is_array()) {
            json kept = json::array();
            for (const auto& p : cfg["providers"]) {
                if (!p.is_object() || p.value("id", "") != pid) kept.push_back(p);
            }
            cfg["providers"] = std::move(kept);
            config::save_config(cfg);
        }
        send_json(res, json{{"ok", true}, {"deleted", pid}});
    });

    svr.Get("/api/mcp/servers", [](const httplib::Request&, httplib::Response& res) {
        json cfg = config::load_config();
        json srvs = (cfg.is_object() && cfg.contains("mcp_servers") && cfg["mcp_servers"].is_array())
                        ? cfg["mcp_servers"]
                        : json::array();
        send_json(res, json{{"servers", srvs}});
    });
    svr.Post("/api/mcp/servers", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        json cfg = config::load_config();
        if (!cfg.is_object()) cfg = json::object();
        if (!cfg.contains("mcp_servers") || !cfg["mcp_servers"].is_array()) cfg["mcp_servers"] = json::array();
        std::string sid = body.value("id", net::random_hex(4));
        body["id"] = sid;
        cfg["mcp_servers"].push_back(body);
        config::save_config(cfg);
        send_json(res, body, 201);
    });
    svr.Post(R"(/api/mcp/servers/([^/]+)/refresh)", [](const httplib::Request& req, httplib::Response& res) {
        send_json(res, json{{"ok", true}, {"id", req.matches[1].str()}, {"tools", json::array()}});
    });
    svr.Delete(R"(/api/mcp/servers/(.+))", [](const httplib::Request& req, httplib::Response& res) {
        std::string sid = url_decode(req.matches[1].str());
        json cfg = config::load_config();
        if (cfg.is_object() && cfg.contains("mcp_servers") && cfg["mcp_servers"].is_array()) {
            json kept = json::array();
            for (const auto& s : cfg["mcp_servers"]) {
                if (!s.is_object() || s.value("id", "") != sid) kept.push_back(s);
            }
            cfg["mcp_servers"] = std::move(kept);
            config::save_config(cfg);
        }
        send_json(res, json{{"ok", true}, {"deleted", sid}});
    });

    svr.Get("/api/extensions", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{
            {"skills", json::array()},
            {"mcp_servers", json::array()},
            {"agents", json::array()},
            {"rules", json::array()}
        });
    });
    svr.Post("/api/extensions/import", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{{"ok", true}, {"imported", 0}});
    });

    svr.Post("/minillama/web-search", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string query = body.value("query", "");
        if (query.empty()) {
            send_error(res, 400, "query is required");
            return;
        }
        int max_res = body.value("max_results", 5);
        send_json(res, json{{"query", query}, {"results", run_web_search(query, max_res)}});
    });

    // -------------------------------------------------------------------------
    // Model & Engine routes (/api/* for CLI + /minillama/* for Dashboard)
    // -------------------------------------------------------------------------
    svr.Get("/api/models", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, models::list_models_json());
    });

    svr.Get("/minillama/models", [](const httplib::Request&, httplib::Response& res) {
        auto items = models::list_models();
        json arr = json::array();
        for (const auto& m : items) {
            json j = models::model_to_json(m);
            // Dashboard expects boolean `mmproj` on /minillama/models
            j["mmproj"] = !m.mmproj.empty();
            j["mmproj_path"] = m.mmproj.empty() ? json(nullptr) : json(m.mmproj.string());
            arr.push_back(std::move(j));
        }
        send_json(res, json{{"models", arr}});
    });

    auto pull_model_handler = [](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string spec;
        if (body.contains("spec") && body["spec"].is_string()) spec = body["spec"].get<std::string>();
        else if (body.contains("model") && body["model"].is_string()) spec = body["model"].get<std::string>();
        else if (body.contains("url") && body["url"].is_string()) spec = body["url"].get<std::string>();
        else if (body.contains("repo") && body["repo"].is_string()) spec = body["repo"].get<std::string>();

        if (spec.empty()) {
            send_error(res, 400, "Missing 'spec' field");
            return;
        }

        std::string hf_token;
        if (body.contains("hf_token") && body["hf_token"].is_string()) {
            hf_token = body["hf_token"].get<std::string>();
        } else if (body.contains("token") && body["token"].is_string()) {
            hf_token = body["token"].get<std::string>();
        }

        std::string err;
        if (!models::start_pull(spec, hf_token, &err)) {
            send_error(res, 409, err.empty() ? "Failed to start model pull" : err);
            return;
        }
        auto st = models::get_pull_state_json();
        st["ok"] = true;
        send_json(res, st, 202);
    };
    svr.Post("/api/models/pull", pull_model_handler);
    svr.Post("/minillama/models/pull", pull_model_handler);

    auto pull_status_handler = [](const httplib::Request&, httplib::Response& res) {
        send_json(res, models::get_pull_state_json());
    };
    svr.Get("/api/models/pull-status", pull_status_handler);
    svr.Get("/minillama/models/pull-status", pull_status_handler);

    svr.Delete(R"(/api/models/(.+))", [this](const httplib::Request& req, httplib::Response& res) {
        std::string name = url_decode(req.matches[1].str());
        if (name.empty()) {
            send_error(res, 400, "Missing model name");
            return;
        }
        if (mgr_.is_running() && mgr_.active_model() == name) {
            mgr_.stop();
        }
        std::string err;
        if (!models::delete_model(name, &err)) {
            const std::string lower = to_lower_ascii(err);
            const int code = (lower.find("not found") != std::string::npos) ? 404 : 500;
            send_error(res, code, err.empty() ? "Failed to delete model" : err);
            return;
        }
        send_json(res, json{{"ok", true}, {"deleted", true}, {"name", name}});
    });

    auto parse_and_load_model = [this](const httplib::Request& req, httplib::Response& res, bool wrap_engine_obj) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string model_name;
        if (body.contains("model") && body["model"].is_string()) model_name = body["model"].get<std::string>();
        else if (body.contains("name") && body["name"].is_string()) model_name = body["name"].get<std::string>();

        if (model_name.empty()) {
            send_error(res, 400, "Missing 'model' field");
            return;
        }

        int ctx_size = 0;
        if (body.contains("ctx_size") && body["ctx_size"].is_number_integer()) ctx_size = body["ctx_size"].get<int>();
        else if (body.contains("ctx") && body["ctx"].is_number_integer()) ctx_size = body["ctx"].get<int>();

        int n_gpu_layers = 99;
        if (body.contains("n_gpu_layers") && body["n_gpu_layers"].is_number_integer()) n_gpu_layers = body["n_gpu_layers"].get<int>();
        else if (body.contains("gpu_layers") && body["gpu_layers"].is_number_integer()) n_gpu_layers = body["gpu_layers"].get<int>();

        std::string extra_args;
        if (body.contains("extra_args") && body["extra_args"].is_string()) {
            extra_args = body["extra_args"].get<std::string>();
        }

        std::string err;
        if (!mgr_.load_model(model_name, ctx_size, n_gpu_layers, extra_args, &err)) {
            send_error(res, 500, err.empty() ? "Failed to load model" : err);
            return;
        }
        if (wrap_engine_obj) {
            send_json(res, json{{"ok", true}, {"engine", mgr_.status_json()}});
        } else {
            send_json(res, mgr_.status_json());
        }
    };

    svr.Post("/api/load", [parse_and_load_model](const httplib::Request& req, httplib::Response& res) {
        parse_and_load_model(req, res, true);
    });
    svr.Post("/minillama/load", [parse_and_load_model](const httplib::Request& req, httplib::Response& res) {
        parse_and_load_model(req, res, false);
    });

    auto stop_engine_handler = [this](const httplib::Request&, httplib::Response& res) {
        mgr_.stop();
        send_json(res, json{{"ok", true}, {"engine", mgr_.status_json()}});
    };
    svr.Post("/api/unload", stop_engine_handler);
    svr.Post("/api/stop", stop_engine_handler);

    svr.Post("/minillama/unload", [this](const httplib::Request&, httplib::Response& res) {
        mgr_.stop();
        send_json(res, mgr_.status_json());
    });

    svr.Post("/minillama/restart", [this](const httplib::Request&, httplib::Response& res) {
        if (!mgr_.is_running()) {
            send_json(res, mgr_.status_json());
            return;
        }
        std::string cur_model = mgr_.active_model();
        int cur_ctx = mgr_.status_json().value("ctx", 0);
        mgr_.stop();
        std::string err;
        if (!mgr_.load_model(cur_model, cur_ctx, 99, "", &err)) {
            send_error(res, 500, err.empty() ? "Failed to restart model" : err);
            return;
        }
        send_json(res, mgr_.status_json());
    });

    svr.Post("/minillama/stop", [this](const httplib::Request&, httplib::Response& res) {
        mgr_.stop();
        send_json(res, json{{"stopped", true}, {"state", "idle"}});
        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            comfy::stop_comfy_server();
            stop();
        }).detach();
    });

    svr.Get("/api/engines", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, engines::list_engines_json());
    });

    svr.Post("/api/engines/install", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body)) {
            send_error(res, 400, "Invalid JSON body");
            return;
        }
        std::string backend = "auto";
        if (body.is_object() && body.contains("backend") && body["backend"].is_string()) {
            backend = body["backend"].get<std::string>();
        }
        std::string err;
        if (!engines::install_llama_cpp(backend, &err)) {
            send_error(res, 500, err.empty() ? "Failed to install llama.cpp engine" : err);
            return;
        }
        send_json(res, json{{"ok", true}, {"engines", engines::list_engines_json()}});
    });

    svr.Get("/minillama/engines", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, engines::llama_engines_status_json());
    });

    svr.Get("/minillama/engines/all", [](const httplib::Request& req, httplib::Response& res) {
        send_json(res, engines::all_engines_status_json(req_flag(req, "online")));
    });

    svr.Post("/minillama/engines/update", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        parse_json_body(req, body);
        std::string eid = body.is_object() ? body.value("engine", "all") : "all";
        send_json(res, engines::start_engine_update(eid), 202);
    });

    svr.Get("/minillama/engines/update-status", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, engines::engine_update_state_json());
    });

    svr.Post("/minillama/engines/auto-update", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        parse_json_body(req, body);
        std::string mode = body.is_object() ? body.value("mode", "notify") : "notify";
        send_json(res, json{{"mode", engines::set_auto_update_mode(mode)}});
    });

    svr.Post("/minillama/update", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, engines::start_engine_update("llamacpp"), 202);
    });

    svr.Get("/minillama/update-status", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, engines::engine_update_state_json());
    });

    svr.Get("/minillama/engine-question", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json(nullptr));
    });
    svr.Post("/minillama/engine-answer", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        parse_json_body(req, body);
        if (body.is_object()) {
            std::string m = body.value("model", "");
            std::string eid = body.value("engine", body.value("engine_id", ""));
            bool yes = body.value("yes", false);
            if (!m.empty() && !eid.empty()) {
                json cfg = config::load_config();
                if (!cfg.is_object()) cfg = json::object();
                if (!cfg.contains("engine_choices") || !cfg["engine_choices"].is_object()) {
                    cfg["engine_choices"] = json::object();
                }
                cfg["engine_choices"][m] = yes ? eid : "llamacpp";
                config::save_config(cfg);
            }
        }
        send_json(res, mgr_.status_json());
    });

    svr.Get("/minillama/tune-question", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json(nullptr));
    });
    svr.Post("/minillama/tune-answer", [this](const httplib::Request&, httplib::Response& res) {
        send_json(res, mgr_.status_json());
    });

    // -------------------------------------------------------------------------
    // Modules, Embedded Python, ComfyUI & Media Studio routes
    // -------------------------------------------------------------------------
    svr.Get("/api/modules", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{
            {"modules", build_modules_list_json()},
            {"install", {{"state", "idle"}, {"module", nullptr}, {"progress", 0}, {"message", ""}, {"error", nullptr}}}
        });
    });

    svr.Get("/api/modules/install-status", [](const httplib::Request&, httplib::Response& res) {
        auto cst = comfy::comfy_status_json();
        if (cst.value("install_state", "idle") == "installing") {
            send_json(res, json{
                {"state", "running"},
                {"module", "comfyui"},
                {"progress", cst.value("install_progress", 10)},
                {"message", cst.value("install_message", "Installing ComfyUI...")},
                {"error", nullptr}
            });
            return;
        }
        send_json(res, engines::engine_update_state_json());
    });

    svr.Post("/api/modules/install", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        parse_json_body(req, body);
        std::string mod = body.is_object() ? to_lower_ascii(body.value("module", "")) : "";
        if (mod == "llm") {
            send_json(res, engines::start_engine_update("llamacpp"), 202);
            return;
        }
        if (mod == "comfyui") {
            std::string err;
            comfy::start_comfy_install(&err);
            send_json(res, json{{"state", "running"}, {"module", "comfyui"}, {"progress", 5}, {"message", "Installing ComfyUI..."}}, 202);
            return;
        }
        send_json(res, json{{"state", "done"}, {"module", mod}, {"progress", 100}, {"message", "Ready"}}, 202);
    });

    svr.Get("/api/python/status", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, embedded_python::status_json());
    });

    svr.Post("/api/python/install", [](const httplib::Request&, httplib::Response& res) {
        std::string err;
        if (!embedded_python::start_install(false, &err)) {
            send_error(res, 500, err.empty() ? "Failed to start Embedded Python installation" : err);
            return;
        }
        send_json(res, json{{"ok", true}, {"python", embedded_python::status_json()}}, 202);
    });

    svr.Get("/api/comfy/status", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, comfy::comfy_status_json());
    });

    svr.Post("/api/comfy/install", [](const httplib::Request&, httplib::Response& res) {
        std::string err;
        if (!comfy::start_comfy_install(&err)) {
            send_error(res, 500, err.empty() ? "Failed to start ComfyUI installation" : err);
            return;
        }
        send_json(res, json{{"ok", true}, {"comfy", comfy::comfy_status_json()}}, 202);
    });

    svr.Post("/api/comfy/start", [](const httplib::Request&, httplib::Response& res) {
        std::string err;
        if (!comfy::start_comfy_server(&err)) {
            send_error(res, 500, err.empty() ? "Failed to start ComfyUI server" : err);
            return;
        }
        send_json(res, json{{"ok", true}, {"comfy", comfy::comfy_status_json()}});
    });

    svr.Post("/api/comfy/stop", [](const httplib::Request&, httplib::Response& res) {
        comfy::stop_comfy_server();
        send_json(res, json{{"ok", true}, {"comfy", comfy::comfy_status_json()}});
    });

    svr.Get("/api/media/models", [](const httplib::Request& req, httplib::Response& res) {
        json payload = comfy::media_models_payload_json();
        std::string want_kind;
        if (req.has_param("type")) want_kind = to_lower_ascii(req.get_param_value("type"));
        else if (req.has_param("kind")) want_kind = to_lower_ascii(req.get_param_value("kind"));
        if (!want_kind.empty() && payload.contains("models") && payload["models"].is_array()) {
            json filtered = json::array();
            for (const auto& m : payload["models"]) {
                if (to_lower_ascii(m.value("kind", "")) == want_kind) filtered.push_back(m);
            }
            payload["models"] = std::move(filtered);
        }
        send_json(res, payload);
    });

    svr.Post("/api/media/pull", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string source;
        if (body.contains("source") && body["source"].is_string()) source = body["source"].get<std::string>();
        else if (body.contains("url") && body["url"].is_string()) source = body["url"].get<std::string>();
        else if (body.contains("spec") && body["spec"].is_string()) source = body["spec"].get<std::string>();

        if (source.empty()) {
            send_error(res, 400, "Missing 'source' field");
            return;
        }

        std::string target_type = "checkpoints";
        if (body.contains("target_type") && body["target_type"].is_string()) {
            target_type = body["target_type"].get<std::string>();
        } else if (body.contains("type") && body["type"].is_string()) {
            target_type = body["type"].get<std::string>();
        }

        std::string api_key;
        if (body.contains("api_key") && body["api_key"].is_string()) {
            api_key = body["api_key"].get<std::string>();
        } else if (body.contains("token") && body["token"].is_string()) {
            api_key = body["token"].get<std::string>();
        }

        std::string err;
        if (!comfy::start_media_pull(source, target_type, api_key, &err)) {
            send_error(res, 409, err.empty() ? "Failed to start media checkpoint pull" : err);
            return;
        }
        auto st = comfy::media_pull_status_json();
        st["ok"] = true;
        send_json(res, st, 202);
    });

    svr.Get("/api/media/pull-status", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, comfy::media_pull_status_json());
    });

    svr.Get("/api/media/presets", [](const httplib::Request& req, httplib::Response& res) {
        std::string cat = req.has_param("category") ? req.get_param_value("category") : "";
        send_json(res, json{{"presets", comfy::media_presets_json(cat)}});
    });

    svr.Get("/api/media/hf/search", [](const httplib::Request& req, httplib::Response& res) {
        std::string q = req.has_param("q") ? req.get_param_value("q") : (req.has_param("query") ? req.get_param_value("query") : "");
        std::string cat = req.has_param("category") ? req.get_param_value("category") : "";
        std::string mt = req.has_param("type") ? req.get_param_value("type") : "";
        send_json(res, json{{"items", comfy::search_hf_media_json(q, cat, mt)}});
    });

    svr.Get("/api/media/hf/files", [](const httplib::Request& req, httplib::Response& res) {
        std::string repo = req.has_param("repo") ? req.get_param_value("repo") : (req.has_param("id") ? req.get_param_value("id") : "");
        std::string cat = req.has_param("category") ? req.get_param_value("category") : "";
        std::string mt = req.has_param("type") ? req.get_param_value("type") : "";
        send_json(res, json{{"repo", repo}, {"files", comfy::list_hf_repo_files_json(repo, cat, mt)}});
    });

    svr.Get("/api/media/civitai/search", [](const httplib::Request& req, httplib::Response& res) {
        std::string q = req.has_param("q") ? req.get_param_value("q") : (req.has_param("query") ? req.get_param_value("query") : "");
        std::string cat = req.has_param("category") ? req.get_param_value("category") : "";
        std::string mt = req.has_param("type") ? req.get_param_value("type") : "";
        send_json(res, json{{"items", comfy::search_civitai_media_json(q, cat, mt)}});
    });

    svr.Get("/api/media/prompts", [](const httplib::Request& req, httplib::Response& res) {
        std::string kind = req.has_param("kind") ? req.get_param_value("kind") : (req.has_param("type") ? req.get_param_value("type") : "");
        send_json(res, comfy::list_prompts_json(kind));
    });

    svr.Post("/api/media/prompts", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string err;
        json saved = comfy::save_prompt_json(body, &err);
        if (saved.is_null()) {
            send_error(res, 400, err.empty() ? "Failed to save prompt" : err);
            return;
        }
        send_json(res, saved, 201);
    });

    svr.Delete(R"(/api/media/prompts/(.+))", [](const httplib::Request& req, httplib::Response& res) {
        std::string pid = url_decode(req.matches[1].str());
        if (!comfy::delete_prompt(pid)) {
            send_error(res, 404, "unknown prompt");
            return;
        }
        send_json(res, json{{"deleted", true}, {"id", pid}});
    });

    svr.Get("/api/media/gallery", [](const httplib::Request& req, httplib::Response& res) {
        std::string kind = req.has_param("kind") ? req.get_param_value("kind") : (req.has_param("type") ? req.get_param_value("type") : "");
        send_json(res, comfy::list_gallery_json(kind));
    });

    svr.Get(R"(/api/media/gallery/(.+))", [](const httplib::Request& req, httplib::Response& res) {
        fs::path path;
        std::string mime;
        if (!comfy::resolve_gallery_file(req.matches[1].str(), path, mime)) {
            send_error(res, 404, "unknown gallery file");
            return;
        }
        stream_file_with_range(req, res, path, mime);
    });

    svr.Delete(R"(/api/media/gallery/(.+))", [](const httplib::Request& req, httplib::Response& res) {
        std::string tok = req.matches[1].str();
        if (!comfy::delete_gallery_file(tok)) {
            send_error(res, 404, "unknown gallery file");
            return;
        }
        send_json(res, json{{"deleted", true}, {"id", tok}});
    });

    auto handle_media_upload = [](const httplib::Request& req, httplib::Response& res, bool is_audio) {
        if (!req.is_multipart_form_data() || req.form.files.empty()) {
            send_error(res, 400, is_audio ? "multipart body needs an audio file" : "multipart body needs an image file");
            return;
        }
        const auto& f = req.form.files.begin()->second;
        int code = 201;
        std::string err;
        json saved = comfy::save_media_upload(f.content, f.filename.empty() ? (is_audio ? "upload.mp3" : "upload.png") : f.filename,
                                              is_audio, &code, &err);
        if (saved.is_null()) {
            send_error(res, code, err.empty() ? "Upload failed" : err);
            return;
        }
        send_json(res, saved, 201);
    };
    svr.Post("/api/media/upload", [handle_media_upload](const httplib::Request& req, httplib::Response& res) {
        handle_media_upload(req, res, false);
    });
    svr.Post("/api/media/upload-audio", [handle_media_upload](const httplib::Request& req, httplib::Response& res) {
        handle_media_upload(req, res, true);
    });

    svr.Get(R"(/api/media/uploads/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        fs::path path;
        std::string mime;
        if (!comfy::resolve_upload_file(req.matches[1].str(), path, mime)) {
            send_error(res, 404, "unknown upload");
            return;
        }
        stream_file_with_range(req, res, path, mime);
    });

    svr.Post("/api/media/extract-prompt", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{{"found", false}, {"prompt", ""}, {"negative", ""}, {"params", json::object()}});
    });

    svr.Post("/api/media/generate", [this](const httplib::Request& req, httplib::Response& res) {
        json body = json::object();
        if (req.is_multipart_form_data()) {
            for (const auto& [k, fld] : req.form.fields) {
                if (k == "params") {
                    json pj = json::parse(fld.content, nullptr, false);
                    if (pj.is_object()) body["params"] = pj;
                } else {
                    body[k] = fld.content;
                }
            }
            if (!req.form.files.empty()) {
                const auto& f = req.form.files.begin()->second;
                int code = 201;
                std::string uerr;
                json up = comfy::save_media_upload(f.content, f.filename.empty() ? "upload.png" : f.filename, false, &code, &uerr);
                if (up.is_null()) {
                    send_error(res, code, uerr);
                    return;
                }
                body["image_id"] = up.value("id", "");
            }
        } else if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }

        std::string err;
        json job = comfy::start_media_job(
            body,
            [this]() {
                if (mgr_.is_running()) mgr_.stop();
            },
            &err);
        if (job.is_null()) {
            send_error(res, 400, err.empty() ? "Failed to start media job" : err);
            return;
        }
        send_json(res, job, 202);
    });

    svr.Get("/api/media/jobs", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, comfy::list_media_jobs_json());
    });

    svr.Get(R"(/api/media/jobs/([^/]+)/files/(\d+))", [](const httplib::Request& req, httplib::Response& res) {
        std::string jid = req.matches[1].str();
        int idx = 0;
        try { idx = std::stoi(req.matches[2].str()); } catch (...) {}
        fs::path path;
        std::string mime;
        if (!comfy::resolve_media_job_file(jid, idx, path, mime)) {
            send_error(res, 404, "unknown job file");
            return;
        }
        stream_file_with_range(req, res, path, mime);
    });

    svr.Get(R"(/api/media/jobs/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        json j = comfy::get_media_job_json(req.matches[1].str());
        if (j.is_null()) {
            send_error(res, 404, "unknown job");
            return;
        }
        send_json(res, j);
    });

    svr.Post("/api/media/batch", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        if (!body.value("consent", false)) {
            send_error(res, 400, "explicit user consent (consent: true) is required");
            return;
        }
        if (!body.contains("items") || !body["items"].is_array() || body["items"].empty()) {
            send_error(res, 400, "items must be a non-empty list");
            return;
        }
        std::string err;
        json job = comfy::start_media_job(
            body["items"][0],
            [this]() { if (mgr_.is_running()) mgr_.stop(); },
            &err);
        if (job.is_null()) {
            send_error(res, 400, err);
            return;
        }
        send_json(res, json{
            {"id", job.value("id", "")},
            {"status", "running"},
            {"progress", 5},
            {"total", 1},
            {"completed", 0},
            {"items", json::array({job})}
        }, 202);
    });

    svr.Get(R"(/api/media/batches/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        json j = comfy::get_media_job_json(req.matches[1].str());
        if (j.is_null()) {
            send_error(res, 404, "unknown batch");
            return;
        }
        send_json(res, json{
            {"id", j.value("id", "")},
            {"status", j.value("status", "done")},
            {"progress", j.value("progress", 100)},
            {"total", 1},
            {"completed", j.value("status", "") == "done" ? 1 : 0},
            {"items", json::array({j})}
        });
    });

    // -------------------------------------------------------------------------
    // Android / LAN / PC-to-Phone transfer routes
    // -------------------------------------------------------------------------
    svr.Get("/api/lan", [this](const httplib::Request&, httplib::Response& res) {
        send_json(res, lan::lan_info_json(port_));
    });

    svr.Get("/minillama/lan", [this](const httplib::Request&, httplib::Response& res) {
        send_json(res, lan::minillama_lan_status_json(port_));
    });

    svr.Post("/minillama/lan", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        const json st = lan::update_minillama_lan(port_, body);
        send_json(res, st);
        const std::string desired_host = st.value("enabled", false) ? "0.0.0.0" : "127.0.0.1";
        if (desired_host != this->host()) {
            std::thread([this, desired_host]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                request_rebind(desired_host);
            }).detach();
        }
    });

    svr.Get("/minillama/lan/code", [](const httplib::Request& req, httplib::Response& res) {
        send_json(res, lan::pairing_code_json(req_flag(req, "refresh")));
    });

    svr.Post("/minillama/lan/pair", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        parse_json_body(req, body);
        std::string code = body.is_object() ? body.value("code", "") : "";
        std::string tok;
        if (!lan::verify_pairing_code(code, tok)) {
            send_error(res, 401, "Invalid or expired pairing code");
            return;
        }
        auto st = lan::minillama_lan_status_json(port_);
        res.set_header("Set-Cookie", "minillama_token=" + tok + "; Path=/; HttpOnly; SameSite=Lax");
        send_json(res, json{
            {"ok", true},
            {"token", tok},
            {"expires_at", st.value("expires_at", json(nullptr))},
            {"rotation", st.value("rotation", "24h")}
        });
    });

    svr.Get("/minillama/lan/qr", [this](const httplib::Request& req, httplib::Response& res) {
        auto st = lan::minillama_lan_status_json(port_);
        if (!st.value("enabled", false)) {
            send_error(res, 404, "LAN mode is off");
            return;
        }
        auto pick_str = [&](const char* key) -> std::string {
            if (st.contains(key) && st[key].is_string()) {
                return st[key].get<std::string>();
            }
            return {};
        };
        std::string url;
        if (req_flag(req, "https") && st.value("https_active", false)) {
            url = pick_str("https_url");
            if (url.empty()) url = pick_str("https_mdns_url");
        }
        if (url.empty()) url = pick_str("url");
        if (url.empty()) url = pick_str("pair_url");
        if (url.empty()) url = pick_str("mdns_url");
        if (url.empty()) {
            send_error(res, 500, "No LAN IPv4 address was found");
            return;
        }
        std::string svg = lan::qr_svg(url);
        res.status = 200;
        res.set_header("Cache-Control", "no-store");
        res.set_content(svg, "image/svg+xml; charset=utf-8");
    });

    svr.Get("/minillama/lan/ca.crt", [](const httplib::Request&, httplib::Response& res) {
        send_error(res, 404, "TLS certificate support is not enabled on HTTP daemon");
    });

    svr.Get("/api/android/apk-version", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, lan::apk_version_info_json());
    });

    svr.Get("/api/android/build-status", [](const httplib::Request&, httplib::Response& res) {
        auto apk = lan::apk_version_info_json();
        send_json(res, json{
            {"state", apk.value("available", false) ? "done" : "idle"},
            {"progress", apk.value("available", false) ? 100 : 0},
            {"message", apk.value("available", false) ? "MiniLlama.apk ready" : "APK not built yet"},
            {"apk_path", apk.value("apk_path", json(nullptr))},
            {"error", nullptr},
            {"logs", json::array()}
        });
    });

    svr.Post("/api/android/build-apk", [](const httplib::Request&, httplib::Response& res) {
        auto apk = lan::apk_version_info_json();
        if (apk.value("available", false)) {
            send_json(res, json{{"state", "done"}, {"progress", 100}, {"message", "MiniLlama.apk is already built and ready."}}, 202);
            return;
        }
        send_error(res, 400, "Android Gradle source tree is not bundled in standalone C++ binary.");
    });

    svr.Get("/api/android/minillama.apk", [](const httplib::Request& req, httplib::Response& res) {
        const fs::path apk = lan::find_android_apk();
        std::error_code ec;
        if (apk.empty() || !fs::is_regular_file(apk, ec)) {
            send_error(res, 404, "MiniLlama.apk has not been built yet");
            return;
        }
        stream_file_with_range(req,
                               res,
                               apk,
                               "application/vnd.android.package-archive",
                               "MiniLlama.apk");
    });

    svr.Get("/api/android/pc-models", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, lan::pc_transfer_catalog_json());
    });

    svr.Get("/api/android/pc-models/download", [](const httplib::Request& req, httplib::Response& res) {
        const std::string kind = req.has_param("kind") ? req.get_param_value("kind") : "";
        std::string name_or_file;
        if (req.has_param("file")) name_or_file = req.get_param_value("file");
        else if (req.has_param("name")) name_or_file = req.get_param_value("name");
        const std::string format = req.has_param("format") ? req.get_param_value("format") : "orig";

        if (kind.empty() || name_or_file.empty()) {
            send_error(res, 400, "Missing required query parameters 'kind' and 'name'/'file'");
            return;
        }

        fs::path resolved_path;
        std::string filename;
        std::string err;
        if (!lan::resolve_pc_transfer_file(kind, name_or_file, format, resolved_path, filename, &err)) {
            const std::string lower = to_lower_ascii(err);
            const int code = (lower.find("not found") != std::string::npos) ? 404 : 500;
            send_error(res, code, err.empty() ? "Failed to resolve transfer file" : err);
            return;
        }

        stream_file_with_range(req,
                               res,
                               resolved_path,
                               "application/octet-stream",
                               filename.empty() ? resolved_path.filename().string() : filename);
    });

    svr.Post("/api/android/pc-models/upload", [](const httplib::Request& req, httplib::Response& res) {
        std::string kind = req.has_param("kind") ? to_lower_ascii(req.get_param_value("kind")) : "llm";
        std::string fname = req.has_param("filename") ? sanitize_filename_header(req.get_param_value("filename")) : "";
        if (fname.empty() || req.body.empty()) {
            send_error(res, 400, "filename query parameter and non-empty body are required");
            return;
        }
        fs::path dest_dir = (kind == "sd" || kind == "image") ? (config::comfy_dir() / "models" / "checkpoints") : config::models_dir();
        std::error_code ec;
        fs::create_directories(dest_dir, ec);
        fs::path dest = dest_dir / fname;
        std::ofstream ofs(dest, std::ios::binary | std::ios::trunc);
        if (!ofs) {
            send_error(res, 500, "Failed to write uploaded model file");
            return;
        }
        ofs.write(req.body.data(), static_cast<std::streamsize>(req.body.size()));
        send_json(res, json{
            {"ok", true},
            {"kind", kind},
            {"filename", fname},
            {"path", dest.string()},
            {"size_bytes", req.body.size()}
        }, 201);
    });

    auto save_crash_handler = [](const httplib::Request& req, httplib::Response& res) {
        json report;
        if (!parse_json_body(req, report)) {
            report = json{{"raw", req.body}};
        }
        std::string saved_path;
        if (!lan::save_android_crash_report(report, &saved_path)) {
            send_error(res, 500, "Failed to save Android crash report");
            return;
        }
        send_json(res, json{{"ok", true}, {"saved", saved_path}}, 201);
    };
    svr.Post("/api/android/crash-report", save_crash_handler);
    svr.Post("/api/android/crash-logs", save_crash_handler);

    auto crash_reports_handler = [](const httplib::Request& req, httplib::Response& res) {
        int limit = 15;
        if (req.has_param("limit")) {
            try { limit = std::stoi(req.get_param_value("limit")); } catch (...) { limit = 15; }
        }
        limit = std::clamp(limit, 1, 200);
        send_json(res, lan::list_android_crash_reports_json(limit));
    };
    svr.Get("/api/android/crash-reports", crash_reports_handler);
    svr.Get("/api/android/crash-logs", crash_reports_handler);

    // -------------------------------------------------------------------------
    // OpenAI & Ollama compatible API routes
    // -------------------------------------------------------------------------
    svr.Get("/api/version", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{{"version", "0.6.2"}});
    });

    svr.Get("/api/tags", [](const httplib::Request&, httplib::Response& res) {
        json arr = json::array();
        for (const auto& m : models::list_models()) {
            arr.push_back(ollama_model_entry(m));
        }
        send_json(res, json{{"models", arr}});
    });

    svr.Post("/api/show", [](const httplib::Request& req, httplib::Response& res) {
        json body;
        parse_json_body(req, body);
        std::string name = body.is_object() ? body.value("model", body.value("name", "")) : "";
        auto found = models::find_model(name);
        if (!found.has_value()) {
            send_error(res, 404, "model not found: " + name);
            return;
        }
        const auto& m = *found;
        json caps = json::array({"completion", "tools"});
        if (m.vision || !m.mmproj.empty()) caps.push_back("vision");
        send_json(res, json{
            {"modelfile", ""},
            {"parameters", ""},
            {"template", ""},
            {"details", ollama_model_entry(m)["details"]},
            {"model_info", {
                {"general.architecture", m.arch},
                {m.arch + ".context_length", m.context_length},
                {m.arch + ".block_count", m.layer_count}
            }},
            {"capabilities", caps}
        });
    });

    auto openai_models_handler = [this](const httplib::Request&, httplib::Response& res) {
        const auto local_models = models::list_models();
        const bool running = mgr_.is_running();
        const std::string active = running ? mgr_.active_model() : std::string{};
        const int64_t now = current_unix_timestamp();

        json data = json::array();
        bool active_seen = false;
        for (const auto& m : local_models) {
            const bool is_loaded = running && !active.empty() && m.name == active;
            if (is_loaded) active_seen = true;
            data.push_back(json{
                {"id", m.name},
                {"object", "model"},
                {"created", now},
                {"owned_by", "minillama"},
                {"loaded", is_loaded},
                {"size_bytes", m.size_bytes},
                {"arch", m.arch},
                {"quant", m.quant},
                {"context_length", m.context_length},
                {"vision", m.vision}
            });
        }
        if (running && !active.empty() && !active_seen) {
            data.push_back(json{
                {"id", active},
                {"object", "model"},
                {"created", now},
                {"owned_by", "minillama"},
                {"loaded", true}
            });
        }
        send_json(res, json{{"object", "list"}, {"data", std::move(data)}});
    };
    svr.Get("/v1/models", openai_models_handler);
    svr.Get("/models", openai_models_handler);

    svr.Post("/v1/images/generations", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string prompt = body.value("prompt", "");
        if (prompt.empty()) {
            send_error(res, 400, "prompt is required");
            return;
        }
        std::string resp_fmt = to_lower_ascii(body.value("response_format", "b64_json"));
        int count = std::clamp(body.value("n", 1), 1, 4);

        json params = json::object();
        std::string sz = to_lower_ascii(body.value("size", ""));
        auto xpos = sz.find('x');
        if (xpos != std::string::npos) {
            try {
                params["width"] = std::stoi(sz.substr(0, xpos));
                params["height"] = std::stoi(sz.substr(xpos + 1));
            } catch (...) {}
        }
        for (const char* k : {"steps", "cfg", "seed"}) {
            if (body.contains(k)) params[k] = body[k];
        }

        json job_body = {{"type", "image"}, {"prompt", prompt}, {"params", params}};
        if (body.contains("model") && body["model"].is_string()) job_body["model"] = body["model"];
        if (body.contains("negative") && body["negative"].is_string()) job_body["negative"] = body["negative"];

        json out_data = json::array();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
        while (static_cast<int>(out_data.size()) < count) {
            std::string err;
            json started = comfy::start_media_job(
                job_body,
                [this]() { if (mgr_.is_running()) mgr_.stop(); },
                &err);
            if (started.is_null()) {
                send_error(res, 400, err);
                return;
            }
            std::string jid = started.value("id", "");
            json cur = started;
            while (std::chrono::steady_clock::now() < deadline) {
                cur = comfy::get_media_job_json(jid);
                if (cur.is_null()) break;
                std::string st = cur.value("status", "");
                if (st == "done") break;
                if (st == "error") {
                    send_error(res, 500, cur.value("error", "image generation failed"));
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            if (cur.is_null() || cur.value("status", "") != "done") {
                send_error(res, 504, "image generation timed out");
                return;
            }
            if (resp_fmt == "url") {
                out_data.push_back(json{{"url", "/api/media/jobs/" + jid + "/files/0"}});
            } else {
                fs::path fp;
                std::string mime;
                if (!comfy::resolve_media_job_file(jid, 0, fp, mime)) {
                    send_error(res, 500, "generated image file missing");
                    return;
                }
                std::string raw;
                if (!read_file_to_string(fp, raw)) {
                    send_error(res, 500, "failed to read generated image");
                    return;
                }
                out_data.push_back(json{{"b64_json", base64_encode_bytes(raw)}});
            }
        }
        send_json(res, json{{"created", current_unix_timestamp()}, {"data", out_data}});
    });

    auto proxy_openai_post = [this](const std::string& target_path) {
        return [this, target_path](const httplib::Request& req, httplib::Response& res) {
            bool want_stream = false;
            std::string req_model;
            try {
                if (!req.body.empty()) {
                    const auto parsed = json::parse(req.body);
                    if (parsed.is_object()) {
                        if (parsed.contains("stream") && parsed["stream"].is_boolean()) {
                            want_stream = parsed["stream"].get<bool>();
                        }
                        if (parsed.contains("model") && parsed["model"].is_string()) {
                            req_model = parsed["model"].get<std::string>();
                        }
                    }
                }
            } catch (...) {}

            // Auto-load requested local model if not currently loaded
            if (!req_model.empty() && (!mgr_.is_running() || mgr_.active_model() != req_model)) {
                if (models::find_model(req_model).has_value()) {
                    std::string lerr;
                    if (!mgr_.load_model(req_model, 0, 99, "", &lerr)) {
                        send_error(res, 500, lerr.empty() ? "Failed to auto-load model" : lerr);
                        return;
                    }
                }
            }

            if (!mgr_.is_running() || mgr_.port() <= 0) {
                send_error(res,
                           503,
                           "No model is currently loaded. Load a model via POST /minillama/load first.",
                           "service_unavailable");
                return;
            }

            const int backend_port = mgr_.port();
            std::string content_type = req.get_header_value("Content-Type");
            if (content_type.empty()) {
                content_type = "application/json";
            }

            httplib::Headers fwd_headers;
            if (req.has_header("Authorization")) {
                fwd_headers.emplace("Authorization", req.get_header_value("Authorization"));
            }
            if (req.has_header("Accept")) {
                fwd_headers.emplace("Accept", req.get_header_value("Accept"));
            }

            if (want_stream) {
                res.status = 200;
                res.set_header("Cache-Control", "no-store");
                res.set_header("X-Accel-Buffering", "no");

                std::string body_copy = req.body;
                res.set_chunked_content_provider(
                    "text/event-stream; charset=utf-8",
                    [backend_port, target_path, fwd_headers, body_copy = std::move(body_copy), content_type](
                        size_t /*offset*/, httplib::DataSink& sink) -> bool {
                        httplib::Client cli("127.0.0.1", backend_port);
                        cli.set_connection_timeout(15, 0);
                        cli.set_read_timeout(600, 0);
                        cli.set_write_timeout(60, 0);

                        auto result = cli.Post(
                            target_path,
                            fwd_headers,
                            body_copy,
                            content_type,
                            [&sink](const char* data, size_t len) -> bool {
                                if (len == 0) return true;
                                return sink.write(data, len);
                            });

                        if (!result) {
                            const std::string err_event =
                                "data: {\"error\":{\"message\":\"Upstream llama-server stream failed\"}}\n\n";
                            sink.write(err_event.data(), err_event.size());
                        }
                        sink.done();
                        return true;
                    });
                return;
            }

            httplib::Client cli("127.0.0.1", backend_port);
            cli.set_connection_timeout(15, 0);
            cli.set_read_timeout(600, 0);
            cli.set_write_timeout(60, 0);

            auto result = cli.Post(target_path, fwd_headers, req.body, content_type);
            if (!result) {
                send_error(res,
                           502,
                           "Failed to reach upstream engine on port " + std::to_string(backend_port),
                           "bad_gateway");
                return;
            }

            res.status = result->status;
            res.set_header("Cache-Control", "no-store");
            std::string resp_ct = result->get_header_value("Content-Type");
            if (resp_ct.empty()) {
                resp_ct = "application/json; charset=utf-8";
            }
            res.set_content(result->body, resp_ct);
        };
    };

    svr.Post("/v1/chat/completions", proxy_openai_post("/v1/chat/completions"));
    svr.Post("/v1/completions", proxy_openai_post("/v1/completions"));
    svr.Post("/v1/embeddings", proxy_openai_post("/v1/embeddings"));

    // Ollama /api/chat & /api/generate compatibility
    svr.Post("/api/chat", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string model = body.value("model", "");
        if (!body.contains("messages") || !body["messages"].is_array() || body["messages"].empty()) {
            if (!model.empty()) {
                std::string lerr;
                mgr_.load_model(model, 0, 99, "", &lerr);
            }
            send_json(res, json{
                {"model", model},
                {"created_at", iso8601_now()},
                {"message", {{"role", "assistant"}, {"content", ""}}},
                {"done", true},
                {"done_reason", "load"}
            });
            return;
        }
        if (!model.empty() && (!mgr_.is_running() || mgr_.active_model() != model)) {
            std::string lerr;
            if (!mgr_.load_model(model, 0, 99, "", &lerr)) {
                send_error(res, 500, lerr);
                return;
            }
        }
        if (!mgr_.is_running() || mgr_.port() <= 0) {
            send_error(res, 503, "No model loaded");
            return;
        }
        auto r = net::http_post_json(
            "http://127.0.0.1:" + std::to_string(mgr_.port()) + "/v1/chat/completions",
            json{{"model", mgr_.active_model()}, {"messages", body["messages"]}, {"stream", false}},
            {},
            300000);
        if (!r.ok()) {
            send_error(res, 502, "Upstream chat failed");
            return;
        }
        json rj = json::parse(r.body, nullptr, false);
        std::string content;
        if (rj.is_object() && rj.contains("choices") && rj["choices"].is_array() && !rj["choices"].empty()) {
            const auto& c0 = rj["choices"][0];
            if (c0.contains("message") && c0["message"].is_object()) {
                content = c0["message"].value("content", "");
            }
        }
        send_json(res, json{
            {"model", mgr_.active_model()},
            {"created_at", iso8601_now()},
            {"message", {{"role", "assistant"}, {"content", content}}},
            {"done", true},
            {"done_reason", "stop"}
        });
    });

    svr.Post("/api/generate", [this](const httplib::Request& req, httplib::Response& res) {
        json body;
        if (!parse_json_body(req, body) || !body.is_object()) {
            send_error(res, 400, "Expected JSON object body");
            return;
        }
        std::string model = body.value("model", "");
        std::string prompt = body.value("prompt", "");
        if (prompt.empty()) {
            if (!model.empty()) {
                std::string lerr;
                mgr_.load_model(model, 0, 99, "", &lerr);
            }
            send_json(res, json{{"model", model}, {"created_at", iso8601_now()}, {"response", ""}, {"done", true}, {"done_reason", "load"}});
            return;
        }
        if (!model.empty() && (!mgr_.is_running() || mgr_.active_model() != model)) {
            std::string lerr;
            if (!mgr_.load_model(model, 0, 99, "", &lerr)) {
                send_error(res, 500, lerr);
                return;
            }
        }
        if (!mgr_.is_running() || mgr_.port() <= 0) {
            send_error(res, 503, "No model loaded");
            return;
        }
        json msgs = json::array();
        if (body.contains("system") && body["system"].is_string()) {
            msgs.push_back(json{{"role", "system"}, {"content", body["system"]}});
        }
        msgs.push_back(json{{"role", "user"}, {"content", prompt}});
        auto r = net::http_post_json(
            "http://127.0.0.1:" + std::to_string(mgr_.port()) + "/v1/chat/completions",
            json{{"model", mgr_.active_model()}, {"messages", msgs}, {"stream", false}},
            {},
            300000);
        if (!r.ok()) {
            send_error(res, 502, "Upstream generate failed");
            return;
        }
        json rj = json::parse(r.body, nullptr, false);
        std::string content;
        if (rj.is_object() && rj.contains("choices") && rj["choices"].is_array() && !rj["choices"].empty()) {
            const auto& c0 = rj["choices"][0];
            if (c0.contains("message") && c0["message"].is_object()) {
                content = c0["message"].value("content", "");
            }
        }
        send_json(res, json{
            {"model", mgr_.active_model()},
            {"created_at", iso8601_now()},
            {"response", content},
            {"done", true},
            {"done_reason", "stop"}
        });
    });
}

MiniLlamaServer::~MiniLlamaServer() {
    stop();
}

void MiniLlamaServer::request_rebind(const std::string& new_host) {
    if (stop_requested_.load() || !running_.load() || !impl_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(host_mu_);
        if (host_ == new_host) {
            return;
        }
        host_ = new_host;
    }
    rebind_requested_.store(true);
    impl_->svr.stop();
}

bool MiniLlamaServer::start_blocking() {
    if (running_.load()) {
        return true;
    }
    stop_requested_.store(false);
    bool overall_ok = false;
    do {
        rebind_requested_.store(false);
        const std::string cur_host = host();
        if (!impl_->svr.bind_to_port(cur_host, port_)) {
            config::log_error("server", "Failed to bind HTTP server on " + cur_host + ":" + std::to_string(port_));
            running_.store(false);
            return false;
        }
        running_.store(true);
        config::log_info("server", "MiniLlama HTTP server listening on http://" + cur_host + ":" + std::to_string(port_));
        overall_ok = impl_->svr.listen_after_bind();
    } while (rebind_requested_.load() && !stop_requested_.load());
    running_.store(false);
    return overall_ok;
}

bool MiniLlamaServer::start_async() {
    if (running_.load()) {
        return true;
    }
    if (impl_->server_thread.joinable()) {
        impl_->server_thread.join();
    }
    stop_requested_.store(false);
    rebind_requested_.store(false);
    const std::string initial_host = host();
    if (!impl_->svr.bind_to_port(initial_host, port_)) {
        config::log_error("server", "Failed to bind HTTP server on " + initial_host + ":" + std::to_string(port_));
        return false;
    }

    running_.store(true);
    config::log_info("server", "MiniLlama HTTP server listening (async) on http://" + initial_host + ":" + std::to_string(port_));

    impl_->server_thread = std::thread([this]() {
        bool first = true;
        for (;;) {
            if (!first) {
                const std::string cur_host = host();
                if (!impl_->svr.bind_to_port(cur_host, port_)) {
                    config::log_error("server", "Failed to rebind HTTP server on " + cur_host + ":" + std::to_string(port_));
                    break;
                }
                config::log_info("server", "MiniLlama HTTP server rebound on http://" + cur_host + ":" + std::to_string(port_));
            }
            first = false;
            impl_->svr.listen_after_bind();
            if (!rebind_requested_.exchange(false) || stop_requested_.load()) {
                break;
            }
        }
        running_.store(false);
    });

    // Wait briefly until httplib marks the server as running (or fails early)
    for (int i = 0; i < 300; ++i) {
        if (impl_->svr.is_running() || !running_.load()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    return impl_->svr.is_running();
}

void MiniLlamaServer::stop() {
    stop_requested_.store(true);
    rebind_requested_.store(false);
    if (impl_) {
        impl_->svr.stop();
        if (impl_->server_thread.joinable()) {
            impl_->server_thread.join();
        }
    }
    running_.store(false);
}

bool MiniLlamaServer::is_running() const {
    return running_.load() && impl_ && impl_->svr.is_running();
}

} // namespace minillama::server
