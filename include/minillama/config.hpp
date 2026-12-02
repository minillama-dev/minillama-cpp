#pragma once

#include <filesystem>
#include <string>
#include <vector>
#include "json.hpp"

namespace minillama::config {

namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr const char* kVersion = "1.2.0-cpp";

fs::path config_dir();
fs::path data_dir();
fs::path models_dir();
fs::path engines_dir();
fs::path logs_dir();
fs::path converted_sd_dir();
fs::path embedded_python_dir();
fs::path comfy_dir();
fs::path assets_dir();
fs::path repo_root_dir();

fs::path config_file();
json load_config();
void save_config(const json& cfg);

std::string get_string(const json& cfg, const std::string& key, const std::string& fallback = "");
int get_int(const json& cfg, const std::string& key, int fallback = 0);
bool get_bool(const json& cfg, const std::string& key, bool fallback = false);

void ensure_directories();

// Logging helper (writes to logs_dir()/minillama-cpp.log and optional stderr)
void log_info(const std::string& tag, const std::string& msg);
void log_warn(const std::string& tag, const std::string& msg);
void log_error(const std::string& tag, const std::string& msg);

} // namespace minillama::config
