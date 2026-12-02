#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace minillama::sd_convert {

namespace fs = std::filesystem;

constexpr uint32_t GGML_TYPE_F32  = 0;
constexpr uint32_t GGML_TYPE_F16  = 1;
constexpr uint32_t GGML_TYPE_Q4_0 = 2;
constexpr uint32_t GGML_TYPE_Q8_0 = 8;
constexpr uint32_t GGML_TYPE_I8   = 24;
constexpr uint32_t GGML_TYPE_I16  = 25;
constexpr uint32_t GGML_TYPE_I32  = 26;
constexpr uint32_t GGML_TYPE_BF16 = 30;

std::string normalize_format(const std::string& fmt);
std::string output_filename_for(const std::string& src_name, const std::string& fmt);
uint64_t estimate_converted_bytes(uint64_t src_bytes, const std::string& fmt);

bool should_quantize_tensor(const std::string& name,
                            const std::vector<int64_t>& shape,
                            const std::string& dtype,
                            const std::string& fmt);

uint8_t f32_to_fp8_e4m3_scalar(float val);
float fp8_e4m3_to_f32_scalar(uint8_t u8);

void convert_fp16_buffer_to_fp8(const uint16_t* src, uint8_t* dst, size_t count);
void convert_bf16_buffer_to_fp8(const uint16_t* src, uint8_t* dst, size_t count);
void convert_f32_buffer_to_fp8(const float* src, uint8_t* dst, size_t count);

// Quantize contiguous float32 rows (count must be divisible by 32)
void quantize_q8_0(const float* src, uint8_t* dst, size_t count);
void quantize_q4_0(const float* src, uint8_t* dst, size_t count);

struct ConvertResult {
    bool ok = false;
    fs::path output_path;
    std::string output_filename;
    uint64_t input_bytes = 0;
    uint64_t output_bytes = 0;
    double elapsed_sec = 0.0;
    bool cache_hit = false;
    std::string error;
};

using ConvertProgressFn = std::function<void(int pct, const std::string& msg)>;

// Streaming multi-threaded converter: fp8 (.safetensors F8_E4M3), q8_0 (.gguf v3), fp4 (.gguf v3 Q4_0), orig
ConvertResult convert_sd_for_phone(const fs::path& src_path,
                                   const std::string& fmt,
                                   const fs::path& cache_dir_override = {},
                                   ConvertProgressFn on_progress = nullptr);

} // namespace minillama::sd_convert
