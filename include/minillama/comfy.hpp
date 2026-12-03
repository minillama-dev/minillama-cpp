#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#include "json.hpp"

namespace minillama::comfy {

namespace fs = std::filesystem;
using json = nlohmann::json;

struct SdCheckpointInfo {
    std::string name;
    std::string file;
    std::string dir = "checkpoints";
    fs::path path;
    std::string kind = "image";   // image | video | music
    std::string family = "sdxl";  // sd10 | sd15 | illustrious | sdxl | flux | sd3 | wan5b | wan14b | ltxv | yue2 | acestep
    uint64_t size_bytes = 0;
};

// Scans ComfyUI / MiniLlama checkpoint & diffusion_models directories (pure C++, zero Python required)
std::vector<SdCheckpointInfo> list_sd_checkpoints();
std::vector<SdCheckpointInfo> list_all_media_models();
json list_sd_checkpoints_json();
json media_models_payload_json();

// ComfyUI server management (automatically uses portable python_embeded or embedded Python)
json comfy_status_json();
bool start_comfy_install(std::string* error_out = nullptr);
bool start_comfy_server(std::string* error_out = nullptr);
bool ensure_comfy_ready(int timeout_sec = 180, std::string* error_out = nullptr);
void free_comfy_memory();
void stop_comfy_server();

// Media checkpoint downloader (Civitai / HF / direct URL -> checkpoints/loras/diffusion_models)
bool start_media_pull(const std::string& source,
                      const std::string& target_type = "checkpoints",
                      const std::string& api_key = "",
                      std::string* error_out = nullptr);
json media_pull_status_json();

// Presets, HF & Civitai search
json media_presets_json(const std::string& category = "");
json search_hf_media_json(const std::string& query, const std::string& category = "", const std::string& model_type = "");
json list_hf_repo_files_json(const std::string& repo_id, const std::string& category = "", const std::string& model_type = "");
json search_civitai_media_json(const std::string& query, const std::string& category = "", const std::string& model_type = "");

// Saved prompts, Gallery, Uploads & ComfyUI Job Execution
json list_prompts_json(const std::string& kind = "");
json save_prompt_json(const json& payload, std::string* error_out = nullptr);
bool delete_prompt(const std::string& id);

json list_gallery_json(const std::string& kind = "");
bool resolve_gallery_file(const std::string& id, fs::path& out_path, std::string& out_mime);
bool delete_gallery_file(const std::string& id);

json save_media_upload(const std::string& bytes,
                       const std::string& filename,
                       bool is_audio,
                       int* http_status_out = nullptr,
                       std::string* error_out = nullptr);
bool resolve_upload_file(const std::string& uid, fs::path& out_path, std::string& out_mime);

json start_media_job(const json& body,
                     std::function<void()> before_start_unload_llm = nullptr,
                     std::string* error_out = nullptr);
json list_media_jobs_json();
json get_media_job_json(const std::string& job_id);
bool resolve_media_job_file(const std::string& job_id, int index, fs::path& out_path, std::string& out_mime);

} // namespace minillama::comfy
