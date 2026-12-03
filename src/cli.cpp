// MiniLlama C++20 Native Command-Line Interface
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#endif

#include "minillama/cli.hpp"
#include "minillama/comfy.hpp"
#include "minillama/config.hpp"
#include "minillama/embedded_python.hpp"
#include "minillama/engines.hpp"
#include "minillama/hw.hpp"
#include "minillama/models.hpp"
#include "minillama/net.hpp"
#include "minillama/sd_convert.hpp"
#include "minillama/server.hpp"
#include "minillama/tray.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace minillama::cli {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

std::atomic<bool> g_stop_requested{false};
server::MiniLlamaServer* g_active_server = nullptr;
engines::EngineManager* g_active_engine = nullptr;

void trigger_shutdown() {
    g_stop_requested.store(true);
    if (g_active_server) {
        g_active_server->stop();
    }
    if (g_active_engine) {
        g_active_engine->stop();
    }
}

void signal_handler(int /*sig*/) {
    trigger_shutdown();
}

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT ||
        ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT ||
        ctrl_type == CTRL_SHUTDOWN_EVENT) {
        trigger_shutdown();
        return TRUE;
    }
    return FALSE;
}
#endif

void install_shutdown_handlers(server::MiniLlamaServer* svr, engines::EngineManager* mgr) {
    g_stop_requested.store(false);
    g_active_server = svr;
    g_active_engine = mgr;
#ifdef _WIN32
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#else
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);
#endif
}

void clear_shutdown_handlers() {
#ifdef _WIN32
    SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
#else
    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
#endif
    g_active_server = nullptr;
    g_active_engine = nullptr;
}

std::string format_bytes(uint64_t bytes) {
    std::ostringstream oss;
    oss << std::fixed;
    if (bytes >= (1ULL << 30)) {
        oss << std::setprecision(2) << (static_cast<double>(bytes) / static_cast<double>(1ULL << 30)) << " GB";
    } else if (bytes >= (1ULL << 20)) {
        oss << std::setprecision(1) << (static_cast<double>(bytes) / static_cast<double>(1ULL << 20)) << " MB";
    } else if (bytes >= (1ULL << 10)) {
        oss << std::setprecision(1) << (static_cast<double>(bytes) / static_cast<double>(1ULL << 10)) << " KB";
    } else {
        oss << bytes << " B";
    }
    return oss.str();
}

std::string format_mb(uint64_t mb) {
    std::ostringstream oss;
    oss << std::fixed;
    if (mb >= 1024) {
        oss << std::setprecision(2) << (static_cast<double>(mb) / 1024.0) << " GB";
    } else {
        oss << mb << " MB";
    }
    return oss.str();
}

std::string progress_bar(int pct, int width = 28) {
    pct = std::clamp(pct, 0, 100);
    const int filled = (pct * width) / 100;
    std::string bar;
    bar.reserve(static_cast<size_t>(width) + 2);
    bar.push_back('[');
    for (int i = 0; i < width; ++i) {
        if (i < filled) bar.push_back('=');
        else if (i == filled && pct < 100) bar.push_back('>');
        else bar.push_back(' ');
    }
    bar.push_back(']');
    return bar;
}

int default_port_from_config() {
    const json cfg = config::load_config();
    const int p = config::get_int(cfg, "port", 11434);
    return (p > 0 && p <= 65535) ? p : 11434;
}

std::string default_host_from_config() {
    const json cfg = config::load_config();
    if (config::get_bool(cfg, "lan_mode", false)) {
        return "0.0.0.0";
    }
    const std::string h = config::get_string(cfg, "host", "127.0.0.1");
    return h.empty() ? std::string("127.0.0.1") : h;
}

