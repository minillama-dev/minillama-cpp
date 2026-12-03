#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif

#include <winsock2.h>
#include <windows.h>
#include <dxgi.h>
#include <dxgi1_4.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <mach/processor_info.h>
#include <mach/vm_statistics.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <unistd.h>
#else
#include <sys/utsname.h>
#include <unistd.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#endif

#include "minillama/hw.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace minillama::hw {

namespace {

std::mutex g_hw_mutex;
std::optional<SystemInfo> g_cached_sys;

std::mutex g_cpu_times_mutex;
bool g_has_prev_cpu_times = false;
#ifdef _WIN32
uint64_t g_prev_idle = 0;
uint64_t g_prev_kernel = 0;
uint64_t g_prev_user = 0;

std::string wide_to_utf8(const wchar_t* wstr) {
    if (!wstr || wstr[0] == L'\0') {
        return {};
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    return out;
}
#elif defined(__APPLE__)
uint64_t g_prev_cpu_active = 0;
uint64_t g_prev_cpu_total = 0;
#else
uint64_t g_prev_cpu_idle = 0;
uint64_t g_prev_cpu_total = 0;
#endif

std::string trim_and_collapse_spaces(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    bool in_space = true;
    for (unsigned char c : input) {
        if (std::isspace(c)) {
            if (!in_space) {
                out.push_back(' ');
                in_space = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            in_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

std::string to_lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string map_vendor_id(uint32_t vendor_id, const std::string& name) {
    switch (vendor_id) {
        case 0x10DE:
            return "nvidia";
        case 0x1002:
            return "amd";
        case 0x8086:
            return "intel";
        case 0x5143:
        case 0x4D4F4351:
            return "qualcomm";
        case 0x106B:
            return "apple";
        default:
            break;
    }
    const std::string low = to_lower_ascii(name);
    if (low.find("nvidia") != std::string::npos) {
        return "nvidia";
    }
    if (low.find("amd") != std::string::npos || low.find("radeon") != std::string::npos) {
        return "amd";
    }
    if (low.find("intel") != std::string::npos) {
        return "intel";
    }
    if (low.find("qualcomm") != std::string::npos || low.find("adreno") != std::string::npos) {
        return "qualcomm";
    }
    if (low.find("apple") != std::string::npos) {
        return "apple";
    }
    return "unknown";
}

#ifdef _WIN32
std::string read_reg_string(HKEY root, const wchar_t* subkey, const wchar_t* value_name) {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return {};
    }
    DWORD type = 0;
    DWORD cb = 0;
    LONG rc = RegQueryValueExW(hkey, value_name, nullptr, &type, nullptr, &cb);
    std::string result;
    if (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && cb > 0) {
        std::wstring buf((cb / sizeof(wchar_t)) + 1, L'\0');
        rc = RegQueryValueExW(hkey, value_name, nullptr, &type,
                              reinterpret_cast<LPBYTE>(buf.data()), &cb);
        if (rc == ERROR_SUCCESS) {
            result = wide_to_utf8(buf.c_str());
        }
    }
    RegCloseKey(hkey);
    return result;
}

std::string detect_os_name() {
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    std::string arch = "x64";
    if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64) {
        arch = "ARM64";
    } else if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL) {
        arch = "x86";
    }

    std::string build_str = read_reg_string(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
        L"CurrentBuildNumber");
    int build_num = 0;
    if (!build_str.empty()) {
        try {
            build_num = std::stoi(build_str);
        } catch (...) {
            build_num = 0;
        }
    }

    if (build_num >= 22000) {
        return "Windows 11 " + arch;
    }
    if (build_num > 0) {
        return "Windows 10 " + arch;
    }
    return "Windows 10/11 " + arch;
}

std::string detect_cpu_name() {
    std::string raw = read_reg_string(
        HKEY_LOCAL_MACHINE,
        L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
        L"ProcessorNameString");
    std::string cleaned = trim_and_collapse_spaces(raw);
    return cleaned.empty() ? "Unknown CPU" : cleaned;
}

int detect_logical_cores() {
    DWORD active = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (active > 0) {
        return static_cast<int>(active);
    }
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    if (si.dwNumberOfProcessors > 0) {
        return static_cast<int>(si.dwNumberOfProcessors);
    }
    unsigned int hc = std::thread::hardware_concurrency();
    return hc > 0 ? static_cast<int>(hc) : 1;
}

int detect_physical_cores(int fallback_logical) {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) {
        return fallback_logical;
    }
    std::vector<uint8_t> buf(len);
    if (!GetLogicalProcessorInformationEx(
            RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()),
            &len)) {
        return fallback_logical;
    }

    int count = 0;
    DWORD offset = 0;
    while (offset < len) {
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + offset);
        if (info->Size == 0) {
            break;
        }
        if (info->Relationship == RelationProcessorCore) {
            ++count;
        }
        offset += info->Size;
    }
    return count > 0 ? count : fallback_logical;
}

