#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include "json.hpp"

namespace minillama::comfy {

namespace fs = std::filesystem;
using json = nlohmann::json;

struct SdCheckpointInfo {
    std::string name;
    std::string file;
    fs::path path;
    std::string kind = "image";
    std::string family = "sdxl"; // sd10 | sd15 | illustrious | sdxl | flux | sd3
    uint64_t size_bytes = 0;
};

// Scans ComfyUI / MiniLlama checkpoint directories (pure C++, zero Python required)
std::vector<SdCheckpointInfo> list_sd_checkpoints();
json list_sd_checkpoints_json();

// ComfyUI server management (automatically uses embedded Python when installed)
json comfy_status_json();
bool start_comfy_install(std::string* error_out = nullptr);
bool start_comfy_server(std::string* error_out = nullptr);
void stop_comfy_server();

// Media checkpoint downloader (Civitai / HF / direct URL -> checkpoints/)
bool start_media_pull(const std::string& source,
                      const std::string& target_type = "checkpoints",
                      const std::string& api_key = "",
                      std::string* error_out = nullptr);
json media_pull_status_json();

} // namespace minillama::comfy