void print_help() {
    std::cout
        << "MiniLlama C++ " << config::kVersion << " — Native Local AI Daemon & Toolkit\n\n"
        << "Usage:\n"
        << "  minillama <command> [options]\n\n"
        << "Commands:\n"
        << "  daemon [--host 0.0.0.0] [--port 11434] [--tray] [--background]\n"
        << "      Start the native multi-threaded HTTP daemon (with tray or hidden in background)\n\n"
        << "  app [--port 11434] [--host 0.0.0.0]\n"
        << "      Start background daemon + system tray and open the native MiniLlama Desktop App\n\n"
        << "  autostart [on|off|status]\n"
        << "      Enable, disable, or check automatic background startup on login\n\n"
        << "  kill [--port 11434]\n"
        << "      Stop the running background MiniLlama daemon and system tray\n\n"
        << "  list\n"
        << "      List local GGUF LLM models and Stable Diffusion checkpoints\n\n"
        << "  hw\n"
        << "      Detect CPU, RAM, DXGI GPUs, and recommended inference backend\n\n"
        << "  engines [install [auto|cuda|vulkan|cpu]]\n"
        << "      List installed inference engines or install llama.cpp\n\n"
        << "  pull <spec> [--token <hf_token>]\n"
        << "      Download a GGUF model from HuggingFace or direct URL with live progress\n\n"
        << "  rm <name>\n"
        << "      Delete a local GGUF model\n\n"
        << "  load <model> [--port 11434] [--ctx N] [--gpu-layers N] [--extra \"...\"]\n"
        << "      Load a model into the running daemon (or directly in foreground if no daemon)\n\n"
        << "  stop [--port 11434]\n"
        << "      Unload the active model in the running daemon\n\n"
        << "  ps [--port 11434]\n"
        << "      Show running daemon, active model, and hardware status\n\n"
        << "  convert <src.safetensors> [--format fp8|fp4|q8_0] [--out <dir>]\n"
        << "      Convert a Stable Diffusion checkpoint for mobile using native C++ multi-threading\n\n"
        << "  python status|install\n"
        << "      Inspect or install the optional Embedded Python runtime (for ComfyUI)\n\n"
        << "  comfy status|install|start|stop\n"
        << "      Manage optional ComfyUI media backend\n\n"
        << "  version\n"
        << "      Print MiniLlama C++ version\n\n"
        << "  --help, -h\n"
        << "      Show this help message\n";
}

int cmd_daemon(const std::vector<std::string>& args) {
    std::string host = default_host_from_config();
    int port = default_port_from_config();
    bool use_tray = false;
    bool background = false;

    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--host" && i + 1 < args.size()) {
            host = args[++i];
        } else if (args[i] == "--port" && i + 1 < args.size()) {
            try {
                port = std::stoi(args[++i]);
            } catch (...) {
                std::cerr << "Invalid --port value\n";
                return 1;
            }
        } else if (args[i] == "--tray") {
            use_tray = true;
        } else if (args[i] == "--background" || args[i] == "--bg") {
            background = true;
        }
    }

    if (background) {
        if (tray::launch_desktop_app_host(port, true)) {
            std::cout << "MiniLlama background daemon + tray started on http://127.0.0.1:" << port << "/\n";
            return 0;
        }
    }

    engines::EngineManager mgr;
    server::MiniLlamaServer svr(mgr, host, port);
    install_shutdown_handlers(&svr, &mgr);

    if (use_tray) {
        if (!svr.start_async()) {
            std::cerr << "Failed to bind MiniLlama daemon on " << host << ":" << port << "\n";
            clear_shutdown_handlers();
            return 1;
        }
        std::cout << "MiniLlama C++ " << config::kVersion
                  << " listening on http://" << host << ":" << port << " (tray mode)\n";
        const int rc = tray::run_tray_loop(port, [&]() {
            svr.stop();
            mgr.stop();
        });
        svr.stop();
        mgr.stop();
        clear_shutdown_handlers();
        return rc;
    }

    std::cout << "MiniLlama C++ " << config::kVersion
              << " listening on http://" << host << ":" << port << "\n"
              << "Press Ctrl+C to stop.\n";
    const bool ok = svr.start_blocking();
    mgr.stop();
    clear_shutdown_handlers();
    return ok ? 0 : 1;
}

