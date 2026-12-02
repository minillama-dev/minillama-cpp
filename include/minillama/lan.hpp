#pragma once

#include <filesystem>
#include <string>
#include <utility>
#include <vector>
#include "json.hpp"

namespace minillama::lan {

namespace fs = std::filesystem;
using json = nlohmann::json;

std::vector<std::string> detect_lan_ips();
std::string get_or_create_pair_token();
json lan_info_json(int http_port);

// Android APK metadata & crash reports
fs::path find_android_apk();
json apk_version_info_json();
bool save_android_crash_report(const json& report, std::string* saved_path_out = nullptr);
json list_android_crash_reports_json(int limit = 15);

// PC <-> Phone LAN transfer catalog & file resolver (with on-the-fly FP8/FP4/Q8_0 SD conversion)
json pc_transfer_catalog_json();
bool resolve_pc_transfer_file(const std::string& kind,
                              const std::string& name_or_file,
                              const std::string& format,
                              fs::path& path_out,
                              std::string& filename_out,
                              std::string* error_out = nullptr);

} // namespace minillama::lan
