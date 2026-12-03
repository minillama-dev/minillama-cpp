#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "minillama/comfy.hpp"
#include "minillama/config.hpp"
#include "minillama/embedded_python.hpp"
#include "minillama/engines.hpp"
#include "minillama/hw.hpp"
#include "minillama/lan.hpp"
#include "minillama/models.hpp"
#include "minillama/net.hpp"
#include "minillama/sd_convert.hpp"
#include "minillama/server.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

static int g_failures = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "[FAIL] " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")\n";       \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

static uint16_t f32_to_f16_bits(float v) {
    uint32_t x = 0;
    std::memcpy(&x, &v, sizeof(x));
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7BFFu);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

static float f16_bits_to_f32(uint16_t h) {
    uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            float f = static_cast<float>(mant) / 1024.0f * (1.0f / 16384.0f);
            return (h & 0x8000u) ? -f : f;
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

static void write_synthetic_safetensors(const fs::path& path,
                                      const std::vector<std::tuple<std::string, std::string, std::vector<int64_t>, std::vector<uint8_t>>>& tensors) {
    json hdr = json::object();
    hdr["__metadata__"] = {{"format", "pt"}};
    uint64_t cursor = 0;
    for (const auto& [name, dtype, shape, raw] : tensors) {
        hdr[name] = {
            {"dtype", dtype},
            {"shape", shape},
            {"data_offsets", {cursor, cursor + raw.size()}},
        };
        cursor += raw.size();
    }
    std::string hdr_str = hdr.dump();
    uint64_t hdr_len = hdr_str.size();
    std::ofstream ofs(path, std::ios::binary);
    ofs.write(reinterpret_cast<const char*>(&hdr_len), 8);
    ofs.write(hdr_str.data(), static_cast<std::streamsize>(hdr_str.size()));
    for (const auto& [name, dtype, shape, raw] : tensors) {
        ofs.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    }
}

static void test_fp8_and_sd_convert() {
    using namespace minillama::sd_convert;

    // 1. Scalar FP8 round-trip
    const float samples[] = {0.0f, 1.0f, -1.5f, 0.25f, 448.0f, 9999.0f, -9999.0f};
    for (float v : samples) {
        uint8_t e = f32_to_fp8_e4m3_scalar(v);
        CHECK((e & 0x7Fu) != 0x7Fu, "FP8 encoder must never emit NaN");
    }
    CHECK(std::fabs(fp8_e4m3_to_f32_scalar(f32_to_fp8_e4m3_scalar(1.0f)) - 1.0f) < 1e-4f, "FP8 1.0 roundtrip");
    CHECK(std::fabs(fp8_e4m3_to_f32_scalar(f32_to_fp8_e4m3_scalar(-1.5f)) - (-1.5f)) < 1e-4f, "FP8 -1.5 roundtrip");
    CHECK(std::fabs(fp8_e4m3_to_f32_scalar(f32_to_fp8_e4m3_scalar(9999.0f)) - 448.0f) < 1e-4f, "FP8 clamp +448");
    CHECK(std::fabs(fp8_e4m3_to_f32_scalar(f32_to_fp8_e4m3_scalar(-9999.0f)) - (-448.0f)) < 1e-4f, "FP8 clamp -448");

    // 2. Synthetic SDXL safetensors -> FP8, Q8_0, FP4 (Q4_0)
    fs::path tmp_dir = fs::temp_directory_path() / "minillama_cpp_test_sd";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    std::mt19937 rng(42);
    std::normal_distribution<float> dist(0.0f, 0.35f);
    auto make_f16 = [&](size_t n) {
        std::vector<uint8_t> buf(n * 2);
        for (size_t i = 0; i < n; ++i) {
            uint16_t h = f32_to_f16_bits(dist(rng));
            std::memcpy(buf.data() + i * 2, &h, 2);
        }
        return buf;
    };
    std::vector<uint8_t> bias(64 * 4, 0);
    auto lin_raw = make_f16(64 * 256);
    auto conv_raw = make_f16(32 * 32 * 3 * 3);
    auto vae_raw = make_f16(64 * 256);

    fs::path src = tmp_dir / "demo_sdxl.safetensors";
    write_synthetic_safetensors(src, {
        {"model.diffusion_model.attn.to_q.weight", "F16", {64, 256}, lin_raw},
        {"model.diffusion_model.conv.weight", "F16", {32, 32, 3, 3}, conv_raw},
        {"first_stage_model.decoder.conv_out.weight", "F16", {64, 256}, vae_raw},
        {"model.diffusion_model.attn.to_q.bias", "F32", {64}, bias},
    });
    fs::path cache_dir = tmp_dir / "cache";

    auto r_fp8 = convert_sd_for_phone(src, "fp8", cache_dir);
    CHECK(r_fp8.ok, "FP8 conversion succeeded: " + r_fp8.error);
    CHECK(r_fp8.output_filename == "demo_sdxl_fp8.safetensors", "FP8 filename");
    CHECK(r_fp8.output_bytes < r_fp8.input_bytes, "FP8 output smaller than input");

    auto r_fp8_cached = convert_sd_for_phone(src, "fp8", cache_dir);
    CHECK(r_fp8_cached.ok && r_fp8_cached.cache_hit, "FP8 second call hits cache");

    auto r_q8 = convert_sd_for_phone(src, "q8_0", cache_dir);
    CHECK(r_q8.ok, "Q8_0 GGUF conversion succeeded: " + r_q8.error);
    CHECK(r_q8.output_filename == "demo_sdxl_q8_0.gguf", "Q8_0 filename");

    auto r_fp4 = convert_sd_for_phone(src, "fp4", cache_dir);
    CHECK(r_fp4.ok, "FP4 (Q4_0) GGUF conversion succeeded: " + r_fp4.error);
    CHECK(r_fp4.output_filename == "demo_sdxl_q4_0.gguf", "FP4 filename");
    CHECK(r_fp4.output_bytes < r_q8.output_bytes, "FP4 smaller than Q8_0");

    // Verify GGUF v3 header magic on FP4 output
    std::ifstream ifs(r_fp4.output_path, std::ios::binary);
    char magic[4] = {};
    uint32_t ver = 0;
    ifs.read(magic, 4);
    ifs.read(reinterpret_cast<char*>(&ver), 4);
    CHECK(std::memcmp(magic, "GGUF", 4) == 0 && ver == 3, "Valid GGUF v3 header on FP4");

    // Verify Q4_0 numerical accuracy directly
    std::vector<float> test_vec(1024);
    for (float& x : test_vec) x = dist(rng);
    std::vector<uint8_t> q4_buf((test_vec.size() / 32) * 18);
    quantize_q4_0(test_vec.data(), q4_buf.data(), test_vec.size());
    double mae = 0.0;
    for (size_t b = 0; b < test_vec.size() / 32; ++b) {
        uint16_t d_bits = 0;
        std::memcpy(&d_bits, q4_buf.data() + b * 18, 2);
        float d = f16_bits_to_f32(d_bits);
        for (size_t j = 0; j < 16; ++j) {
            uint8_t packed = q4_buf[b * 18 + 2 + j];
            float v0 = d * static_cast<float>(static_cast<int>(packed & 0x0Fu) - 8);
            float v1 = d * static_cast<float>(static_cast<int>((packed >> 4) & 0x0Fu) - 8);
            mae += std::fabs(v0 - test_vec[b * 32 + j]);
            mae += std::fabs(v1 - test_vec[b * 32 + 16 + j]);
        }
    }
    mae /= static_cast<double>(test_vec.size());
    CHECK(mae < 0.08, "Q4_0 dequantization MAE < 0.08");

    fs::remove_all(tmp_dir, ec);
}

static void test_hw_sha256_and_live_http_server() {
    auto sys = minillama::hw::detect_system(true);
    CHECK(sys.cpu_cores_logical >= 1, "CPU cores >= 1");
    CHECK(sys.ram_total_mb > 512, "RAM total > 512 MB");

    std::string h = minillama::net::sha256_bytes("hello", 5);
    CHECK(h == "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824", "BCrypt SHA-256 matches RFC vector");

    auto py = minillama::embedded_python::status();
    CHECK(!py.root_dir.empty(), "Embedded Python root_dir configured");

    minillama::engines::EngineManager mgr;
    int port = minillama::engines::pick_free_port();
    CHECK(port > 1024, "Picked free ephemeral port");

    minillama::server::MiniLlamaServer srv(mgr, "127.0.0.1", port);
    CHECK(srv.start_async(), "HTTP daemon started async");

    std::string base = "http://127.0.0.1:" + std::to_string(port);
    auto r_health = minillama::net::http_get(base + "/api/health");
    CHECK(r_health.ok(), "GET /api/health returned 200");
    auto jh = json::parse(r_health.body);
    CHECK(jh.value("ok", false) && jh.value("runtime", "") == "cpp", "/api/health reports cpp runtime");

    auto r_py = minillama::net::http_get(base + "/api/python/status");
    CHECK(r_py.ok(), "GET /api/python/status returned 200");

    auto r_pc = minillama::net::http_get(base + "/api/android/pc-models");
    CHECK(r_pc.ok(), "GET /api/android/pc-models returned 200");

    auto r_ui = minillama::net::http_get(base + "/");
    CHECK(r_ui.ok() && r_ui.body.find("<html") != std::string::npos, "GET / serves dashboard HTML");
    CHECK(r_ui.body.find("html[data-platform=\"pc\"]") != std::string::npos, "GET / includes strict PC GUI separation rules");

    // Verify full dashboard route parity (zero 404s)
    const std::vector<std::string> required_get_routes = {
        "/healthz",
        "/api/app/ui-version",
        "/api/app/update-status",
        "/api/status",
        "/api/ps",
        "/api/hw",
        "/api/performance",
        "/api/recommendations",
        "/api/config",
        "/api/models",
        "/api/engines",
        "/api/modules",
        "/api/modules/install-status",
        "/api/comfy/status",
        "/api/media/models",
        "/api/media/presets",
        "/api/media/prompts",
        "/api/media/gallery",
        "/api/media/jobs",
        "/api/media/pull-status",
        "/api/lan",
        "/api/android/apk-version",
        "/api/android/build-status",
        "/api/android/crash-logs",
        "/api/providers",
        "/api/mcp/servers",
        "/api/extensions",
        "/api/version",
        "/api/tags",
        "/v1/models",
        "/minillama/ps",
        "/minillama/boot",
        "/minillama/stats",
        "/minillama/notices",
        "/minillama/models",
        "/minillama/models/pull-status",
        "/minillama/engines",
        "/minillama/engines/all",
        "/minillama/engines/update-status",
        "/minillama/update-status",
        "/minillama/performance",
        "/minillama/lan",
        "/minillama/lan/code",
        "/minillama/engine-question",
        "/minillama/tune-question"
    };
    for (const auto& route : required_get_routes) {
        auto r = minillama::net::http_get(base + route, {{"X-MiniLlama", "1"}});
        CHECK(r.ok(), "GET " + route + " returned HTTP " + std::to_string(r.status));
    }

    auto r_eng_all = minillama::net::http_get(base + "/minillama/engines/all");
    auto j_eng_all = json::parse(r_eng_all.body, nullptr, false);
    CHECK(j_eng_all.is_object() && j_eng_all.contains("engines") && j_eng_all["engines"].is_array() &&
              j_eng_all["engines"].size() >= 5,
          "/minillama/engines/all lists all 5 engine families");

    auto r_mmodels = minillama::net::http_get(base + "/minillama/models");
    auto j_mmodels = json::parse(r_mmodels.body, nullptr, false);
    CHECK(j_mmodels.is_object() && j_mmodels.contains("models") && j_mmodels["models"].is_array(),
          "/minillama/models wraps models in object");

    auto r_perf = minillama::net::http_get(base + "/minillama/performance");
    auto j_perf = json::parse(r_perf.body, nullptr, false);
    CHECK(j_perf.is_object() && j_perf.contains("host") && j_perf.contains("profiles") && j_perf.contains("tuning"),
          "/minillama/performance includes host, profiles, and tuning objects");

    auto r_media = minillama::net::http_get(base + "/api/media/models");
    auto j_media = json::parse(r_media.body, nullptr, false);
    CHECK(j_media.is_object() && j_media.value("ok", false) && j_media.contains("models") && j_media.contains("samplers"),
          "/api/media/models returns full media_models_payload_json schema");

    auto r_hw = minillama::net::http_get(base + "/api/hw");
    auto j_hw = json::parse(r_hw.body, nullptr, false);
    CHECK(j_hw.is_object() && j_hw.contains("gpu_count") && j_hw.contains("multi_gpu") &&
              j_hw.contains("vram_total_mb") && j_hw.contains("gpus"),
          "/api/hw exposes multi-GPU summary fields");

    auto r_recs = minillama::net::http_get(base + "/api/recommendations");
    auto j_recs = json::parse(r_recs.body, nullptr, false);
    CHECK(j_recs.is_object() && j_recs.value("ok", false) && j_recs.contains("hardware") &&
              j_recs["hardware"].contains("gpu_count") && j_recs["hardware"].contains("multi_gpu") &&
              j_recs["hardware"].contains("llm_budget_gb") && j_recs["hardware"].contains("media_budget_gb") &&
              j_recs["hardware"].contains("gpus"),
          "/api/recommendations exposes multi-GPU hardware & separate LLM/media budgets");

    auto r_upd = minillama::net::http_get(base + "/api/app/update-status");
    auto j_upd = json::parse(r_upd.body, nullptr, false);
    CHECK(j_upd.is_object() && j_upd.value("runtime", "") == "cpp" &&
              j_upd.value("current_version", "") == "0.2.1" &&
              j_upd.contains("include_beta") && j_upd.contains("auto_update"),
          "/api/app/update-status reports cpp 0.2.1 and opt-in beta config");

    // Verify QR code SVG generation directly AND live via /minillama/lan/qr when LAN mode is enabled
    {
        const std::string direct_svg = minillama::lan::qr_svg("http://192.168.1.50:11434/?token=0123456789abcdef0123456789abcdef0123456789abcdef");
        CHECK(direct_svg.find("<svg ") != std::string::npos &&
                  direct_svg.find("<path fill=\"#000000\" d=\"M") != std::string::npos &&
                  direct_svg.find("QR unavailable") == std::string::npos,
              "lan::qr_svg generates valid QR SVG modules for full token URLs");

        const json orig_cfg = minillama::config::load_config();
        auto r_en = minillama::net::http_post_json(base + "/minillama/lan", json{{"enabled", true}});
        CHECK(r_en.ok(), "POST /minillama/lan enabled=true returned 200");
        // Wait briefly for live hot-rebind from 127.0.0.1 -> 0.0.0.0
        for (int i = 0; i < 30 && srv.host() != "0.0.0.0"; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(srv.host() == "0.0.0.0", "Server hot-rebound to 0.0.0.0 when LAN mode enabled");
        auto r_qr = minillama::net::http_get(base + "/minillama/lan/qr");
        auto r_qr_https = minillama::net::http_get(base + "/minillama/lan/qr?https=1");
        minillama::config::save_config(orig_cfg);
        CHECK(r_qr.ok() && r_qr.body.find("<svg ") != std::string::npos &&
                  r_qr.body.find("<path fill=\"#000000\" d=\"M") != std::string::npos,
              "GET /minillama/lan/qr returns valid QR SVG");
        CHECK(r_qr_https.ok() && r_qr_https.body.find("<svg ") != std::string::npos &&
                  r_qr_https.body.find("<path fill=\"#000000\" d=\"M") != std::string::npos,
              "GET /minillama/lan/qr?https=1 falls back cleanly to valid QR SVG");
    }

    srv.stop();
}

int main() {
    minillama::config::ensure_directories();
    test_fp8_and_sd_convert();
    test_hw_sha256_and_live_http_server();

    if (g_failures == 0) {
        std::cout << "[PASS] All MiniLlama C++20 tests passed!\n";
        return 0;
    }
    std::cerr << "[FAIL] " << g_failures << " test(s) failed.\n";
    return 1;
}