int cmd_app(const std::vector<std::string>& args) {
    std::string host = default_host_from_config();
    int port = default_port_from_config();
    bool foreground = false;

    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--host" && i + 1 < args.size()) {
            host = args[++i];
        } else if (args[i] == "--port" && i + 1 < args.size()) {
            try {
                port = std::stoi(args[++i]);
            } catch (...) {
                std::cerr << "Invalid --port value\n";
                return 1;
            }
        } else if (args[i] == "--foreground" || args[i] == "--fg") {
            foreground = true;
        }
    }

    // Prefer the dedicated windowless Desktop App + System Tray host (minillama-app.exe on Windows)
    if (!foreground && tray::launch_desktop_app_host(port, false)) {
        std::cout << "MiniLlama Desktop App + System Tray running on http://127.0.0.1:" << port << "/\n";
        return 0;
    }

    // Check if daemon is already listening on this port; if so, just open the app UI
    {
        net::HttpResponse hr = net::http_get("http://127.0.0.1:" + std::to_string(port) + "/healthz", {}, 800);
        if (hr.status == 200) {
            tray::open_dashboard_in_app(port);
            return 0;
        }
    }

    engines::EngineManager mgr;
    server::MiniLlamaServer svr(mgr, host, port);
    install_shutdown_handlers(&svr, &mgr);

    if (!svr.start_async()) {
        std::cerr << "Failed to start MiniLlama daemon on " << host << ":" << port << "\n";
        clear_shutdown_handlers();
        return 1;
    }

    std::cout << "MiniLlama C++ " << config::kVersion
              << " running at http://127.0.0.1:" << port << "/\n";
    tray::open_dashboard_in_app(port);

    const int rc = tray::run_tray_loop(port, [&]() {
        svr.stop();
        mgr.stop();
    });

    svr.stop();
    mgr.stop();
    clear_shutdown_handlers();
    return rc;
}

int cmd_autostart(const std::vector<std::string>& args) {
    const std::string sub = args.empty() ? "status" : args[0];
    if (sub == "on" || sub == "enable") {
        if (!tray::set_autostart(true)) {
            std::cerr << "Failed to enable MiniLlama login autostart.\n";
            return 1;
        }
        std::cout << "Autostart enabled (MiniLlama will start automatically in the background at login).\n";
        return 0;
    }
    if (sub == "off" || sub == "disable") {
        if (!tray::set_autostart(false)) {
            std::cerr << "Failed to disable MiniLlama login autostart.\n";
            return 1;
        }
        std::cout << "Autostart disabled.\n";
        return 0;
    }
    if (sub == "status") {
        std::cout << "Autostart: " << (tray::is_autostart_enabled() ? "enabled" : "disabled") << "\n";
        return 0;
    }
    std::cerr << "Usage: minillama autostart on|off|status\n";
    return 1;
}

int cmd_kill(const std::vector<std::string>& args) {
    int port = default_port_from_config();
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--port" && i + 1 < args.size()) {
            try { port = std::stoi(args[++i]); } catch (...) {}
        }
    }
    bool stopped = tray::stop_desktop_app_host(port);
    auto hr = net::http_post_json("http://127.0.0.1:" + std::to_string(port) + "/api/shutdown", json::object(), {}, 2000);
    if (hr.status == 200) stopped = true;
    std::cout << (stopped ? "MiniLlama background daemon stopped.\n" : "No running MiniLlama daemon found.\n");
    return 0;
}