// Standard COM IIDs defined locally so linking does not require -luuid.
constexpr GUID kIidIDXGIFactory1 = {
    0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}
};
constexpr GUID kIidIDXGIAdapter3 = {
    0x645967a4, 0x1392, 0x4310, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}
};

std::vector<GpuInfo> detect_gpus_dxgi() {
    std::vector<GpuInfo> gpus;

    IDXGIFactory1* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(kIidIDXGIFactory1, reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) {
        return gpus;
    }

    std::set<std::pair<LONG, DWORD>> seen_luids;

    for (UINT idx = 0;; ++idx) {
        IDXGIAdapter1* adapter = nullptr;
        hr = factory->EnumAdapters1(idx, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || !adapter) {
            break;
        }

        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc))) {
            const bool is_software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            const std::string name = trim_and_collapse_spaces(wide_to_utf8(desc.Description));
            const std::string low_name = to_lower_ascii(name);
            const bool is_basic_render =
                (desc.VendorId == 0x1414 && desc.DeviceId == 0x008C) ||
                low_name.find("microsoft basic render") != std::string::npos;

            const auto luid_key = std::make_pair(desc.AdapterLuid.HighPart, desc.AdapterLuid.LowPart);
            const bool duplicate = seen_luids.find(luid_key) != seen_luids.end();

            if (!is_software && !is_basic_render && !duplicate) {
                seen_luids.insert(luid_key);

                GpuInfo gpu{};
                gpu.name = name.empty() ? "Unknown GPU" : name;
                gpu.vendor_id = static_cast<uint32_t>(desc.VendorId);
                gpu.device_id = static_cast<uint32_t>(desc.DeviceId);
                gpu.vendor = map_vendor_id(gpu.vendor_id, gpu.name);
                gpu.vram_total_mb = static_cast<uint64_t>(desc.DedicatedVideoMemory) / (1024ULL * 1024ULL);
                gpu.vram_free_mb = gpu.vram_total_mb;

                IDXGIAdapter3* adapter3 = nullptr;
                if (SUCCEEDED(adapter->QueryInterface(kIidIDXGIAdapter3, reinterpret_cast<void**>(&adapter3))) &&
                    adapter3 != nullptr) {
                    DXGI_QUERY_VIDEO_MEMORY_INFO mem_info{};
                    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mem_info))) {
                        if (mem_info.Budget > 0) {
                            uint64_t avail_bytes = (mem_info.Budget > mem_info.CurrentUsage)
                                                       ? (mem_info.Budget - mem_info.CurrentUsage)
                                                       : 0;
                            gpu.vram_free_mb = avail_bytes / (1024ULL * 1024ULL);
                        }
                    }
                    adapter3->Release();
                }

                gpus.push_back(std::move(gpu));
            }
        }

        adapter->Release();
    }

    factory->Release();

    // Sort NVIDIA GPUs first, then by dedicated VRAM descending.
    std::stable_sort(gpus.begin(), gpus.end(), [](const GpuInfo& a, const GpuInfo& b) {
        const bool a_nv = (a.vendor == "nvidia");
        const bool b_nv = (b.vendor == "nvidia");
        if (a_nv != b_nv) {
            return a_nv;
        }
        return a.vram_total_mb > b.vram_total_mb;
    });

    return gpus;
}

uint64_t filetime_to_u64(const FILETIME& ft) {
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return uli.QuadPart;
}

double sample_cpu_percent() {
    FILETIME idle_ft{}, kernel_ft{}, user_ft{};
    if (!GetSystemTimes(&idle_ft, &kernel_ft, &user_ft)) {
        return 0.0;
    }
    const uint64_t idle = filetime_to_u64(idle_ft);
    const uint64_t kernel = filetime_to_u64(kernel_ft);
    const uint64_t user = filetime_to_u64(user_ft);

    std::lock_guard<std::mutex> lock(g_cpu_times_mutex);
    if (!g_has_prev_cpu_times) {
        g_has_prev_cpu_times = true;
        g_prev_idle = idle;
        g_prev_kernel = kernel;
        g_prev_user = user;
        return 0.0;
    }

    const uint64_t d_idle = idle - g_prev_idle;
    const uint64_t d_kernel = kernel - g_prev_kernel;
    const uint64_t d_user = user - g_prev_user;

    g_prev_idle = idle;
    g_prev_kernel = kernel;
    g_prev_user = user;

    const uint64_t total = d_kernel + d_user;
    if (total == 0 || d_idle >= total) {
        return 0.0;
    }
    double pct = (static_cast<double>(total - d_idle) * 100.0) / static_cast<double>(total);
    return std::round(pct * 10.0) / 10.0;
}

