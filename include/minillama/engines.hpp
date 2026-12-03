#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "json.hpp"
#include "models.hpp"

namespace minillama::engines {

namespace fs = std::filesystem;
using json = nlohmann::json;

struct EngineBinary {
    std::string id;       // "llama.cpp" | "strata" | "koboldcpp" | "ik_llama"
    std::string name;
    bool installed = false;
    fs::path binary_path;
    std::string version;
    std::string backend;
};

std::vector<EngineBinary> list_engines();
json list_engines_json();
std::optional<fs::path> find_llama_server_binary();
std::vector<std::string> installed_llama_versions();
json llama_engines_status_json();
std::optional<fs::path> find_strata_binary();
std::string strata_version();
bool install_llama_cpp(const std::string& backend_pref = "auto", std::string* error_out = nullptr);

json all_engines_status_json(bool online = false);
json start_engine_update(const std::string& engine_id = "all");
json engine_update_state_json();
std::string auto_update_mode();
std::string set_auto_update_mode(const std::string& mode);

int pick_free_port();

class EngineManager {
public:
    EngineManager();
    ~EngineManager();

    bool load_model(const std::string& model_name,
                    int ctx_size = 0,
                    int n_gpu_layers = 99,
                    const std::string& extra_args = "",
                    std::string* error_out = nullptr);
    void stop();
    bool is_running() const;
    int port() const;
    std::string active_model() const;
    std::string active_backend() const;
    std::string active_engine_id() const;
    json status_json() const;

private:
    mutable std::mutex mu_;
    void* process_handle_ = nullptr;
    uint32_t process_pid_ = 0;
    int port_ = 0;
    bool strata_detached_ = false;
    std::string active_engine_id_ = "llamacpp";
    std::string active_engine_name_ = "llama.cpp";
    std::string active_model_;
    std::string active_model_path_;
    std::string active_mmproj_path_;
    std::string active_backend_;
    std::string active_arch_;
    uint64_t active_size_bytes_ = 0;
    int active_ctx_ = 0;
    int active_max_ctx_ = 0;
    bool active_is_moe_ = false;
    bool active_vision_ = false;
    std::string active_profile_ = "turbo";
    std::string state_ = "idle"; // idle | loading | ready | error
    std::string last_error_;
};

} // namespace minillama::engines