int cmd_list() {
    const auto ggufs = models::list_models();
    std::cout << "=== Local GGUF Models (" << ggufs.size() << ") ===\n";
    if (ggufs.empty()) {
        std::cout << "  (none found in " << config::models_dir().string() << ")\n";
    } else {
        std::cout << std::left
                  << std::setw(36) << "NAME"
                  << std::setw(12) << "ARCH"
                  << std::setw(10) << "QUANT"
                  << std::setw(12) << "SIZE"
                  << std::setw(10) << "CTX"
                  << "VISION\n";
        std::cout << std::string(88, '-') << "\n";
        for (const auto& m : ggufs) {
            std::string display_name = m.name;
            if (display_name.size() > 34) {
                display_name = display_name.substr(0, 31) + "...";
            }
            std::cout << std::left
                      << std::setw(36) << display_name
                      << std::setw(12) << (m.arch.empty() ? "-" : m.arch)
                      << std::setw(10) << (m.quant.empty() ? "-" : m.quant)
                      << std::setw(12) << format_bytes(m.size_bytes)
                      << std::setw(10) << (m.context_length > 0 ? std::to_string(m.context_length) : "-")
                      << (m.vision ? "yes" : "no") << "\n";
        }
    }

    const auto sds = comfy::list_sd_checkpoints();
    std::cout << "\n=== Stable Diffusion Checkpoints (" << sds.size() << ") ===\n";
    if (sds.empty()) {
        std::cout << "  (none found)\n";
    } else {
        std::cout << std::left
                  << std::setw(38) << "NAME"
                  << std::setw(14) << "FAMILY"
                  << std::setw(10) << "KIND"
                  << std::setw(12) << "SIZE"
                  << "FILE\n";
        std::cout << std::string(90, '-') << "\n";
        for (const auto& sd : sds) {
            std::string display_name = sd.name;
            if (display_name.size() > 36) {
                display_name = display_name.substr(0, 33) + "...";
            }
            std::cout << std::left
                      << std::setw(38) << display_name
                      << std::setw(14) << sd.family
                      << std::setw(10) << sd.kind
                      << std::setw(12) << format_bytes(sd.size_bytes)
                      << sd.file << "\n";
        }
    }
    return 0;
}

int cmd_hw() {
    const auto info = hw::detect_system(true);
    std::cout << "=== Hardware & Compute Detection ===\n"
              << "  OS:                  " << info.os_name << "\n"
              << "  CPU:                 " << info.cpu_name << "\n"
              << "  CPU Cores:           " << info.cpu_cores_physical << " physical / "
              << info.cpu_cores_logical << " logical\n"
              << "  System RAM:          " << format_mb(info.ram_total_mb)
              << " total (" << format_mb(info.ram_avail_mb) << " available)\n"
              << "  Recommended Backend: " << info.recommended_backend << "\n";

    std::cout << "\n=== DXGI GPUs (" << info.gpus.size() << ") ===\n";
    if (info.gpus.empty()) {
        std::cout << "  (no dedicated/integrated GPUs detected)\n";
    } else {
        for (size_t i = 0; i < info.gpus.size(); ++i) {
            const auto& g = info.gpus[i];
            std::cout << "  [" << i << "] " << g.name
                      << " (" << g.vendor << ") — VRAM: " << format_mb(g.vram_total_mb)
                      << " total, " << format_mb(g.vram_free_mb) << " free\n";
        }
    }
    return 0;
}

int cmd_engines(const std::vector<std::string>& args) {
    if (!args.empty() && args[0] == "install") {
        const std::string backend = (args.size() >= 2) ? args[1] : "auto";
        std::cout << "Installing llama.cpp engine (backend=" << backend << ")...\n";
        std::string err;
        if (!engines::install_llama_cpp(backend, &err)) {
            std::cerr << "Install failed: " << (err.empty() ? "unknown error" : err) << "\n";
            return 1;
        }
        std::cout << "Engine installed successfully.\n";
    }

    const auto list = engines::list_engines();
    std::cout << "=== Inference Engines ===\n";
    std::cout << std::left
              << std::setw(14) << "ID"
              << std::setw(16) << "NAME"
              << std::setw(11) << "INSTALLED"
              << std::setw(10) << "BACKEND"
              << std::setw(12) << "VERSION"
              << "BINARY\n";
    std::cout << std::string(88, '-') << "\n";
    for (const auto& e : list) {
        std::cout << std::left
                  << std::setw(14) << e.id
                  << std::setw(16) << e.name
                  << std::setw(11) << (e.installed ? "yes" : "no")
                  << std::setw(10) << (e.backend.empty() ? "-" : e.backend)
                  << std::setw(12) << (e.version.empty() ? "-" : e.version)
                  << (e.binary_path.empty() ? "-" : e.binary_path.string()) << "\n";
    }
    return 0;
}