double query_process_rss_mb() {
    PROCESS_MEMORY_COUNTERS pmc{};
    pmc.cb = sizeof(pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        double mb = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
        return std::round(mb * 10.0) / 10.0;
    }
    return 0.0;
}
#elif defined(__APPLE__)
std::string sysctl_string(const char* name) {
    size_t len = 0;
    if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0 || len == 0) {
        return {};
    }
    std::string buf(len, '\0');
    if (sysctlbyname(name, buf.data(), &len, nullptr, 0) != 0) {
        return {};
    }
    while (!buf.empty() && buf.back() == '\0') {
        buf.pop_back();
    }
    return trim_and_collapse_spaces(buf);
}

uint64_t sysctl_u64(const char* name, uint64_t fallback = 0) {
    uint64_t val = 0;
    size_t len = sizeof(val);
    if (sysctlbyname(name, &val, &len, nullptr, 0) == 0) {
        return val;
    }
    int32_t val32 = 0;
    len = sizeof(val32);
    if (sysctlbyname(name, &val32, &len, nullptr, 0) == 0 && val32 >= 0) {
        return static_cast<uint64_t>(val32);
    }
    return fallback;
}

int sysctl_i32(const char* name, int fallback = 0) {
    int32_t val = 0;
    size_t len = sizeof(val);
    if (sysctlbyname(name, &val, &len, nullptr, 0) == 0 && val > 0) {
        return static_cast<int>(val);
    }
    return fallback;
}

std::string detect_os_name() {
    std::string ver = sysctl_string("kern.osproductversion");
    struct utsname u{};
    std::string arch;
    if (uname(&u) == 0 && u.machine[0] != '\0') {
        arch = u.machine;
    }
    std::string out = "macOS";
    if (!ver.empty()) {
        out += " " + ver;
    }
    if (!arch.empty()) {
        out += " " + arch;
    }
    return out;
}

std::string detect_cpu_name() {
    std::string brand = sysctl_string("machdep.cpu.brand_string");
    if (!brand.empty()) {
        return brand;
    }
    std::string model = sysctl_string("hw.model");
    return model.empty() ? "Unknown CPU" : model;
}

int detect_logical_cores() {
    int n = sysctl_i32("hw.logicalcpu", 0);
    if (n > 0) {
        return n;
    }
    unsigned int hc = std::thread::hardware_concurrency();
    return hc > 0 ? static_cast<int>(hc) : 1;
}

int detect_physical_cores(int fallback_logical) {
    int n = sysctl_i32("hw.physicalcpu", 0);
    return n > 0 ? n : fallback_logical;
}

void query_ram_mb(uint64_t& total_mb, uint64_t& avail_mb) {
    const uint64_t total_bytes = sysctl_u64("hw.memsize", 0);
    total_mb = total_bytes / (1024ULL * 1024ULL);
    avail_mb = total_mb;

    vm_size_t page_size = 0;
    if (host_page_size(mach_host_self(), &page_size) != KERN_SUCCESS || page_size == 0) {
        page_size = 4096;
    }
    vm_statistics64_data_t vm_stat{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&vm_stat), &count) == KERN_SUCCESS) {
        uint64_t avail_pages = static_cast<uint64_t>(vm_stat.free_count) +
                               static_cast<uint64_t>(vm_stat.inactive_count) +
                               static_cast<uint64_t>(vm_stat.speculative_count);
        uint64_t avail_bytes = avail_pages * static_cast<uint64_t>(page_size);
        if (total_bytes > 0 && avail_bytes > total_bytes) {
            avail_bytes = total_bytes;
        }
        avail_mb = avail_bytes / (1024ULL * 1024ULL);
    }
}

