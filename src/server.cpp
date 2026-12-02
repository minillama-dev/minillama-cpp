// MiniLlama C++20 Multi-Threaded HTTP Daemon (cpp-httplib)
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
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

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace minillama::server {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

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

json build_recommendations_json(double override_vram_gb, bool force_refresh) {
    // Always probe real-time available VRAM / free RAM BEFORE recommending models
    const auto sys = hw::detect_system(true);
    uint64_t best_total_mb = 0;
    uint64_t best_avail_mb = 0;
    bool found_gpu = false;
    std::string gpu_name = sys.cpu_name.empty() ? "Local Device" : sys.cpu_name;
    for (const auto& g : sys.gpus) {
        const uint64_t avail = g.vram_free_mb > 0 ? g.vram_free_mb : g.vram_total_mb;
        if (!found_gpu || avail > best_avail_mb) {
            found_gpu = true;
            best_total_mb = g.vram_total_mb;
            best_avail_mb = avail;
            if (!g.name.empty()) gpu_name = g.name;
        }
    }
    const double ram_total_gb = round1(std::max(1.0, static_cast<double>(sys.ram_total_mb) / 1024.0));
    const uint64_t raw_ram_avail = sys.ram_avail_mb > 0 ? sys.ram_avail_mb : (sys.ram_total_mb / 2);
    const double ram_avail_gb = round1(std::max(0.5, static_cast<double>(raw_ram_avail) / 1024.0));
    const double vram_total_gb = best_total_mb > 0 ? round1(static_cast<double>(best_total_mb) / 1024.0) : 0.0;
    const double vram_avail_gb = best_total_mb > 0 ? round1(static_cast<double>(best_avail_mb) / 1024.0) : 0.0;
    const double vram_used_gb = round1(std::max(0.0, vram_total_gb - vram_avail_gb));

    double budget_gb = 4.0;
    std::string mode = "gpu";
    if (override_vram_gb > 0.0) {
        budget_gb = round1(override_vram_gb);
        mode = "custom";
    } else if (best_total_mb >= 1024) {
        // Strictly cap recommendations to currently AVAILABLE free VRAM minus 0.5 GB KV headroom
        budget_gb = round1(std::max(0.0, vram_avail_gb - 0.5));
        mode = "gpu";
    } else {
        budget_gb = round1(std::max(0.5, ram_avail_gb - 1.0));
        mode = "ram";
    }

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
            json tags = json::array({"Trending #" + std::to_string(rank), quant});
            if (has_vision) tags.push_back("Vision");

            llm_list.push_back(json{
                {"id", repo_id},
                {"name", clean_nm},
                {"spec", spec},
                {"quant", quant},
                {"params_b", round1(params_b)},
                {"est_gb", est_gb},
                {"vision", has_vision},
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
        {"Qwen/Qwen3-32B-GGUF", "Qwen3 32B", "Qwen/Qwen3-32B-GGUF:Q4_K_M", "Q4_K_M", 32.8, 20.4, false, "Desktop powerhouse for complex coding, architecture, and deep reasoning."},
        {"ggml-org/gemma-3-27b-it-GGUF", "Gemma 3 27B Vision", "ggml-org/gemma-3-27b-it-GGUF:Q4_K_M", "Q4_K_M", 27.0, 17.2, true, "Flagship multimodal model with visual understanding for 20 GB+ VRAM."},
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
        if (c.est_gb > budget_gb) continue;
        std::string lid = to_lower_ascii(c.id);
        if (std::find(seen_ids.begin(), seen_ids.end(), lid) != seen_ids.end()) continue;
        json tags = json::array({c.quant});
        if (c.vision) tags.push_back("Vision");
        llm_list.push_back(json{
            {"id", c.id}, {"name", c.name}, {"spec", c.spec}, {"quant", c.quant},
            {"params_b", c.params_b}, {"est_gb", c.est_gb}, {"vision", c.vision},
            {"likes", 0}, {"downloads", 0}, {"trending", false},
            {"installed", is_installed(c.id, c.name)}, {"fits", true},
            {"desc", c.desc}, {"tags", tags}
        });
    }

    auto filter_media = [&](const json& items) -> json {
        json fitted = json::array();
        for (auto it : items) {
            const double est = it.value("est_gb", 0.0);
            if (est <= budget_gb) {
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
            {"backend", sys.recommended_backend},
            {"vram_gb", vram_total_gb},
            {"vram_total_gb", vram_total_gb},
            {"vram_avail_gb", vram_avail_gb},
            {"vram_used_gb", vram_used_gb},
            {"free_measured", true},
            {"ram_gb", ram_total_gb},
            {"ram_total_gb", ram_total_gb},
            {"ram_avail_gb", ram_avail_gb},
            {"budget_gb", budget_gb},
            {"mode", mode}
        }},
        {"llm", llm_list},
        {"image", filter_media(img_all)},
        {"music", filter_media(mus_all)},
        {"video", filter_media(vid_all)}
    };
}

} // namespace

struct MiniLlamaServer::Impl {
    httplib::Server svr;
    std::thread server_thread;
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

    // Ensure CORS headers are attached on every response
    svr.set_post_routing_handler([](const httplib::Request&, httplib::Response& res) {
        add_cors_headers(res);
    });

    // Global CORS preflight
    svr.Options(R"(/.*)", [](const httplib::Request&, httplib::Response& res) {
        add_cors_headers(res);
        res.status = 204;
    });

    // -------------------------------------------------------------------------
    // Static UI & PWA routes
    // -------------------------------------------------------------------------
    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        serve_static_asset(res,
                           config::assets_dir() / "dashboard.html",
                           "text/html; charset=utf-8",
                           true,
                           kFallbackDashboardHtml);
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

    svr.Get("/manifest.json", [](const httplib::Request&, httplib::Response& res) {
        serve_static_asset(res,
                           config::assets_dir() / "manifest.json",
                           "application/manifest+json; charset=utf-8",
                           true,
                           kFallbackManifestJson);
    });

    svr.Get("/sw.js", [](const httplib::Request&, httplib::Response& res) {
        res.set_header("Service-Worker-Allowed", "/");
        serve_static_asset(res,
                           config::assets_dir() / "sw.js",
                           "application/javascript; charset=utf-8",
                           true,
                           kFallbackSwJs);
    });

    // -------------------------------------------------------------------------
    // Core status & hardware routes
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

    auto status_handler = [this](const httplib::Request&, httplib::Response& res) {
        auto sys = hw::detect_system(false);
        json body = {
            {"daemon", {
                {"runtime", "cpp"},
                {"version", config::kVersion},
                {"host", host_},
                {"port", port_}
            }},
            {"engine", mgr_.status_json()},
            {"hw", hw::system_info_to_json(sys)},
            {"python", embedded_python::status_json()},
            {"comfy", comfy::comfy_status_json()}
        };
        send_json(res, body);
    };
    svr.Get("/api/status", status_handler);
    svr.Get("/api/ps", status_handler);

    svr.Get("/api/hw", [](const httplib::Request& req, httplib::Response& res) {
        const bool refresh = req.has_param("refresh") &&
                             (req.get_param_value("refresh") == "1" ||
                              req.get_param_value("refresh") == "true");
        auto sys = hw::detect_system(refresh);
        send_json(res, hw::system_info_to_json(sys));
    });

    svr.Get("/api/performance", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, hw::live_performance_snapshot());
    });
    svr.Get("/minillama/performance", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, hw::live_performance_snapshot());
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
    svr.Get("/minillama/notices", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, json{{"notices", json::array()}});
    });
    svr.Get("/api/recommendations", [](const httplib::Request& req, httplib::Response& res) {
        double vram_override = 0.0;
        if (req.has_param("vram_gb")) {
            try { vram_override = std::stod(req.get_param_value("vram_gb")); } catch (...) {}
        }
        const bool refresh = req.has_param("refresh") &&
                             (req.get_param_value("refresh") == "1" || req.get_param_value("refresh") == "true");
        send_json(res, build_recommendations_json(vram_override, refresh));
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
        if (!cfg.is_object()) {
            cfg = json::object();
        }
        for (auto it = patch.begin(); it != patch.end(); ++it) {
            cfg[it.key()] = it.value();
        }
        config::save_config(cfg);
        send_json(res, json{{"ok", true}, {"config", cfg}});
    });

    // -------------------------------------------------------------------------
    // Model & engine routes
    // -------------------------------------------------------------------------
    auto list_models_handler = [](const httplib::Request&, httplib::Response& res) {
        send_json(res, models::list_models_json());
    };
    svr.Get("/api/models", list_models_handler);
    svr.Get("/minillama/models", list_models_handler);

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

    svr.Post("/api/load", [this](const httplib::Request& req, httplib::Response& res) {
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
        if (body.contains("ctx_size") && body["ctx_size"].is_number_integer()) {
            ctx_size = body["ctx_size"].get<int>();
        } else if (body.contains("ctx") && body["ctx"].is_number_integer()) {
            ctx_size = body["ctx"].get<int>();
        }

        int n_gpu_layers = 99;
        if (body.contains("n_gpu_layers") && body["n_gpu_layers"].is_number_integer()) {
            n_gpu_layers = body["n_gpu_layers"].get<int>();
        } else if (body.contains("gpu_layers") && body["gpu_layers"].is_number_integer()) {
            n_gpu_layers = body["gpu_layers"].get<int>();
        }

        std::string extra_args;
        if (body.contains("extra_args") && body["extra_args"].is_string()) {
            extra_args = body["extra_args"].get<std::string>();
        }

        std::string err;
        if (!mgr_.load_model(model_name, ctx_size, n_gpu_layers, extra_args, &err)) {
            send_error(res, 500, err.empty() ? "Failed to load model" : err);
            return;
        }
        send_json(res, json{{"ok", true}, {"engine", mgr_.status_json()}});
    });

    auto stop_engine_handler = [this](const httplib::Request&, httplib::Response& res) {
        mgr_.stop();
        send_json(res, json{{"ok", true}, {"engine", mgr_.status_json()}});
    };
    svr.Post("/api/unload", stop_engine_handler);
    svr.Post("/api/stop", stop_engine_handler);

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

    // -------------------------------------------------------------------------
    // Embedded Python & ComfyUI routes
    // -------------------------------------------------------------------------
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

    svr.Get("/api/media/models", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, comfy::list_sd_checkpoints_json());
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
        send_json(res, json{{"ok", true}, {"status", comfy::media_pull_status_json()}}, 202);
    });

    svr.Get("/api/media/pull-status", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, comfy::media_pull_status_json());
    });

    // -------------------------------------------------------------------------
    // Android / LAN / PC-to-Phone transfer routes
    // -------------------------------------------------------------------------
    svr.Get("/api/lan", [this](const httplib::Request&, httplib::Response& res) {
        send_json(res, lan::lan_info_json(port_));
    });

    svr.Get("/api/android/apk-version", [](const httplib::Request&, httplib::Response& res) {
        send_json(res, lan::apk_version_info_json());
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
        if (req.has_param("file")) {
            name_or_file = req.get_param_value("file");
        } else if (req.has_param("name")) {
            name_or_file = req.get_param_value("name");
        }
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

    svr.Post("/api/android/crash-report", [](const httplib::Request& req, httplib::Response& res) {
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
    });

    auto crash_reports_handler = [](const httplib::Request& req, httplib::Response& res) {
        int limit = 15;
        if (req.has_param("limit")) {
            try {
                limit = std::stoi(req.get_param_value("limit"));
            } catch (...) {
                limit = 15;
            }
        }
        limit = std::clamp(limit, 1, 200);
        send_json(res, lan::list_android_crash_reports_json(limit));
    };
    svr.Get("/api/android/crash-reports", crash_reports_handler);
    svr.Get("/api/android/crash-logs", crash_reports_handler);

    // -------------------------------------------------------------------------
    // OpenAI-compatible proxy routes
    // -------------------------------------------------------------------------
    auto openai_models_handler = [this](const httplib::Request&, httplib::Response& res) {
        const auto local_models = models::list_models();
        const bool running = mgr_.is_running();
        const std::string active = running ? mgr_.active_model() : std::string{};
        const int64_t now = current_unix_timestamp();

        json data = json::array();
        bool active_seen = false;
        for (const auto& m : local_models) {
            const bool is_loaded = running && !active.empty() && m.name == active;
            if (is_loaded) {
                active_seen = true;
            }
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

        send_json(res, json{
            {"object", "list"},
            {"data", std::move(data)}
        });
    };
    svr.Get("/v1/models", openai_models_handler);
    svr.Get("/models", openai_models_handler);

    auto proxy_openai_post = [this](const std::string& target_path) {
        return [this, target_path](const httplib::Request& req, httplib::Response& res) {
            if (!mgr_.is_running() || mgr_.port() <= 0) {
                send_error(res,
                           503,
                           "No model is currently loaded. Load a model via POST /api/load first.",
                           "service_unavailable");
                return;
            }

            const int backend_port = mgr_.port();
            bool want_stream = false;
            try {
                if (!req.body.empty()) {
                    const auto parsed = json::parse(req.body);
                    if (parsed.is_object() && parsed.contains("stream") && parsed["stream"].is_boolean()) {
                        want_stream = parsed["stream"].get<bool>();
                    }
                }
            } catch (...) {
                // Forward raw body to backend even if non-standard JSON
            }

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
                                if (len == 0) {
                                    return true;
                                }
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
                           "Failed to reach upstream llama-server on port " + std::to_string(backend_port),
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
}

MiniLlamaServer::~MiniLlamaServer() {
    stop();
}

bool MiniLlamaServer::start_blocking() {
    if (running_.load()) {
        return true;
    }
    if (!impl_->svr.bind_to_port(host_, port_)) {
        config::log_error("server", "Failed to bind HTTP server on " + host_ + ":" + std::to_string(port_));
        return false;
    }
    running_.store(true);
    config::log_info("server", "MiniLlama HTTP server listening on http://" + host_ + ":" + std::to_string(port_));
    const bool ok = impl_->svr.listen_after_bind();
    running_.store(false);
    return ok;
}

bool MiniLlamaServer::start_async() {
    if (running_.load()) {
        return true;
    }
    if (impl_->server_thread.joinable()) {
        impl_->server_thread.join();
    }
    if (!impl_->svr.bind_to_port(host_, port_)) {
        config::log_error("server", "Failed to bind HTTP server on " + host_ + ":" + std::to_string(port_));
        return false;
    }

    running_.store(true);
    config::log_info("server", "MiniLlama HTTP server listening (async) on http://" + host_ + ":" + std::to_string(port_));

    impl_->server_thread = std::thread([this]() {
        impl_->svr.listen_after_bind();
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