int cmd_pull(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "Usage: minillama pull <hf_repo[:quant]|url> [--token <hf_token>]\n";
        return 1;
    }

    std::string spec = args[0];
    std::string token;
    for (size_t i = 1; i < args.size(); ++i) {
        if ((args[i] == "--token" || args[i] == "--hf-token") && i + 1 < args.size()) {
            token = args[++i];
        }
    }
    if (token.empty()) {
        if (const char* env_tok = std::getenv("HF_TOKEN"); env_tok && *env_tok) {
            token = env_tok;
        } else {
            const json cfg = config::load_config();
            token = config::get_string(cfg, "hf_token", "");
        }
    }

    std::string err;
    if (!models::start_pull(spec, token, &err)) {
        std::cerr << "Failed to start pull: " << (err.empty() ? "unknown error" : err) << "\n";
        return 1;
    }

    std::cout << "Pulling " << spec << "...\n";
    for (;;) {
        const auto st = models::get_pull_state();
        std::ostringstream line;
        line << "\r" << progress_bar(st.progress) << " " << std::setw(3) << st.progress << "% ";
        if (st.total > 0) {
            line << format_bytes(st.downloaded) << " / " << format_bytes(st.total) << " ";
        } else if (st.downloaded > 0) {
            line << format_bytes(st.downloaded) << " ";
        }
        if (!st.message.empty()) {
            line << st.message;
        }
        std::string out = line.str();
        if (out.size() < 96) {
            out.append(96 - out.size(), ' ');
        }
        std::cout << out << std::flush;

        if (st.state == "done") {
            std::cout << "\nDone! Saved: " << st.filename << "\n";
            return 0;
        }
        if (st.state == "error") {
            std::cout << "\nPull failed: " << (st.error.empty() ? st.message : st.error) << "\n";
            return 1;
        }
        if (st.state == "idle") {
            std::cout << "\nPull finished.\n";
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

int cmd_rm(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "Usage: minillama rm <model_name>\n";
        return 1;
    }
    std::string err;
    if (!models::delete_model(args[0], &err)) {
        std::cerr << "Failed to delete '" << args[0] << "': "
                  << (err.empty() ? "not found" : err) << "\n";
        return 1;
    }
    std::cout << "Deleted model: " << args[0] << "\n";
    return 0;
}

int cmd_load(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "Usage: minillama load <model> [--port 11434] [--ctx N] [--gpu-layers N] [--extra \"...\"]\n";
        return 1;
    }

    const std::string model_name = args[0];
    int port = default_port_from_config();
    int ctx_size = 0;
    int gpu_layers = 99;
    std::string extra_args;

    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--port" && i + 1 < args.size()) {
            port = std::stoi(args[++i]);
        } else if (args[i] == "--ctx" && i + 1 < args.size()) {
            ctx_size = std::stoi(args[++i]);
        } else if ((args[i] == "--gpu-layers" || args[i] == "-ngl") && i + 1 < args.size()) {
            gpu_layers = std::stoi(args[++i]);
        } else if (args[i] == "--extra" && i + 1 < args.size()) {
            extra_args = args[++i];
        }
    }

    // Try running daemon first via HTTP API
    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/api/load";
    json payload = {
        {"model", model_name},
        {"ctx_size", ctx_size},
        {"n_gpu_layers", gpu_layers},
        {"extra_args", extra_args}
    };
    const auto resp = net::http_post_json(url, payload, {}, 120000);
    if (resp.status != 0) {
        if (resp.ok()) {
            std::cout << "Loaded model '" << model_name << "' on daemon (port " << port << ").\n";
            try {
                const auto j = json::parse(resp.body);
                if (j.contains("engine")) {
                    std::cout << j["engine"].dump(2) << "\n";
                }
            } catch (...) {}
            return 0;
        }
        std::cerr << "Daemon returned HTTP " << resp.status << ": " << resp.body << "\n";
        return 1;
    }

    // Fallback: direct load in foreground
    std::cout << "No daemon detected on port " << port << "; loading '" << model_name << "' directly...\n";
    engines::EngineManager mgr;
    install_shutdown_handlers(nullptr, &mgr);
    std::string err;
    if (!mgr.load_model(model_name, ctx_size, gpu_layers, extra_args, &err)) {
        std::cerr << "Direct load failed: " << (err.empty() ? "unknown error" : err) << "\n";
        clear_shutdown_handlers();
        return 1;
    }

    std::cout << "Model '" << mgr.active_model() << "' ready on http://127.0.0.1:" << mgr.port()
              << " (backend=" << mgr.active_backend() << ")\n"
              << "Press Ctrl+C to unload and exit.\n";
    while (!g_stop_requested.load() && mgr.is_running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    mgr.stop();
    clear_shutdown_handlers();
    return 0;
}