std::vector<GpuInfo> detect_gpus_platform() {
    std::vector<GpuInfo> gpus;
    const std::string brand = sysctl_string("machdep.cpu.brand_string");
    const std::string low_brand = to_lower_ascii(brand);
    bool is_apple_silicon = false;
#if defined(__arm64__) || defined(__aarch64__)
    is_apple_silicon = true;
#else
    if (sysctl_i32("hw.optional.arm64", 0) == 1 || low_brand.find("apple") != std::string::npos) {
        is_apple_silicon = true;
    }
#endif

    if (is_apple_silicon) {
        uint64_t ram_total_mb = 0;
        uint64_t ram_avail_mb = 0;
        query_ram_mb(ram_total_mb, ram_avail_mb);

        GpuInfo gpu{};
        gpu.name = brand.empty() ? "Apple Silicon Unified GPU" : (brand + " Unified GPU");
        gpu.vendor_id = 0x106B;
        gpu.device_id = 0;
        gpu.vendor = map_vendor_id(gpu.vendor_id, gpu.name);
        gpu.vram_total_mb = (ram_total_mb * 3ULL) / 4ULL;
        gpu.vram_free_mb = std::min(gpu.vram_total_mb, ram_avail_mb);
        gpus.push_back(std::move(gpu));
    }
    return gpus;
}

double sample_cpu_percent() {
    host_cpu_load_info_data_t cpu_info{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO,
                        reinterpret_cast<host_info_t>(&cpu_info), &count) != KERN_SUCCESS) {
        return 0.0;
    }
    const uint64_t active = static_cast<uint64_t>(cpu_info.cpu_ticks[CPU_STATE_USER]) +
                            static_cast<uint64_t>(cpu_info.cpu_ticks[CPU_STATE_SYSTEM]) +
                            static_cast<uint64_t>(cpu_info.cpu_ticks[CPU_STATE_NICE]);
    const uint64_t total = active + static_cast<uint64_t>(cpu_info.cpu_ticks[CPU_STATE_IDLE]);

    std::lock_guard<std::mutex> lock(g_cpu_times_mutex);
    if (!g_has_prev_cpu_times) {
        g_has_prev_cpu_times = true;
        g_prev_cpu_active = active;
        g_prev_cpu_total = total;
        return 0.0;
    }

    const uint64_t d_active = active - g_prev_cpu_active;
    const uint64_t d_total = total - g_prev_cpu_total;
    g_prev_cpu_active = active;
    g_prev_cpu_total = total;

    if (d_total == 0) {
        return 0.0;
    }
    double pct = (static_cast<double>(d_active) * 100.0) / static_cast<double>(d_total);
    return std::round(pct * 10.0) / 10.0;
}

double query_process_rss_mb() {
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS) {
        double mb = static_cast<double>(info.resident_size) / (1024.0 * 1024.0);
        return std::round(mb * 10.0) / 10.0;
    }
    return 0.0;
}
#else
std::string read_small_file(const std::filesystem::path& p) {
    std::ifstream ifs(p);
    if (!ifs.is_open()) {
        return {};
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return trim_and_collapse_spaces(oss.str());
}

uint32_t parse_hex_u32(const std::string& s) {
    if (s.empty()) {
        return 0;
    }
    try {
        return static_cast<uint32_t>(std::stoul(s, nullptr, 16));
    } catch (...) {
        return 0;
    }
}

uint64_t parse_dec_u64(const std::string& s) {
    if (s.empty()) {
        return 0;
    }
    try {
        return std::stoull(s, nullptr, 10);
    } catch (...) {
        return 0;
    }
}

std::string detect_os_name() {
    std::string pretty;
    std::ifstream ifs("/etc/os-release");
    if (ifs.is_open()) {
        std::string line;
        while (std::getline(ifs, line)) {
            if (line.rfind("PRETTY_NAME=", 0) == 0) {
                pretty = line.substr(12);
                if (pretty.size() >= 2 && pretty.front() == '"' && pretty.back() == '"') {
                    pretty = pretty.substr(1, pretty.size() - 2);
                }
                pretty = trim_and_collapse_spaces(pretty);
                break;
            }
        }
    }
    struct utsname u{};
    std::string arch;
    if (uname(&u) == 0 && u.machine[0] != '\0') {
        arch = u.machine;
    }
    if (pretty.empty()) {
        pretty = "Linux";
    }
    if (!arch.empty()) {
        return pretty + " " + arch;
    }
    return pretty;
}

std::string detect_cpu_name() {
    std::ifstream ifs("/proc/cpuinfo");
    if (ifs.is_open()) {
        std::string line;
        std::string fallback_model;
        while (std::getline(ifs, line)) {
            auto colon = line.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            std::string key = to_lower_ascii(trim_and_collapse_spaces(line.substr(0, colon)));
            std::string val = trim_and_collapse_spaces(line.substr(colon + 1));
            if (key == "model name" && !val.empty()) {
                return val;
            }
            if ((key == "model" || key == "hardware") && fallback_model.empty() && !val.empty()) {
                fallback_model = val;
            }
        }
        if (!fallback_model.empty()) {
            return fallback_model;
        }
    }
    return "Unknown CPU";
}

int detect_logical_cores() {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0) {
        return static_cast<int>(n);
    }
    unsigned int hc = std::thread::hardware_concurrency();
    return hc > 0 ? static_cast<int>(hc) : 1;
}

