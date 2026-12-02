#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "json.hpp"

namespace minillama::hw {

using json = nlohmann::json;

struct GpuInfo {
    std::string name;
    std::string vendor; // "nvidia" | "amd" | "intel" | "qualcomm" | "unknown"
    uint64_t vram_total_mb = 0;
    uint64_t vram_free_mb = 0;
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
};

struct SystemInfo {
    std::string os_name;
    std::string cpu_name;
    int cpu_cores_logical = 1;
    int cpu_cores_physical = 1;
    uint64_t ram_total_mb = 0;
    uint64_t ram_avail_mb = 0;
    std::vector<GpuInfo> gpus;
    std::string recommended_backend; // "cuda" | "vulkan" | "cpu"
};

SystemInfo detect_system(bool force_refresh = false);
json system_info_to_json(const SystemInfo& info);
json live_performance_snapshot();

} // namespace minillama::hw