int cmd_stop(const std::vector<std::string>& args) {
    int port = default_port_from_config();
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--port" && i + 1 < args.size()) {
            port = std::stoi(args[++i]);
        }
    }

    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/api/stop";
    const auto resp = net::http_post_json(url, json::object(), {}, 15000);
    if (resp.status == 0) {
        std::cerr << "No MiniLlama daemon reachable on http://127.0.0.1:" << port << "\n";
        return 1;
    }
    if (!resp.ok()) {
        std::cerr << "Failed to stop model (HTTP " << resp.status << "): " << resp.body << "\n";
        return 1;
    }
    std::cout << "Active model unloaded on daemon (port " << port << ").\n";
    return 0;
}

int cmd_ps(const std::vector<std::string>& args) {
    int port = default_port_from_config();
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--port" && i + 1 < args.size()) {
            port = std::stoi(args[++i]);
        }
    }

    const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/api/ps";
    const auto resp = net::http_get(url, {}, 5000);
    if (resp.status == 0) {
        std::cout << "MiniLlama daemon is not running on port " << port << ".\n";
        return 0;
    }
    if (!resp.ok()) {
        std::cerr << "HTTP " << resp.status << ": " << resp.body << "\n";
        return 1;
    }

    try {
        const auto j = json::parse(resp.body);
        std::cout << "=== MiniLlama Daemon Status ===\n";
        if (j.contains("daemon") && j["daemon"].is_object()) {
            const auto& d = j["daemon"];
            std::cout << "  Runtime: " << d.value("runtime", "cpp")
                      << "  Version: " << d.value("version", config::kVersion)
                      << "  Port: " << d.value("port", port) << "\n";
        }
        if (j.contains("engine") && j["engine"].is_object()) {
            const auto& e = j["engine"];
            const bool running = e.value("running", false);
            std::cout << "  Engine:  " << (running ? "RUNNING" : "IDLE")
                      << " (state=" << e.value("state", "idle") << ")\n";
            if (running) {
                std::cout << "  Model:   " << e.value("model", "")
                          << "  Backend: " << e.value("backend", "")
                          << "  Engine Port: " << e.value("port", 0) << "\n";
            }
        }
        if (j.contains("python") && j["python"].is_object()) {
            const auto& p = j["python"];
            std::cout << "  Python:  " << (p.value("installed", false) ? "installed" : "not installed")
                      << " (" << p.value("state", "not_installed") << ")\n";
        }
        if (j.contains("comfy") && j["comfy"].is_object()) {
            const auto& c = j["comfy"];
            std::cout << "  ComfyUI: " << (c.value("running", false) ? "running" : "stopped")
                      << " (installed=" << (c.value("installed", false) ? "yes" : "no") << ")\n";
        }
    } catch (...) {
        std::cout << resp.body << "\n";
    }
    return 0;
}