int detect_physical_cores(int fallback_logical) {
    std::ifstream ifs("/proc/cpuinfo");
    if (!ifs.is_open()) {
        return fallback_logical;
    }
    std::set<std::pair<int, int>> core_pairs;
    int cur_phys = -1;
    int cur_core = -1;
    std::string line;
    auto flush_block = [&]() {
        if (cur_phys >= 0 && cur_core >= 0) {
            core_pairs.insert({cur_phys, cur_core});
        }
        cur_phys = -1;
        cur_core = -1;
    };
    while (std::getline(ifs, line)) {
        if (trim_and_collapse_spaces(line).empty()) {
            flush_block();
            continue;
        }
        auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        std::string key = to_lower_ascii(trim_and_collapse_spaces(line.substr(0, colon)));
        std::string val = trim_and_collapse_spaces(line.substr(colon + 1));
        if (key == "physical id") {
            try { cur_phys = std::stoi(val); } catch (...) {}
        } else if (key == "core id") {
            try { cur_core = std::stoi(val); } catch (...) {}
        }
    }
    flush_block();
    return !core_pairs.empty() ? static_cast<int>(core_pairs.size()) : fallback_logical;
}

void query_ram_mb(uint64_t& total_mb, uint64_t& avail_mb) {
    total_mb = 0;
    avail_mb = 0;
    std::ifstream ifs("/proc/meminfo");
    if (!ifs.is_open()) {
        return;
    }
    uint64_t mem_total_kb = 0;
    uint64_t mem_avail_kb = 0;
    uint64_t mem_free_kb = 0;
    uint64_t buffers_kb = 0;
    uint64_t cached_kb = 0;
    bool has_avail = false;

    std::string line;
    while (std::getline(ifs, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        std::string key = line.substr(0, colon);
        std::istringstream iss(line.substr(colon + 1));
        uint64_t kb = 0;
        if (!(iss >> kb)) {
            continue;
        }
        if (key == "MemTotal") {
            mem_total_kb = kb;
        } else if (key == "MemAvailable") {
            mem_avail_kb = kb;
            has_avail = true;
        } else if (key == "MemFree") {
            mem_free_kb = kb;
        } else if (key == "Buffers") {
            buffers_kb = kb;
        } else if (key == "Cached") {
            cached_kb = kb;
        }
    }
    total_mb = mem_total_kb / 1024ULL;
    if (has_avail) {
        avail_mb = mem_avail_kb / 1024ULL;
    } else {
        avail_mb = (mem_free_kb + buffers_kb + cached_kb) / 1024ULL;
    }
    if (avail_mb > total_mb) {
        avail_mb = total_mb;
    }
}

std::vector<GpuInfo> detect_gpus_platform() {
    std::vector<GpuInfo> gpus;
    bool has_nvidia_smi = false;

    // Try nvidia-smi first for accurate NVIDIA GPU names and VRAM stats.
    if (FILE* fp = popen("nvidia-smi --query-gpu=name,memory.total,memory.free --format=csv,noheader,nounits 2>/dev/null", "r")) {
        char line_buf[512];
        while (std::fgets(line_buf, sizeof(line_buf), fp) != nullptr) {
            std::string line = trim_and_collapse_spaces(line_buf);
            if (line.empty()) {
                continue;
            }
            size_t c1 = line.find(',');
            if (c1 == std::string::npos) {
                continue;
            }
            size_t c2 = line.find(',', c1 + 1);
            if (c2 == std::string::npos) {
                continue;
            }
            std::string name = trim_and_collapse_spaces(line.substr(0, c1));
            std::string total_s = trim_and_collapse_spaces(line.substr(c1 + 1, c2 - c1 - 1));
            std::string free_s = trim_and_collapse_spaces(line.substr(c2 + 1));

            GpuInfo gpu{};
            gpu.name = name.empty() ? "NVIDIA GPU" : name;
            gpu.vendor = "nvidia";
            gpu.vendor_id = 0x10DE;
            gpu.vram_total_mb = parse_dec_u64(total_s);
            gpu.vram_free_mb = parse_dec_u64(free_s);
            if (gpu.vram_free_mb > gpu.vram_total_mb && gpu.vram_total_mb > 0) {
                gpu.vram_free_mb = gpu.vram_total_mb;
            }
            gpus.push_back(std::move(gpu));
            has_nvidia_smi = true;
        }
        pclose(fp);
    }

    // Enumerate /sys/class/drm/card*/device/vendor for AMD, Intel, Qualcomm, and fallback NVIDIA.
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path drm_dir("/sys/class/drm");
    if (fs::is_directory(drm_dir, ec)) {
        std::set<std::string> seen_devices;
        for (const auto& entry : fs::directory_iterator(drm_dir, ec)) {
            if (ec) {
                break;
            }
            const std::string fname = entry.path().filename().string();
            if (fname.rfind("card", 0) != 0 || fname.size() <= 4) {
                continue;
            }
            bool all_digits = true;
            for (size_t i = 4; i < fname.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(fname[i]))) {
                    all_digits = false;
                    break;
                }
            }
            if (!all_digits) {
                continue;
            }

            const fs::path dev_dir = entry.path() / "device";
            const fs::path vendor_file = dev_dir / "vendor";
            std::error_code f_ec;
            if (!fs::is_regular_file(vendor_file, f_ec)) {
                continue;
            }

            fs::path canon_dev = fs::weakly_canonical(dev_dir, f_ec);
            std::string dev_key = (!f_ec && !canon_dev.empty()) ? canon_dev.string() : dev_dir.string();
            if (!seen_devices.insert(dev_key).second) {
                continue;
            }

            const uint32_t vendor_id = parse_hex_u32(read_small_file(vendor_file));
            const uint32_t device_id = parse_hex_u32(read_small_file(dev_dir / "device"));
            const std::string vendor = map_vendor_id(vendor_id, "");

            if (vendor == "nvidia" && has_nvidia_smi) {
                continue;
            }
            if (vendor == "unknown" && vendor_id == 0) {
                continue;
            }

            GpuInfo gpu{};
            gpu.vendor_id = vendor_id;
            gpu.device_id = device_id;
            gpu.vendor = vendor;

            std::string prod_name = read_small_file(dev_dir / "product_name");
            if (prod_name.empty()) {
                prod_name = read_small_file(dev_dir / "label");
            }
            if (!prod_name.empty()) {
                gpu.name = prod_name;
            } else {
                char hex_buf[32];
                std::snprintf(hex_buf, sizeof(hex_buf), "0x%04X", device_id);
                if (vendor == "nvidia") {
                    gpu.name = std::string("NVIDIA GPU (") + hex_buf + ")";
                } else if (vendor == "amd") {
                    gpu.name = std::string("AMD GPU (") + hex_buf + ")";
                } else if (vendor == "intel") {
                    gpu.name = std::string("Intel GPU (") + hex_buf + ")";
                } else if (vendor == "qualcomm") {
                    gpu.name = std::string("Qualcomm GPU (") + hex_buf + ")";
                } else {
                    gpu.name = std::string("GPU (") + hex_buf + ")";
                }
            }

            uint64_t vram_total_bytes = parse_dec_u64(read_small_file(dev_dir / "mem_info_vram_total"));
            uint64_t vram_used_bytes = parse_dec_u64(read_small_file(dev_dir / "mem_info_vram_used"));
            if (vram_total_bytes > 0) {
                gpu.vram_total_mb = vram_total_bytes / (1024ULL * 1024ULL);
                uint64_t free_bytes = (vram_total_bytes > vram_used_bytes) ? (vram_total_bytes - vram_used_bytes) : 0;
                gpu.vram_free_mb = free_bytes / (1024ULL * 1024ULL);
            }

            gpus.push_back(std::move(gpu));
        }
    }

    // Sort NVIDIA GPUs first, then by dedicated VRAM descending.
    std::stable_sort(gpus.begin(), gpus.end(), [](const GpuInfo& a, const GpuInfo& b) {
        const bool a_nv = (a.vendor == "nvidia");
        const bool b_nv = (b.vendor == "nvidia");
        if (a_nv != b_nv) {
            return a_nv;
        }
        return a.vram_total_mb > b.vram_total_mb;
    });

    return gpus;
}

