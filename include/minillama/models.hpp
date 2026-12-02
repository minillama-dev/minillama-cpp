#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include "json.hpp"

namespace minillama::models {

namespace fs = std::filesystem;
using json = nlohmann::json;

struct ModelInfo {
    std::string name;
    fs::path path;
    fs::path mmproj;
    uint64_t size_bytes = 0;
    uint64_t mmproj_size_bytes = 0;
    std::string arch;
    std::string quant;
    int context_length = 0;
    int layer_count = 0;
    bool is_split = false;
    bool vision = false;
};

struct PullState {
    std::string state = "idle"; // idle | running | done | error
    std::string spec;
    std::string filename;
    int progress = 0;
    uint64_t downloaded = 0;
    uint64_t total = 0;
    std::string message;
    std::string error;
};

// Parse GGUF v2/v3 header metadata in O(header) without reading model weights
bool parse_gguf_metadata(const fs::path& path, ModelInfo& out);

std::vector<ModelInfo> list_models();
std::optional<ModelInfo> find_model(const std::string& name_or_path);
bool delete_model(const std::string& name, std::string* error_out = nullptr);
json model_to_json(const ModelInfo& m);
json list_models_json();

// Background HuggingFace / URL GGUF puller
bool start_pull(const std::string& spec, const std::string& hf_token = "", std::string* error_out = nullptr);
PullState get_pull_state();
json get_pull_state_json();

} // namespace minillama::models