int cmd_convert(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cerr << "Usage: minillama convert <src.safetensors> [--format fp8|fp4|q8_0] [--out <dir>]\n";
        return 1;
    }

    fs::path src_path = fs::path(args[0]);
    std::string fmt = "fp8";
    fs::path out_dir;

    for (size_t i = 1; i < args.size(); ++i) {
        if ((args[i] == "--format" || args[i] == "-f") && i + 1 < args.size()) {
            fmt = args[++i];
        } else if ((args[i] == "--out" || args[i] == "-o") && i + 1 < args.size()) {
            out_dir = fs::path(args[++i]);
        }
    }

    std::error_code ec;
    if (!fs::is_regular_file(src_path, ec)) {
        std::cerr << "Source file not found: " << src_path.string() << "\n";
        return 1;
    }

    const std::string norm_fmt = sd_convert::normalize_format(fmt);
    std::cout << "Converting " << src_path.filename().string()
              << " -> format=" << norm_fmt << " (native C++20 multi-threaded)...\n";

    auto result = sd_convert::convert_sd_for_phone(
        src_path,
        norm_fmt,
        out_dir,
        [](int pct, const std::string& msg) {
            std::ostringstream line;
            line << "\r" << progress_bar(pct) << " " << std::setw(3) << pct << "% " << msg;
            std::string s = line.str();
            if (s.size() < 96) s.append(96 - s.size(), ' ');
            std::cout << s << std::flush;
        });

    std::cout << "\n";
    if (!result.ok) {
        std::cerr << "Conversion failed: " << (result.error.empty() ? "unknown error" : result.error) << "\n";
        return 1;
    }

    const double ratio = (result.input_bytes > 0)
                             ? (100.0 * static_cast<double>(result.output_bytes) /
                                static_cast<double>(result.input_bytes))
                             : 100.0;
    std::cout << "Conversion complete" << (result.cache_hit ? " (cache hit)" : "") << "!\n"
              << "  Output:  " << result.output_path.string() << "\n"
              << "  Input:   " << format_bytes(result.input_bytes) << "\n"
              << "  Output:  " << format_bytes(result.output_bytes)
              << " (" << std::fixed << std::setprecision(1) << ratio << "% of original)\n"
              << "  Elapsed: " << std::fixed << std::setprecision(2) << result.elapsed_sec << " s\n";
    return 0;
}