double sample_cpu_percent() {
    std::ifstream ifs("/proc/stat");
    if (!ifs.is_open()) {
        return 0.0;
    }
    std::string line;
    if (!std::getline(ifs, line)) {
        return 0.0;
    }
    std::istringstream iss(line);
    std::string label;
    if (!(iss >> label) || label != "cpu") {
        return 0.0;
    }
    uint64_t user = 0, nice = 0, system = 0, idle = 0;
    uint64_t iowait = 0, irq = 0, softirq = 0, steal = 0;
    iss >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal;

    const uint64_t cur_idle = idle + iowait;
    const uint64_t cur_total = user + nice + system + idle + iowait + irq + softirq + steal;

    std::lock_guard<std::mutex> lock(g_cpu_times_mutex);
    if (!g_has_prev_cpu_times) {
        g_has_prev_cpu_times = true;
        g_prev_cpu_idle = cur_idle;
        g_prev_cpu_total = cur_total;
        return 0.0;
    }

    const uint64_t d_idle = cur_idle - g_prev_cpu_idle;
    const uint64_t d_total = cur_total - g_prev_cpu_total;
    g_prev_cpu_idle = cur_idle;
    g_prev_cpu_total = cur_total;

    if (d_total == 0 || d_idle >= d_total) {
        return 0.0;
    }
    double pct = (static_cast<double>(d_total - d_idle) * 100.0) / static_cast<double>(d_total);
    return std::round(pct * 10.0) / 10.0;
}

