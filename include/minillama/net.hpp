#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include "json.hpp"

namespace minillama::net {

namespace fs = std::filesystem;
using json = nlohmann::json;

struct HttpResponse {
    int status = 0;
    std::string body;
    std::map<std::string, std::string> headers;
    std::string error;
    bool ok() const { return status >= 200 && status < 300 && error.empty(); }
};

using ProgressFn = std::function<void(uint64_t downloaded, uint64_t total, const std::string& status)>;

HttpResponse http_get(const std::string& url,
                      const std::map<std::string, std::string>& headers = {},
                      int timeout_ms = 20000);

HttpResponse http_post_json(const std::string& url,
                            const json& payload,
                            const std::map<std::string, std::string>& headers = {},
                            int timeout_ms = 30000);

// Resumable streaming download via native WinHTTP (supports HTTPS, redirects, Range resume)
bool download_file(const std::string& url,
                   const fs::path& dest,
                   const std::map<std::string, std::string>& headers = {},
                   ProgressFn on_progress = nullptr,
                   std::string* error_out = nullptr);

std::string sha256_file(const fs::path& path);
std::string sha256_bytes(const void* data, size_t len);
std::string url_encode(const std::string& value);
std::string random_hex(size_t num_bytes);

} // namespace minillama::net
