#pragma once

#include <filesystem>
#include <string>
#include <vector>
#include "json.hpp"

namespace minillama::embedded_python {

namespace fs = std::filesystem;
using json = nlohmann::json;

// Optional Embedded Python 3.11 runtime (ONLY installed when the user opts into
// Python-dependent modules such as ComfyUI). Core MiniLlama C++ runs 100% natively
// without Python installed.

struct PythonRuntimeInfo {
    bool installed = false;
    bool pip_ready = false;
    std::string version;
    fs::path root_dir;
    fs::path python_exe;
    std::string state = "not_installed"; // not_installed | installing | ready | error
    int progress = 0;
    std::string message;
    std::string error;
};

PythonRuntimeInfo status();
json status_json();

// Downloads official Windows Python Embeddable zip, enables site-packages in ._pth,
// and installs pip asynchronously (or synchronously when blocking=true).
bool start_install(bool blocking = false, std::string* error_out = nullptr);

// Runs a Python command using the embedded runtime (returns exit code, captures output)
int run_embedded_python(const std::vector<std::string>& args,
                        std::string* output_out = nullptr,
                        const fs::path& working_dir = {});

bool pip_install(const std::vector<std::string>& packages, std::string* error_out = nullptr);

} // namespace minillama::embedded_python