double query_process_rss_mb() {
    std::ifstream ifs("/proc/self/statm");
    if (!ifs.is_open()) {
        return 0.0;
    }
    uint64_t size_pages = 0;
    uint64_t rss_pages = 0;
    if (!(ifs >> size_pages >> rss_pages)) {
        return 0.0;
    }
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
        page_size = 4096;
    }
    double mb = (static_cast<double>(rss_pages) * static_cast<double>(page_size)) / (1024.0 * 1024.0);
    return std::round(mb * 10.0) / 10.0;
}
#endif

std::string choose_recommended_backend(const std::vector<GpuInfo>& gpus) {
#ifdef __APPLE__
    for (const auto& gpu : gpus) {
        if (gpu.vendor == "apple") {
            return "metal";
        }
    }
    return "cpu";
#else
    bool has_nvidia = false;
    bool has_vulkan_gpu = false;
    for (const auto& gpu : gpus) {
        if (gpu.vendor == "nvidia") {
            has_nvidia = true;
        } else if (gpu.vendor == "amd" || gpu.vendor == "intel" || gpu.vendor == "qualcomm") {
            has_vulkan_gpu = true;
        }
    }
    if (has_nvidia) {
        return "cuda";
    }
    if (has_vulkan_gpu) {
        return "vulkan";
    }
    return "cpu";
#endif
}

json gpus_to_json(const std::vector<GpuInfo>& gpus) {
    json arr = json::array();
    for (size_t i = 0; i < gpus.size(); ++i) {
        const auto& g = gpus[i];
        uint64_t used_mb = (g.vram_total_mb >= g.vram_free_mb) ? (g.vram_total_mb - g.vram_free_mb) : 0;
        std::string backend = (g.vendor == "nvidia") ? "cuda" : (g.vendor == "apple" ? "metal" : "vulkan");
        arr.push_back(json{
            {"index", i},
            {"name", g.name},
            {"vendor", g.vendor},
            {"backend", backend},
            {"vram_total_mb", g.vram_total_mb},
            {"vram_free_mb", g.vram_free_mb},
            {"vram_used_mb", used_mb},
            {"total_mb", g.vram_total_mb},
            {"free_mb", g.vram_free_mb},
            {"used_mb", used_mb},
            {"vram_mb", g.vram_total_mb},
            {"vendor_id", g.vendor_id},
            {"device_id", g.device_id}
        });
    }
    return arr;
}

json summarize_gpus_json(const std::vector<GpuInfo>& gpus) {
    std::vector<const GpuInfo*> discrete;
    for (const auto& g : gpus) {
        if (g.vram_total_mb >= 1024) discrete.push_back(&g);
    }
    std::vector<const GpuInfo*> compute = discrete;
    if (compute.empty()) {
        for (const auto& g : gpus) {
            if (g.vram_total_mb > 0) compute.push_back(&g);
        }
    }
    uint64_t total_mb = 0;
    uint64_t free_mb = 0;
    uint64_t used_mb = 0;
    for (const auto* g : compute) {
        const uint64_t avail = g->vram_free_mb > 0 ? g->vram_free_mb : g->vram_total_mb;
        total_mb += g->vram_total_mb;
        free_mb += avail;
        used_mb += (g->vram_total_mb >= avail) ? (g->vram_total_mb - avail) : 0;
    }
    return json{
        {"gpu_count", compute.size()},
        {"multi_gpu", compute.size() > 1},
        {"vram_total_mb", total_mb},
        {"vram_free_mb", free_mb},
        {"vram_used_mb", used_mb}
    };
}

} // namespace

