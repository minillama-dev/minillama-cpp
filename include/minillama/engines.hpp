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
bool install_llama_cpp(const std::string& backend_pref = "auto", std::string* error_out = nullptr);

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
    json status_json() const;

private:
    mutable std::mutex mu_;
    void* process_handle_ = nullptr;
    uint32_t process_pid_ = 0;
    int port_ = 0;
    std::string active_model_;
    std::string active_model_path_;
    std::string active_mmproj_path_;
    std::string active_backend_;
    int active_ctx_ = 0;
    std::string state_ = "idle"; // idle | loading | ready | error
    std::string last_error_;
};

} // namespace minillama::engines