int cmd_python(const std::vector<std::string>& args) {
    const std::string sub = args.empty() ? "status" : args[0];
    if (sub == "status") {
        const auto st = embedded_python::status();
        std::cout << "=== Optional Embedded Python Runtime ===\n"
                  << "  Installed:  " << (st.installed ? "yes" : "no") << "\n"
                  << "  Pip Ready:  " << (st.pip_ready ? "yes" : "no") << "\n"
                  << "  State:      " << st.state << "\n"
                  << "  Version:    " << (st.version.empty() ? "-" : st.version) << "\n"
                  << "  Root Dir:   " << st.root_dir.string() << "\n"
                  << "  Python Exe: " << (st.python_exe.empty() ? "-" : st.python_exe.string()) << "\n";
        if (!st.message.empty()) {
            std::cout << "  Message:    " << st.message << "\n";
        }
        if (!st.error.empty()) {
            std::cout << "  Error:      " << st.error << "\n";
        }
        return 0;
    }
    if (sub == "install") {
        std::cout << "Installing optional Embedded Python runtime...\n";
        std::string err;
        if (!embedded_python::start_install(false, &err)) {
            std::cerr << "Failed to start Embedded Python install: "
                      << (err.empty() ? "unknown error" : err) << "\n";
            return 1;
        }
        for (;;) {
            const auto st = embedded_python::status();
            std::ostringstream line;
            line << "\r" << progress_bar(st.progress) << " " << std::setw(3) << st.progress << "% "
                 << st.state << (st.message.empty() ? "" : (" - " + st.message));
            std::string s = line.str();
            if (s.size() < 96) s.append(96 - s.size(), ' ');
            std::cout << s << std::flush;

            if (st.state == "ready" || (st.installed && st.state != "installing")) {
                std::cout << "\nEmbedded Python ready: " << st.python_exe.string() << "\n";
                return 0;
            }
            if (st.state == "error") {
                std::cout << "\nInstall failed: " << (st.error.empty() ? st.message : st.error) << "\n";
                return 1;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
    }

    std::cerr << "Usage: minillama python status|install\n";
    return 1;
}

int cmd_comfy(const std::vector<std::string>& args) {
    const std::string sub = args.empty() ? "status" : args[0];
    if (sub == "status") {
        std::cout << comfy::comfy_status_json().dump(2) << "\n";
        return 0;
    }
    if (sub == "install") {
        std::cout << "Starting ComfyUI installation...\n";
        std::string err;
        if (!comfy::start_comfy_install(&err)) {
            std::cerr << "ComfyUI install failed: " << (err.empty() ? "unknown error" : err) << "\n";
            return 1;
        }
        for (;;) {
            const auto j = comfy::comfy_status_json();
            const std::string state = j.value("install_state", j.value("state", ""));
            const int pct = j.value("install_progress", j.value("progress", 0));
            const std::string msg = j.value("install_message", j.value("message", ""));
            if (state == "installing" || state == "running") {
                std::ostringstream line;
                line << "\r" << progress_bar(pct) << " " << std::setw(3) << pct << "% " << msg;
                std::string s = line.str();
                if (s.size() < 96) s.append(96 - s.size(), ' ');
                std::cout << s << std::flush;
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                continue;
            }
            std::cout << "\n" << j.dump(2) << "\n";
            return (state == "error") ? 1 : 0;
        }
    }
    if (sub == "start") {
        std::string err;
        if (!comfy::start_comfy_server(&err)) {
            std::cerr << "Failed to start ComfyUI: " << (err.empty() ? "unknown error" : err) << "\n";
            return 1;
        }
        std::cout << "ComfyUI server started.\n" << comfy::comfy_status_json().dump(2) << "\n";
        return 0;
    }
    if (sub == "stop") {
        comfy::stop_comfy_server();
        std::cout << "ComfyUI server stopped.\n";
        return 0;
    }

    std::cerr << "Usage: minillama comfy status|install|start|stop\n";
    return 1;
}

} // namespace

int run_cli(int argc, char** argv) {
    if (argc < 2) {
        return cmd_app({});
    }

    const std::string cmd = argv[1];
    std::vector<std::string> rest;
    for (int i = 2; i < argc; ++i) {
        rest.emplace_back(argv[i]);
    }

    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        print_help();
        return 0;
    }
    if (cmd == "version" || cmd == "--version" || cmd == "-v") {
        std::cout << "MiniLlama C++ " << config::kVersion << "\n";
        return 0;
    }
    if (cmd == "daemon") {
        return cmd_daemon(rest);
    }
    if (cmd == "app") {
        return cmd_app(rest);
    }
    if (cmd == "autostart") {
        return cmd_autostart(rest);
    }
    if (cmd == "kill") {
        return cmd_kill(rest);
    }
    if (cmd == "list" || cmd == "ls") {
        return cmd_list();
    }
    if (cmd == "hw") {
        return cmd_hw();
    }
    if (cmd == "engines") {
        return cmd_engines(rest);
    }
    if (cmd == "pull") {
        return cmd_pull(rest);
    }
    if (cmd == "rm" || cmd == "remove") {
        return cmd_rm(rest);
    }
    if (cmd == "load") {
        return cmd_load(rest);
    }
    if (cmd == "stop" || cmd == "unload") {
        return cmd_stop(rest);
    }
    if (cmd == "ps" || cmd == "status") {
        return cmd_ps(rest);
    }
    if (cmd == "convert") {
        return cmd_convert(rest);
    }
    if (cmd == "python") {
        return cmd_python(rest);
    }
    if (cmd == "comfy") {
        return cmd_comfy(rest);
    }

    std::cerr << "Unknown command: '" << cmd << "'\n\n";
    print_help();
    return 1;
}

} // namespace minillama::cli