SystemInfo detect_system(bool force_refresh) {
    std::lock_guard<std::mutex> lock(g_hw_mutex);
    if (!force_refresh && g_cached_sys.has_value()) {
        return *g_cached_sys;
    }

    SystemInfo info{};
    info.os_name = detect_os_name();
    info.cpu_name = detect_cpu_name();
    info.cpu_cores_logical = detect_logical_cores();
    info.cpu_cores_physical = detect_physical_cores(info.cpu_cores_logical);

#ifdef _WIN32
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        info.ram_total_mb = static_cast<uint64_t>(ms.ullTotalPhys) / (1024ULL * 1024ULL);
        info.ram_avail_mb = static_cast<uint64_t>(ms.ullAvailPhys) / (1024ULL * 1024ULL);
    }

    info.gpus = detect_gpus_dxgi();
#else
    query_ram_mb(info.ram_total_mb, info.ram_avail_mb);
    info.gpus = detect_gpus_platform();
#endif
    info.recommended_backend = choose_recommended_backend(info.gpus);

    g_cached_sys = info;
    return info;
}

json system_info_to_json(const SystemInfo& info) {
    const json gsum = summarize_gpus_json(info.gpus);
    return json{
        {"os_name", info.os_name},
        {"cpu_name", info.cpu_name},
        {"cpu_cores_logical", info.cpu_cores_logical},
        {"cpu_cores_physical", info.cpu_cores_physical},
        {"ram_total_mb", info.ram_total_mb},
        {"ram_avail_mb", info.ram_avail_mb},
        {"recommended_backend", info.recommended_backend},
        {"gpu_count", gsum["gpu_count"]},
        {"multi_gpu", gsum["multi_gpu"]},
        {"vram_total_mb", gsum["vram_total_mb"]},
        {"vram_free_mb", gsum["vram_free_mb"]},
        {"vram_used_mb", gsum["vram_used_mb"]},
        {"gpus", gpus_to_json(info.gpus)}
    };
}

json live_performance_snapshot() {
    SystemInfo sys = detect_system(false);

    uint64_t ram_total_mb = sys.ram_total_mb;
    uint64_t ram_avail_mb = sys.ram_avail_mb;
    uint64_t ram_used_mb = 0;
    double ram_percent = 0.0;

#ifdef _WIN32
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        ram_total_mb = static_cast<uint64_t>(ms.ullTotalPhys) / (1024ULL * 1024ULL);
        ram_avail_mb = static_cast<uint64_t>(ms.ullAvailPhys) / (1024ULL * 1024ULL);
        ram_used_mb = (ram_total_mb >= ram_avail_mb) ? (ram_total_mb - ram_avail_mb) : 0;
        if (ms.ullTotalPhys > 0) {
            double pct = (static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys) * 100.0) /
                         static_cast<double>(ms.ullTotalPhys);
            ram_percent = std::round(pct * 10.0) / 10.0;
        }
    }

    // Refresh GPU telemetry live via DXGI (fast, <2ms)
    std::vector<GpuInfo> live_gpus = detect_gpus_dxgi();
#else
    query_ram_mb(ram_total_mb, ram_avail_mb);
    ram_used_mb = (ram_total_mb >= ram_avail_mb) ? (ram_total_mb - ram_avail_mb) : 0;
    if (ram_total_mb > 0) {
        double pct = (static_cast<double>(ram_used_mb) * 100.0) / static_cast<double>(ram_total_mb);
        ram_percent = std::round(pct * 10.0) / 10.0;
    }

    std::vector<GpuInfo> live_gpus = detect_gpus_platform();
#endif
    if (live_gpus.empty() && !sys.gpus.empty()) {
        live_gpus = sys.gpus;
    }

    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();

    const json gsum = summarize_gpus_json(live_gpus);
    return json{
        {"timestamp_ms", now_ms},
        {"os_name", sys.os_name},
        {"cpu_name", sys.cpu_name},
        {"cpu_cores_logical", sys.cpu_cores_logical},
        {"cpu_cores_physical", sys.cpu_cores_physical},
        {"cpu_percent", sample_cpu_percent()},
        {"ram_total_mb", ram_total_mb},
        {"ram_used_mb", ram_used_mb},
        {"ram_avail_mb", ram_avail_mb},
        {"ram_percent", ram_percent},
        {"process_rss_mb", query_process_rss_mb()},
        {"recommended_backend", sys.recommended_backend},
        {"gpu_count", gsum["gpu_count"]},
        {"multi_gpu", gsum["multi_gpu"]},
        {"vram_total_mb", gsum["vram_total_mb"]},
        {"vram_free_mb", gsum["vram_free_mb"]},
        {"vram_used_mb", gsum["vram_used_mb"]},
        {"gpus", gpus_to_json(live_gpus)}
    };
}

} // namespace minillama::hw
