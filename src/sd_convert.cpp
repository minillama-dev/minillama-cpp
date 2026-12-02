#include "minillama/sd_convert.hpp"

#include "minillama/config.hpp"
#include "minillama/net.hpp"
#include "json.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace minillama::sd_convert {

namespace {

using json = nlohmann::json;

static_assert(sizeof(std::streamoff) >= 8, "64-bit std::streamoff is required for large checkpoints");

constexpr uint32_t kGgufVersion = 3;
constexpr uint64_t kGgufAlignment = 32;
constexpr uint64_t kMaxSafetensorsHeaderBytes = 256ULL * 1024ULL * 1024ULL;
constexpr size_t kParallelThresholdElems = 1'000'000;

constexpr std::array<std::string_view, 21> kProtectedSubstrings = {
    "first_stage_model.",
    "vae.",
    "time_embed.",
    "label_emb.",
    "embedding",
    "pos_embed",
    "input_blocks.0.0.",
    "out.2.",
    "conv_in.",
    "conv_out.",
    "img_in.",
    "txt_in.",
    "time_in.",
    "vector_in.",
    "guidance_in.",
    "final_layer.",
    "x_embedder.",
    "t_embedder.",
    "y_embedder.",
    "context_embedder.",
    "scale_shift_table",
};

constexpr std::array<std::string_view, 7> kProtectedSuffixes = {
    ".bias",
    ".scale",
    ".weight_scale",
    ".weight_codebook",
    ".weight_s_channel",
    ".weight_s_rel",
    "_pad_token",
};

constexpr std::array<std::string_view, 4> kFp8KeepDtypeSubstrings = {
    "first_stage_model.",
    "vae.",
    "time_embed.",
    "label_emb.",
};

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

std::string_view trim_ascii(std::string_view s) {
    size_t start = 0;
    while (start < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[start]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') {
            ++start;
        } else {
            break;
        }
    }
    size_t end = s.size();
    while (end > start) {
        unsigned char c = static_cast<unsigned char>(s[end - 1]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') {
            --end;
        } else {
            break;
        }
    }
    return s.substr(start, end - start);
}

inline uint64_t align_up(uint64_t offset, uint64_t alignment = kGgufAlignment) {
    const uint64_t rem = offset % alignment;
    return rem == 0 ? offset : offset + (alignment - rem);
}

bool compute_numel(const std::vector<int64_t>& shape, uint64_t& out_numel) {
    uint64_t acc = 1;
    for (int64_t d : shape) {
        if (d < 0) {
            return false;
        }
        const uint64_t ud = static_cast<uint64_t>(d);
        if (ud != 0 && acc > (std::numeric_limits<uint64_t>::max() / ud)) {
            return false;
        }
        acc *= ud;
    }
    out_numel = acc;
    return true;
}

size_t dtype_element_bytes(std::string_view dtype) {
    if (dtype == "F64" || dtype == "I64" || dtype == "U64") return 8;
    if (dtype == "F32" || dtype == "I32" || dtype == "U32") return 4;
    if (dtype == "F16" || dtype == "BF16" || dtype == "I16" || dtype == "U16") return 2;
    if (dtype == "F8_E4M3" || dtype == "F8_E5M2" || dtype == "I8" || dtype == "U8" || dtype == "BOOL") return 1;
    return 0;
}

// IEEE 754 binary16 -> float32 (exact for all 65,536 bit patterns)
inline float f16_bits_to_f32(uint16_t h) {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;

    if (exp == 0u) {
        if (mant == 0u) {
            return std::bit_cast<float>(sign);
        }
        int shift = 0;
        while ((mant & 0x0400u) == 0u) {
            mant <<= 1;
            ++shift;
        }
        mant &= 0x03FFu;
        const uint32_t f32_exp = static_cast<uint32_t>(127 - 14 - shift);
        return std::bit_cast<float>(sign | (f32_exp << 23) | (mant << 13));
    }
    if (exp == 31u) {
        const uint32_t bits = sign | 0x7F800000u | (mant << 13);
        return std::bit_cast<float>(bits);
    }
    const uint32_t bits = sign | ((exp + 112u) << 23) | (mant << 13);
    return std::bit_cast<float>(bits);
}

// float32 -> IEEE 754 binary16 (round-to-nearest-even, exact for normals, subnormals, Inf, NaN)
inline uint16_t f32_to_f16_bits(float val) {
    const uint32_t bits = std::bit_cast<uint32_t>(val);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const uint32_t exp = (bits >> 23) & 0xFFu;
    const uint32_t mant = bits & 0x7FFFFFu;

    if (exp == 0xFFu) {
        if (mant == 0u) {
            return static_cast<uint16_t>(sign | 0x7C00u); // +/-Inf
        }
        return static_cast<uint16_t>(sign | 0x7E00u | (mant >> 13)); // Quiet NaN
    }

    int32_t h_exp = static_cast<int32_t>(exp) - 127 + 15;
    if (h_exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u); // Overflow -> +/-Inf
    }
    if (h_exp <= 0) {
        if (h_exp < -10) {
            return static_cast<uint16_t>(sign); // Underflow -> +/-0
        }
        const uint32_t sig = mant | 0x800000u;
        const uint32_t shift = static_cast<uint32_t>(14 - h_exp); // [14, 24]
        const uint32_t half = 1u << (shift - 1u);
        const uint32_t rem = sig & ((1u << shift) - 1u);
        uint32_t res = sig >> shift;
        if (rem > half || (rem == half && (res & 1u) != 0u)) {
            ++res;
        }
        return static_cast<uint16_t>(sign | res);
    }

    const uint32_t lsb = (mant >> 13) & 1u;
    const uint32_t rounded = mant + 0x0FFFu + lsb;
    uint32_t h_mant = rounded >> 13;
    if (h_mant >= 0x0400u) {
        h_mant = 0u;
        ++h_exp;
        if (h_exp >= 31) {
            return static_cast<uint16_t>(sign | 0x7C00u);
        }
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(h_exp) << 10) | h_mant);
}

const uint8_t* get_fp16_to_fp8_lut() {
    static std::once_flag once;
    static std::array<uint8_t, 65536> lut;
    std::call_once(once, []() {
        for (uint32_t i = 0; i < 65536u; ++i) {
            lut[i] = f32_to_fp8_e4m3_scalar(f16_bits_to_f32(static_cast<uint16_t>(i)));
        }
    });
    return lut.data();
}

const uint8_t* get_bf16_to_fp8_lut() {
    static std::once_flag once;
    static std::array<uint8_t, 65536> lut;
    std::call_once(once, []() {
        for (uint32_t i = 0; i < 65536u; ++i) {
            const float f = std::bit_cast<float>(i << 16);
            lut[i] = f32_to_fp8_e4m3_scalar(f);
        }
    });
    return lut.data();
}

const float* get_f16_to_f32_lut() {
    static std::once_flag once;
    static std::array<float, 65536> lut;
    std::call_once(once, []() {
        for (uint32_t i = 0; i < 65536u; ++i) {
            lut[i] = f16_bits_to_f32(static_cast<uint16_t>(i));
        }
    });
    return lut.data();
}

const float* get_fp8_to_f32_lut() {
    static std::once_flag once;
    static std::array<float, 256> lut;
    std::call_once(once, []() {
        for (uint32_t i = 0; i < 256u; ++i) {
            lut[i] = fp8_e4m3_to_f32_scalar(static_cast<uint8_t>(i));
        }
    });
    return lut.data();
}

template <typename Fn>
void parallel_for_chunks(size_t total_items, size_t grain, Fn&& fn) {
    if (total_items == 0) {
        return;
    }
    const unsigned int hw = std::thread::hardware_concurrency();
    const size_t max_threads = (hw > 1) ? std::min<size_t>(hw, 32) : 1;
    const size_t total_units = total_items / grain;

    if (max_threads <= 1 || total_items < kParallelThresholdElems || total_units < 2) {
        fn(0, total_items);
        return;
    }

    const size_t n_threads = std::min<size_t>(max_threads, total_units);
    std::vector<std::thread> workers;
    workers.reserve(n_threads - 1);

    for (size_t t = 0; t + 1 < n_threads; ++t) {
        const size_t u0 = (total_units * t) / n_threads;
        const size_t u1 = (total_units * (t + 1)) / n_threads;
        const size_t b = u0 * grain;
        const size_t e = u1 * grain;
        workers.emplace_back([&fn, b, e]() { fn(b, e); });
    }

    const size_t last_u0 = (total_units * (n_threads - 1)) / n_threads;
    fn(last_u0 * grain, total_items);

    for (auto& w : workers) {
        if (w.joinable()) {
            w.join();
        }
    }
}

void convert_f32_buffer_to_f16(const float* src, uint16_t* dst, size_t count) {
    if (count == 0) {
        return;
    }
    parallel_for_chunks(count, 1, [src, dst](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            dst[i] = f32_to_f16_bits(src[i]);
        }
    });
}

void decode_raw_to_f32(const uint8_t* raw,
                       size_t raw_bytes,
                       std::string_view dtype,
                       size_t numel,
                       std::vector<float>& out) {
    out.resize(numel);
    if (numel == 0) {
        return;
    }

    if (dtype == "F32") {
        if (raw_bytes != numel * 4) {
            throw std::runtime_error("Safetensors F32 byte size mismatch");
        }
        std::memcpy(out.data(), raw, raw_bytes);
        return;
    }
    if (dtype == "F16") {
        if (raw_bytes != numel * 2) {
            throw std::runtime_error("Safetensors F16 byte size mismatch");
        }
        const float* lut = get_f16_to_f32_lut();
        float* dst = out.data();
        parallel_for_chunks(numel, 1, [raw, dst, lut](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                uint16_t h = 0;
                std::memcpy(&h, raw + i * 2, 2);
                dst[i] = lut[h];
            }
        });
        return;
    }
    if (dtype == "BF16") {
        if (raw_bytes != numel * 2) {
            throw std::runtime_error("Safetensors BF16 byte size mismatch");
        }
        float* dst = out.data();
        parallel_for_chunks(numel, 1, [raw, dst](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                uint16_t b = 0;
                std::memcpy(&b, raw + i * 2, 2);
                dst[i] = std::bit_cast<float>(static_cast<uint32_t>(b) << 16);
            }
        });
        return;
    }
    if (dtype == "F64") {
        if (raw_bytes != numel * 8) {
            throw std::runtime_error("Safetensors F64 byte size mismatch");
        }
        float* dst = out.data();
        parallel_for_chunks(numel, 1, [raw, dst](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                double d = 0.0;
                std::memcpy(&d, raw + i * 8, 8);
                dst[i] = static_cast<float>(d);
            }
        });
        return;
    }
    if (dtype == "F8_E4M3") {
        if (raw_bytes != numel) {
            throw std::runtime_error("Safetensors F8_E4M3 byte size mismatch");
        }
        const float* lut = get_fp8_to_f32_lut();
        float* dst = out.data();
        parallel_for_chunks(numel, 1, [raw, dst, lut](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                dst[i] = lut[raw[i]];
            }
        });
        return;
    }
    throw std::runtime_error("Unsupported floating dtype for conversion: " + std::string(dtype));
}

std::pair<json, uint64_t> read_safetensors_header(std::ifstream& src, uint64_t file_size) {
    if (file_size < 8) {
        throw std::runtime_error("Invalid safetensors file: file shorter than 8 bytes");
    }
    uint64_t hdr_len = 0;
    src.read(reinterpret_cast<char*>(&hdr_len), 8);
    if (src.gcount() != 8) {
        throw std::runtime_error("Invalid safetensors file: truncated header length");
    }
    if (hdr_len == 0 || hdr_len > kMaxSafetensorsHeaderBytes || 8ULL + hdr_len > file_size) {
        throw std::runtime_error("Invalid safetensors header length: " + std::to_string(hdr_len));
    }

    std::string raw_hdr(static_cast<size_t>(hdr_len), '\0');
    src.read(raw_hdr.data(), static_cast<std::streamsize>(hdr_len));
    if (static_cast<uint64_t>(src.gcount()) != hdr_len) {
        throw std::runtime_error("Invalid safetensors file: truncated JSON header");
    }

    json header = json::parse(raw_hdr);
    if (!header.is_object()) {
        throw std::runtime_error("Invalid safetensors header JSON (expected object)");
    }
    return {std::move(header), 8ULL + hdr_len};
}

void write_all(std::ofstream& dst, const void* data, size_t bytes) {
    if (bytes == 0) {
        return;
    }
    dst.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(bytes));
    if (!dst) {
        throw std::runtime_error("Failed writing to output file (disk full or I/O error)");
    }
}

void read_exact_at(std::ifstream& src, uint64_t offset, void* dst, size_t bytes) {
    if (bytes == 0) {
        return;
    }
    src.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!src) {
        throw std::runtime_error("Failed seeking in source safetensors file");
    }
    src.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(bytes));
    if (static_cast<size_t>(src.gcount()) != bytes) {
        throw std::runtime_error("Unexpected EOF while reading source tensor bytes");
    }
}

void atomic_replace_file(const fs::path& tmp_path, const fs::path& dst_path) {
#ifdef _WIN32
    if (!MoveFileExW(tmp_path.c_str(),
                     dst_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        throw std::runtime_error("Failed to atomically move temporary file into place (Win32 error " +
                                 std::to_string(err) + ")");
    }
#else
    std::error_code ec;
    fs::rename(tmp_path, dst_path, ec);
    if (ec) {
        throw std::runtime_error("Failed to atomically rename temporary file: " + ec.message());
    }
#endif
}

void append_le_u32(std::vector<uint8_t>& buf, uint32_t v) {
    uint8_t b[4];
    std::memcpy(b, &v, 4);
    buf.insert(buf.end(), b, b + 4);
}

void append_le_u64(std::vector<uint8_t>& buf, uint64_t v) {
    uint8_t b[8];
    std::memcpy(b, &v, 8);
    buf.insert(buf.end(), b, b + 8);
}

struct Fp8TensorPlan {
    std::string name;
    std::string in_dtype;
    std::string out_dtype;
    std::vector<int64_t> shape;
    uint64_t numel = 0;
    uint64_t in_begin = 0;
    uint64_t in_end = 0;
    uint64_t out_nbytes = 0;
};

void convert_to_fp8_safetensors(const fs::path& src_path,
                                const fs::path& dst_path,
                                uint64_t src_file_size,
                                const ConvertProgressFn& on_progress) {
    fs::path tmp_path = dst_path;
    tmp_path += ".tmp";

    try {
        {
            std::ifstream src(src_path, std::ios::binary);
            if (!src) {
                throw std::runtime_error("Failed to open source safetensors: " + src_path.string());
            }

            auto [in_header, data_start] = read_safetensors_header(src, src_file_size);

            json out_header = json::object();
            json meta_copy = json::object();
            if (in_header.contains("__metadata__") && in_header["__metadata__"].is_object()) {
                meta_copy = in_header["__metadata__"];
            }
            meta_copy["minillama_format"] = "fp8_e4m3";
            out_header["__metadata__"] = std::move(meta_copy);

            std::vector<Fp8TensorPlan> plan;
            plan.reserve(in_header.size());

            for (auto it = in_header.begin(); it != in_header.end(); ++it) {
                const std::string& name = it.key();
                if (name == "__metadata__") {
                    continue;
                }
                const json& info = it.value();
                if (!info.is_object() || !info.contains("dtype") || !info.contains("shape") ||
                    !info.contains("data_offsets")) {
                    throw std::runtime_error("Malformed safetensors entry for tensor: " + name);
                }

                Fp8TensorPlan item;
                item.name = name;
                item.in_dtype = info["dtype"].get<std::string>();
                item.shape = info["shape"].get<std::vector<int64_t>>();
                const auto& offs = info["data_offsets"];
                if (!offs.is_array() || offs.size() != 2) {
                    throw std::runtime_error("Invalid data_offsets for tensor: " + name);
                }
                item.in_begin = offs[0].get<uint64_t>();
                item.in_end = offs[1].get<uint64_t>();
                if (item.in_end < item.in_begin || data_start + item.in_end > src_file_size) {
                    throw std::runtime_error("Out-of-bounds data_offsets for tensor: " + name);
                }
                if (!compute_numel(item.shape, item.numel)) {
                    throw std::runtime_error("Invalid tensor shape for: " + name);
                }

                const std::string low = to_lower_ascii(name);
                bool keep_fp8_sensitive = false;
                for (std::string_view tok : kFp8KeepDtypeSubstrings) {
                    if (low.find(tok) != std::string::npos) {
                        keep_fp8_sensitive = true;
                        break;
                    }
                }

                if (should_quantize_tensor(name, item.shape, item.in_dtype, "fp8")) {
                    item.out_dtype = "F8_E4M3";
                    item.out_nbytes = item.numel;
                } else if ((item.in_dtype == "F32" || item.in_dtype == "BF16" || item.in_dtype == "F64") &&
                           item.shape.size() >= 2 && item.numel >= 1024 && !keep_fp8_sensitive) {
                    item.out_dtype = "F16";
                    item.out_nbytes = item.numel * 2ULL;
                } else {
                    item.out_dtype = item.in_dtype;
                    item.out_nbytes = item.in_end - item.in_begin;
                }

                plan.push_back(std::move(item));
            }

            // Sort by source offset so both source reads and destination writes are strictly sequential.
            std::stable_sort(plan.begin(), plan.end(), [](const Fp8TensorPlan& a, const Fp8TensorPlan& b) {
                return a.in_begin < b.in_begin;
            });

            uint64_t out_cursor = 0;
            uint64_t total_in_bytes = 0;
            for (const auto& item : plan) {
                out_header[item.name] = {
                    {"dtype", item.out_dtype},
                    {"shape", item.shape},
                    {"data_offsets", {out_cursor, out_cursor + item.out_nbytes}},
                };
                out_cursor += item.out_nbytes;
                total_in_bytes += (item.in_end - item.in_begin);
            }

            std::string hdr_bytes = out_header.dump();
            const size_t pad = (8 - (hdr_bytes.size() % 8)) % 8;
            if (pad != 0) {
                hdr_bytes.append(pad, ' ');
            }

            std::error_code ec;
            fs::create_directories(dst_path.parent_path(), ec);

            std::ofstream dst(tmp_path, std::ios::binary | std::ios::trunc);
            if (!dst) {
                throw std::runtime_error("Failed to create temporary FP8 safetensors file: " + tmp_path.string());
            }

            const uint64_t hdr_len = static_cast<uint64_t>(hdr_bytes.size());
            write_all(dst, &hdr_len, 8);
            write_all(dst, hdr_bytes.data(), hdr_bytes.size());

            std::vector<uint8_t> raw_buf;
            std::vector<uint16_t> u16_buf;
            std::vector<float> f32_buf;
            std::vector<uint8_t> out_buf;

            uint64_t processed_bytes = 0;
            int last_pct = -1;

            for (size_t idx = 0; idx < plan.size(); ++idx) {
                const auto& item = plan[idx];
                const size_t in_bytes = static_cast<size_t>(item.in_end - item.in_begin);
                const size_t numel = static_cast<size_t>(item.numel);

                if (item.in_dtype == item.out_dtype) {
                    raw_buf.resize(in_bytes);
                    read_exact_at(src, data_start + item.in_begin, raw_buf.data(), in_bytes);
                    write_all(dst, raw_buf.data(), in_bytes);
                } else if (item.out_dtype == "F8_E4M3") {
                    out_buf.resize(numel);
                    if (item.in_dtype == "F16") {
                        if (in_bytes != numel * 2) {
                            throw std::runtime_error("F16 byte length mismatch on tensor: " + item.name);
                        }
                        u16_buf.resize(numel);
                        read_exact_at(src, data_start + item.in_begin, u16_buf.data(), in_bytes);
                        convert_fp16_buffer_to_fp8(u16_buf.data(), out_buf.data(), numel);
                    } else if (item.in_dtype == "BF16") {
                        if (in_bytes != numel * 2) {
                            throw std::runtime_error("BF16 byte length mismatch on tensor: " + item.name);
                        }
                        u16_buf.resize(numel);
                        read_exact_at(src, data_start + item.in_begin, u16_buf.data(), in_bytes);
                        convert_bf16_buffer_to_fp8(u16_buf.data(), out_buf.data(), numel);
                    } else if (item.in_dtype == "F32") {
                        if (in_bytes != numel * 4) {
                            throw std::runtime_error("F32 byte length mismatch on tensor: " + item.name);
                        }
                        f32_buf.resize(numel);
                        read_exact_at(src, data_start + item.in_begin, f32_buf.data(), in_bytes);
                        convert_f32_buffer_to_fp8(f32_buf.data(), out_buf.data(), numel);
                    } else {
                        raw_buf.resize(in_bytes);
                        read_exact_at(src, data_start + item.in_begin, raw_buf.data(), in_bytes);
                        decode_raw_to_f32(raw_buf.data(), in_bytes, item.in_dtype, numel, f32_buf);
                        convert_f32_buffer_to_fp8(f32_buf.data(), out_buf.data(), numel);
                    }
                    write_all(dst, out_buf.data(), out_buf.size());
                } else if (item.out_dtype == "F16") {
                    raw_buf.resize(in_bytes);
                    read_exact_at(src, data_start + item.in_begin, raw_buf.data(), in_bytes);
                    decode_raw_to_f32(raw_buf.data(), in_bytes, item.in_dtype, numel, f32_buf);
                    u16_buf.resize(numel);
                    convert_f32_buffer_to_f16(f32_buf.data(), u16_buf.data(), numel);
                    write_all(dst, u16_buf.data(), numel * 2);
                } else {
                    raw_buf.resize(in_bytes);
                    read_exact_at(src, data_start + item.in_begin, raw_buf.data(), in_bytes);
                    write_all(dst, raw_buf.data(), in_bytes);
                }

                processed_bytes += in_bytes;
                if (on_progress && total_in_bytes > 0) {
                    int pct = static_cast<int>((processed_bytes * 98ULL) / total_in_bytes);
                    if (pct > 98) pct = 98;
                    if (pct != last_pct) {
                        last_pct = pct;
                        on_progress(pct, "Converting to FP8 (" + std::to_string(idx + 1) + "/" +
                                             std::to_string(plan.size()) + " tensors)");
                    }
                }
            }

            dst.flush();
            if (!dst) {
                throw std::runtime_error("Failed flushing temporary FP8 safetensors file");
            }
            dst.close();
        }

        atomic_replace_file(tmp_path, dst_path);
    } catch (...) {
        std::error_code ec;
        if (fs::exists(tmp_path, ec)) {
            fs::remove(tmp_path, ec);
        }
        throw;
    }
}

struct GgufTensorPlan {
    std::string name;
    std::string in_dtype;
    std::vector<uint64_t> ne; // Reversed PyTorch shape (ggml order)
    uint64_t numel = 0;
    uint64_t in_begin = 0;
    uint64_t in_end = 0;
    uint32_t out_type = GGML_TYPE_F16;
    uint64_t out_nbytes = 0;
    uint64_t rel_offset = 0;
};

void convert_to_gguf(const fs::path& src_path,
                     const fs::path& dst_path,
                     const std::string& norm_fmt,
                     uint64_t src_file_size,
                     const ConvertProgressFn& on_progress) {
    const uint32_t target_ggml_type = (norm_fmt == "fp4") ? GGML_TYPE_Q4_0 : GGML_TYPE_Q8_0;
    fs::path tmp_path = dst_path;
    tmp_path += ".tmp";

    try {
        {
            std::ifstream src(src_path, std::ios::binary);
            if (!src) {
                throw std::runtime_error("Failed to open source safetensors: " + src_path.string());
            }

            auto [in_header, data_start] = read_safetensors_header(src, src_file_size);

            std::vector<GgufTensorPlan> plan;
            plan.reserve(in_header.size());

            for (auto it = in_header.begin(); it != in_header.end(); ++it) {
                const std::string& name = it.key();
                if (name == "__metadata__") {
                    continue;
                }
                const std::string low = to_lower_ascii(name);
                if (low.ends_with(".comfy_quant") || low.ends_with(".scale_input")) {
                    continue;
                }

                const json& info = it.value();
                if (!info.is_object() || !info.contains("dtype") || !info.contains("shape") ||
                    !info.contains("data_offsets")) {
                    throw std::runtime_error("Malformed safetensors entry for tensor: " + name);
                }

                const std::string in_dtype = info["dtype"].get<std::string>();
                if (in_dtype == "U8") {
                    continue;
                }

                std::vector<int64_t> norm_shape = info["shape"].get<std::vector<int64_t>>();
                const auto& offs = info["data_offsets"];
                if (!offs.is_array() || offs.size() != 2) {
                    throw std::runtime_error("Invalid data_offsets for tensor: " + name);
                }
                const uint64_t begin = offs[0].get<uint64_t>();
                const uint64_t end = offs[1].get<uint64_t>();
                if (end < begin || data_start + end > src_file_size) {
                    throw std::runtime_error("Out-of-bounds data_offsets for tensor: " + name);
                }

                // Collapse 5D -> 4D just like safetensors_io.cpp, and make 0D scalars 1D [1]
                if (norm_shape.size() == 5) {
                    norm_shape = {norm_shape[0] * norm_shape[1], norm_shape[2], norm_shape[3], norm_shape[4]};
                } else if (norm_shape.empty()) {
                    norm_shape = {1};
                } else if (norm_shape.size() > 4) {
                    continue;
                }

                uint64_t numel = 0;
                if (!compute_numel(norm_shape, numel)) {
                    continue;
                }

                const size_t elem_sz = dtype_element_bytes(in_dtype);
                if (elem_sz == 0 || (end - begin) != numel * elem_sz) {
                    continue;
                }

                uint32_t out_type = GGML_TYPE_F16;
                uint64_t out_nbytes = 0;

                if (should_quantize_tensor(name, norm_shape, in_dtype, norm_fmt)) {
                    out_type = target_ggml_type;
                    const uint64_t n_blocks = numel / 32ULL;
                    out_nbytes = n_blocks * ((out_type == GGML_TYPE_Q4_0) ? 18ULL : 34ULL);
                } else if (in_dtype == "F16" || in_dtype == "BF16") {
                    out_type = GGML_TYPE_F16;
                    out_nbytes = numel * 2ULL;
                } else if (in_dtype == "F32" || in_dtype == "F64") {
                    if (norm_shape.size() >= 2 && numel >= 1024) {
                        out_type = GGML_TYPE_F16;
                        out_nbytes = numel * 2ULL;
                    } else {
                        out_type = GGML_TYPE_F32;
                        out_nbytes = numel * 4ULL;
                    }
                } else if (in_dtype == "F8_E4M3") {
                    out_type = GGML_TYPE_F16;
                    out_nbytes = numel * 2ULL;
                } else if (in_dtype == "I32" || in_dtype == "I64") {
                    out_type = GGML_TYPE_I32;
                    out_nbytes = numel * 4ULL;
                } else if (in_dtype == "I16") {
                    out_type = GGML_TYPE_I16;
                    out_nbytes = numel * 2ULL;
                } else if (in_dtype == "I8") {
                    out_type = GGML_TYPE_I8;
                    out_nbytes = numel;
                } else {
                    continue;
                }

                GgufTensorPlan item;
                item.name = name;
                item.in_dtype = in_dtype;
                item.ne.reserve(norm_shape.size());
                for (auto rit = norm_shape.rbegin(); rit != norm_shape.rend(); ++rit) {
                    item.ne.push_back(static_cast<uint64_t>(*rit));
                }
                item.numel = numel;
                item.in_begin = begin;
                item.in_end = end;
                item.out_type = out_type;
                item.out_nbytes = out_nbytes;
                plan.push_back(std::move(item));
            }

            // Sort by input offset for strictly sequential I/O on large checkpoints
            std::stable_sort(plan.begin(), plan.end(), [](const GgufTensorPlan& a, const GgufTensorPlan& b) {
                return a.in_begin < b.in_begin;
            });

            uint64_t data_offset_cursor = 0;
            uint64_t total_in_bytes = 0;
            for (auto& item : plan) {
                item.rel_offset = align_up(data_offset_cursor, kGgufAlignment);
                data_offset_cursor = item.rel_offset + item.out_nbytes;
                total_in_bytes += (item.in_end - item.in_begin);
            }

            // Serialize GGUF v3 header
            std::vector<uint8_t> hdr;
            hdr.reserve(24 + plan.size() * 96);
            hdr.push_back('G');
            hdr.push_back('G');
            hdr.push_back('U');
            hdr.push_back('F');
            append_le_u32(hdr, kGgufVersion);
            append_le_u64(hdr, static_cast<uint64_t>(plan.size()));
            append_le_u64(hdr, 0ULL); // n_kv = 0 (default alignment is 32 bytes)

            for (const auto& item : plan) {
                append_le_u64(hdr, static_cast<uint64_t>(item.name.size()));
                hdr.insert(hdr.end(), item.name.begin(), item.name.end());
                append_le_u32(hdr, static_cast<uint32_t>(item.ne.size()));
                for (uint64_t dim : item.ne) {
                    append_le_u64(hdr, dim);
                }
                append_le_u32(hdr, item.out_type);
                append_le_u64(hdr, item.rel_offset);
            }

            const uint64_t pad_hdr = align_up(hdr.size(), kGgufAlignment) - hdr.size();
            if (pad_hdr != 0) {
                hdr.insert(hdr.end(), static_cast<size_t>(pad_hdr), 0u);
            }

            std::error_code ec;
            fs::create_directories(dst_path.parent_path(), ec);

            std::ofstream dst(tmp_path, std::ios::binary | std::ios::trunc);
            if (!dst) {
                throw std::runtime_error("Failed to create temporary GGUF file: " + tmp_path.string());
            }

            write_all(dst, hdr.data(), hdr.size());

            constexpr std::array<uint8_t, 32> kZeroPad{};
            std::vector<uint8_t> raw_buf;
            std::vector<float> f32_buf;
            std::vector<uint16_t> u16_buf;
            std::vector<int32_t> i32_buf;
            std::vector<uint8_t> out_buf;

            uint64_t written_data = 0;
            uint64_t processed_bytes = 0;
            int last_pct = -1;
            const std::string fmt_label = (norm_fmt == "fp4") ? "Q4_0" : "Q8_0";

            for (size_t idx = 0; idx < plan.size(); ++idx) {
                const auto& item = plan[idx];

                if (item.rel_offset > written_data) {
                    uint64_t gap = item.rel_offset - written_data;
                    while (gap > 0) {
                        const size_t chunk = static_cast<size_t>(std::min<uint64_t>(gap, kZeroPad.size()));
                        write_all(dst, kZeroPad.data(), chunk);
                        gap -= chunk;
                    }
                    written_data = item.rel_offset;
                }

                const size_t in_bytes = static_cast<size_t>(item.in_end - item.in_begin);
                const size_t numel = static_cast<size_t>(item.numel);

                raw_buf.resize(in_bytes);
                read_exact_at(src, data_start + item.in_begin, raw_buf.data(), in_bytes);

                if (item.out_type == GGML_TYPE_Q4_0) {
                    decode_raw_to_f32(raw_buf.data(), in_bytes, item.in_dtype, numel, f32_buf);
                    out_buf.resize(static_cast<size_t>(item.out_nbytes));
                    quantize_q4_0(f32_buf.data(), out_buf.data(), numel);
                    write_all(dst, out_buf.data(), out_buf.size());
                } else if (item.out_type == GGML_TYPE_Q8_0) {
                    decode_raw_to_f32(raw_buf.data(), in_bytes, item.in_dtype, numel, f32_buf);
                    out_buf.resize(static_cast<size_t>(item.out_nbytes));
                    quantize_q8_0(f32_buf.data(), out_buf.data(), numel);
                    write_all(dst, out_buf.data(), out_buf.size());
                } else if (item.out_type == GGML_TYPE_F16) {
                    if (item.in_dtype == "F16") {
                        write_all(dst, raw_buf.data(), in_bytes);
                    } else {
                        decode_raw_to_f32(raw_buf.data(), in_bytes, item.in_dtype, numel, f32_buf);
                        u16_buf.resize(numel);
                        convert_f32_buffer_to_f16(f32_buf.data(), u16_buf.data(), numel);
                        write_all(dst, u16_buf.data(), numel * 2);
                    }
                } else if (item.out_type == GGML_TYPE_F32) {
                    if (item.in_dtype == "F32") {
                        write_all(dst, raw_buf.data(), in_bytes);
                    } else {
                        decode_raw_to_f32(raw_buf.data(), in_bytes, item.in_dtype, numel, f32_buf);
                        write_all(dst, f32_buf.data(), numel * 4);
                    }
                } else if (item.out_type == GGML_TYPE_I32) {
                    if (item.in_dtype == "I32") {
                        write_all(dst, raw_buf.data(), in_bytes);
                    } else {
                        i32_buf.resize(numel);
                        for (size_t i = 0; i < numel; ++i) {
                            int64_t v64 = 0;
                            std::memcpy(&v64, raw_buf.data() + i * 8, 8);
                            i32_buf[i] = static_cast<int32_t>(v64);
                        }
                        write_all(dst, i32_buf.data(), numel * 4);
                    }
                } else {
                    write_all(dst, raw_buf.data(), in_bytes);
                }

                written_data += item.out_nbytes;
                processed_bytes += in_bytes;

                if (on_progress && total_in_bytes > 0) {
                    int pct = static_cast<int>((processed_bytes * 98ULL) / total_in_bytes);
                    if (pct > 98) pct = 98;
                    if (pct != last_pct) {
                        last_pct = pct;
                        on_progress(pct, "Quantizing to " + fmt_label + " (" + std::to_string(idx + 1) + "/" +
                                             std::to_string(plan.size()) + " tensors)");
                    }
                }
            }

            dst.flush();
            if (!dst) {
                throw std::runtime_error("Failed flushing temporary GGUF file");
            }
            dst.close();
        }

        atomic_replace_file(tmp_path, dst_path);
    } catch (...) {
        std::error_code ec;
        if (fs::exists(tmp_path, ec)) {
            fs::remove(tmp_path, ec);
        }
        throw;
    }
}

std::shared_ptr<std::mutex> get_path_mutex(const fs::path& path) {
    static std::mutex guard;
    static std::unordered_map<std::string, std::shared_ptr<std::mutex>> locks;
    std::lock_guard<std::mutex> lg(guard);
    const std::string key = path.generic_string();
    auto& ptr = locks[key];
    if (!ptr) {
        ptr = std::make_shared<std::mutex>();
    }
    return ptr;
}

} // namespace

std::string normalize_format(const std::string& fmt) {
    const std::string val = to_lower_ascii(trim_ascii(fmt));
    if (val.empty() || val == "orig" || val == "original" || val == "none") {
        return "orig";
    }
    if (val == "fp8" || val == "f8" || val == "f8_e4m3" || val == "fp8_e4m3") {
        return "fp8";
    }
    if (val == "q8" || val == "q8_0" || val == "int8" || val == "8bit") {
        return "q8_0";
    }
    if (val == "fp4" || val == "q4" || val == "q4_0" || val == "int4" || val == "4bit") {
        return "fp4";
    }
    return "orig";
}

std::string output_filename_for(const std::string& src_name, const std::string& fmt) {
    const std::string norm = normalize_format(fmt);
    constexpr std::string_view kExt = ".safetensors";
    if (norm == "orig" || src_name.size() < kExt.size()) {
        return src_name;
    }
    const std::string low = to_lower_ascii(src_name);
    if (!low.ends_with(kExt)) {
        return src_name;
    }
    const std::string stem = src_name.substr(0, src_name.size() - kExt.size());
    if (norm == "fp8") {
        return stem + "_fp8.safetensors";
    }
    if (norm == "q8_0") {
        return stem + "_q8_0.gguf";
    }
    if (norm == "fp4") {
        return stem + "_q4_0.gguf";
    }
    return src_name;
}

uint64_t estimate_converted_bytes(uint64_t src_bytes, const std::string& fmt) {
    const std::string norm = normalize_format(fmt);
    if (src_bytes == 0 || norm == "orig") {
        return src_bytes;
    }
    if (norm == "fp8") {
        return std::max<uint64_t>(1, static_cast<uint64_t>(static_cast<double>(src_bytes) * 0.54));
    }
    if (norm == "q8_0") {
        return std::max<uint64_t>(1, static_cast<uint64_t>(static_cast<double>(src_bytes) * 0.56));
    }
    if (norm == "fp4") {
        return std::max<uint64_t>(1, static_cast<uint64_t>(static_cast<double>(src_bytes) * 0.36));
    }
    return src_bytes;
}

bool should_quantize_tensor(const std::string& name,
                            const std::vector<int64_t>& shape,
                            const std::string& dtype,
                            const std::string& fmt) {
    const std::string norm = normalize_format(fmt);
    if (norm == "orig") {
        return false;
    }
    if (dtype != "F16" && dtype != "BF16" && dtype != "F32" && dtype != "F64" && dtype != "F8_E4M3") {
        return false;
    }
    if (shape.size() < 2) {
        return false;
    }

    uint64_t numel = 1;
    for (int64_t d : shape) {
        if (d <= 0) {
            return false;
        }
        const uint64_t ud = static_cast<uint64_t>(d);
        if (numel > (std::numeric_limits<uint64_t>::max() / ud)) {
            return false;
        }
        numel *= ud;
    }

    const uint64_t min_elems = (norm == "fp4") ? 16384ULL : 4096ULL;
    if (numel < min_elems) {
        return false;
    }

    const std::string low = to_lower_ascii(name);
    for (std::string_view suf : kProtectedSuffixes) {
        if (low.ends_with(suf)) {
            return false;
        }
    }
    for (std::string_view tok : kProtectedSubstrings) {
        if (low.find(tok) != std::string::npos) {
            return false;
        }
    }
    if (low.find("norm") != std::string::npos && shape.size() <= 2) {
        const int64_t min_dim = *std::min_element(shape.begin(), shape.end());
        if (min_dim <= 4) {
            return false;
        }
    }

    if (norm == "q8_0" || norm == "fp4") {
        // In GGUF, ne[0] is the innermost (last PyTorch) dimension and must be divisible by 32.
        if ((shape.back() % 32) != 0) {
            return false;
        }
    }
    return true;
}

uint8_t f32_to_fp8_e4m3_scalar(float val) {
    const uint32_t bits = std::bit_cast<uint32_t>(val);
    const uint8_t sign = static_cast<uint8_t>((bits >> 24) & 0x80u);
    const uint32_t ab = bits & 0x7FFFFFFFu;

    // NaN -> signed zero (never emit E4M3FN NaN 0x7F / 0xFF)
    if (ab > 0x7F800000u) {
        return sign;
    }
    // +/-Inf or magnitude >= 448.0f -> clamp to max finite E4M3FN (exp=15, mant=6 -> 0x7E)
    if (ab >= 0x43E00000u) {
        return static_cast<uint8_t>(sign | 0x7Eu);
    }

    // Subnormal / zero region: |val| < 2^-6 (0x3C800000)
    if (ab < 0x3C800000u) {
        // |val| <= 2^-10 (half of smallest subnormal 2^-9) rounds to 0 under RNE
        if (ab <= 0x3A800000u) {
            return sign;
        }
        const uint32_t f32_exp = (ab >> 23) & 0xFFu; // [117, 120]
        const uint32_t sig = (ab & 0x7FFFFFu) | 0x800000u;
        const uint32_t shift = 141u - f32_exp; // [21, 24]
        const uint32_t half = 1u << (shift - 1u);
        const uint32_t rem = sig & ((1u << shift) - 1u);
        uint32_t q = sig >> shift;
        if (rem > half || (rem == half && (q & 1u) != 0u)) {
            ++q;
        }
        // Note: q == 8 (0x08) cleanly becomes smallest normal (exp=1, mant=0)
        return static_cast<uint8_t>(sign | q);
    }

    // Normal region: round-to-nearest-even from 23 mantissa bits -> 3 bits
    const uint32_t f32_exp = (ab >> 23) & 0xFFu;
    const uint32_t f32_mant = ab & 0x7FFFFFu;
    const uint32_t lsb = (f32_mant >> 20) & 1u;
    const uint32_t rounded = f32_mant + 0x7FFFFu + lsb;
    uint32_t mant3 = rounded >> 20;
    uint32_t e4 = f32_exp - 120u; // (f32_exp - 127) + 7

    if (mant3 >= 8u) {
        mant3 = 0u;
        ++e4;
    }
    if (e4 > 15u || (e4 == 15u && mant3 >= 7u)) {
        e4 = 15u;
        mant3 = 6u;
    }
    return static_cast<uint8_t>(sign | (e4 << 3) | mant3);
}

float fp8_e4m3_to_f32_scalar(uint8_t u8) {
    const float sign = (u8 & 0x80u) ? -1.0f : 1.0f;
    const uint32_t exp = (u8 >> 3) & 0x0Fu;
    const uint32_t mant = u8 & 0x07u;

    if (exp == 15u && mant == 7u) {
        return sign * 0.0f;
    }
    if (exp == 0u) {
        return sign * (static_cast<float>(mant) * (1.0f / 512.0f));
    }
    const uint32_t bits = ((exp + 120u) << 23) | (mant << 20);
    return sign * std::bit_cast<float>(bits);
}

void convert_fp16_buffer_to_fp8(const uint16_t* src, uint8_t* dst, size_t count) {
    if (count == 0) {
        return;
    }
    const uint8_t* lut = get_fp16_to_fp8_lut();
    parallel_for_chunks(count, 1, [src, dst, lut](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            dst[i] = lut[src[i]];
        }
    });
}

void convert_bf16_buffer_to_fp8(const uint16_t* src, uint8_t* dst, size_t count) {
    if (count == 0) {
        return;
    }
    const uint8_t* lut = get_bf16_to_fp8_lut();
    parallel_for_chunks(count, 1, [src, dst, lut](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            dst[i] = lut[src[i]];
        }
    });
}

void convert_f32_buffer_to_fp8(const float* src, uint8_t* dst, size_t count) {
    if (count == 0) {
        return;
    }
    parallel_for_chunks(count, 1, [src, dst](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            dst[i] = f32_to_fp8_e4m3_scalar(src[i]);
        }
    });
}

void quantize_q8_0(const float* src, uint8_t* dst, size_t count) {
    if (count == 0) {
        return;
    }
    if ((count % 32) != 0) {
        throw std::invalid_argument("Q8_0 requires element count divisible by 32, got " + std::to_string(count));
    }

    parallel_for_chunks(count, 32, [src, dst](size_t begin, size_t end) {
        const size_t blk_begin = begin / 32;
        const size_t blk_end = end / 32;
        for (size_t b = blk_begin; b < blk_end; ++b) {
            const float* blk_src = src + b * 32;
            uint8_t* blk_dst = dst + b * 34;

            float xv[32];
            float amax = 0.0f;
            for (int j = 0; j < 32; ++j) {
                float v = blk_src[j];
                if (!std::isfinite(v)) {
                    v = 0.0f;
                }
                xv[j] = v;
                const float av = std::fabs(v);
                if (av > amax) {
                    amax = av;
                }
            }

            const float d = amax / 127.0f;
            const float inv_d = (d != 0.0f) ? (1.0f / d) : 0.0f;
            const uint16_t d_f16 = f32_to_f16_bits(d);
            std::memcpy(blk_dst, &d_f16, 2);

            int8_t* qs = reinterpret_cast<int8_t*>(blk_dst + 2);
            for (int j = 0; j < 32; ++j) {
                long q = std::lrintf(xv[j] * inv_d);
                if (q < -127L) {
                    q = -127L;
                } else if (q > 127L) {
                    q = 127L;
                }
                qs[j] = static_cast<int8_t>(q);
            }
        }
    });
}

void quantize_q4_0(const float* src, uint8_t* dst, size_t count) {
    if (count == 0) {
        return;
    }
    if ((count % 32) != 0) {
        throw std::invalid_argument("Q4_0 requires element count divisible by 32, got " + std::to_string(count));
    }

    parallel_for_chunks(count, 32, [src, dst](size_t begin, size_t end) {
        const size_t blk_begin = begin / 32;
        const size_t blk_end = end / 32;
        for (size_t b = blk_begin; b < blk_end; ++b) {
            const float* blk_src = src + b * 32;
            uint8_t* blk_dst = dst + b * 18;

            float xv[32];
            float amax = -1.0f;
            float signed_max = 0.0f;
            for (int j = 0; j < 32; ++j) {
                float v = blk_src[j];
                if (!std::isfinite(v)) {
                    v = 0.0f;
                }
                xv[j] = v;
                const float av = std::fabs(v);
                if (av > amax) {
                    amax = av;
                    signed_max = v;
                }
            }

            const float d = signed_max / -8.0f;
            const float inv_d = (d != 0.0f) ? (1.0f / d) : 0.0f;
            const uint16_t d_f16 = f32_to_f16_bits(d);
            std::memcpy(blk_dst, &d_f16, 2);

            uint8_t* qs = blk_dst + 2;
            for (int j = 0; j < 16; ++j) {
                int xi0 = static_cast<int>(std::floor(xv[j] * inv_d + 8.5f));
                int xi1 = static_cast<int>(std::floor(xv[j + 16] * inv_d + 8.5f));
                if (xi0 < 0) xi0 = 0;
                else if (xi0 > 15) xi0 = 15;
                if (xi1 < 0) xi1 = 0;
                else if (xi1 > 15) xi1 = 15;
                qs[j] = static_cast<uint8_t>(xi0 | (xi1 << 4));
            }
        }
    });
}

ConvertResult convert_sd_for_phone(const fs::path& src_path,
                                   const std::string& fmt,
                                   const fs::path& cache_dir_override,
                                   ConvertProgressFn on_progress) {
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed_sec = [&t0]() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    };

    ConvertResult res;
    std::error_code ec;

    if (!fs::is_regular_file(src_path, ec)) {
        res.error = "Source checkpoint does not exist: " + src_path.string();
        res.elapsed_sec = elapsed_sec();
        return res;
    }

    const uint64_t src_size = fs::file_size(src_path, ec);
    if (ec) {
        res.error = "Failed to query source file size: " + ec.message();
        res.elapsed_sec = elapsed_sec();
        return res;
    }
    res.input_bytes = src_size;

    const std::string norm = normalize_format(fmt);
    const std::string src_name = src_path.filename().string();
    const std::string ext_low = to_lower_ascii(src_path.extension().string());

    if (norm == "orig" || ext_low != ".safetensors") {
        res.ok = true;
        res.output_path = src_path;
        res.output_filename = src_name;
        res.output_bytes = src_size;
        res.cache_hit = true;
        res.elapsed_sec = elapsed_sec();
        if (on_progress) {
            on_progress(100, "Original checkpoint ready");
        }
        return res;
    }

    const auto ftime = fs::last_write_time(src_path, ec);
    const int64_t mtime_ns =
        ec ? 0 : std::chrono::duration_cast<std::chrono::nanoseconds>(ftime.time_since_epoch()).count();

    const std::string out_name = output_filename_for(src_name, norm);
    const std::string cache_key =
        src_name + "|" + std::to_string(src_size) + "|" + std::to_string(mtime_ns) + "|" + norm + "|v1";
    const std::string full_hash = net::sha256_bytes(cache_key.data(), cache_key.size());
    const std::string sig = full_hash.size() >= 12 ? full_hash.substr(0, 12) : full_hash;

    const fs::path base_cache = cache_dir_override.empty() ? config::converted_sd_dir() : cache_dir_override;
    const fs::path cached_file = base_cache / (sig + "_" + out_name);

    auto path_mtx = get_path_mutex(cached_file);
    std::lock_guard<std::mutex> path_lock(*path_mtx);

    if (fs::is_regular_file(cached_file, ec)) {
        const uint64_t cached_size = fs::file_size(cached_file, ec);
        if (!ec && cached_size > 0) {
            res.ok = true;
            res.output_path = cached_file;
            res.output_filename = out_name;
            res.output_bytes = cached_size;
            res.cache_hit = true;
            res.elapsed_sec = elapsed_sec();
            if (on_progress) {
                on_progress(100, "Loaded converted checkpoint from cache");
            }
            return res;
        }
    }

    try {
        config::log_info("sd_convert", "Converting " + src_name + " -> " + norm + " (" + out_name + ")");
        if (on_progress) {
            on_progress(0, "Inspecting safetensors header...");
        }

        if (norm == "fp8") {
            convert_to_fp8_safetensors(src_path, cached_file, src_size, on_progress);
        } else {
            convert_to_gguf(src_path, cached_file, norm, src_size, on_progress);
        }

        const uint64_t out_size = fs::file_size(cached_file, ec);
        if (ec || out_size == 0) {
            throw std::runtime_error("Converted output file missing or empty after conversion");
        }

        res.ok = true;
        res.output_path = cached_file;
        res.output_filename = out_name;
        res.output_bytes = out_size;
        res.cache_hit = false;
        res.elapsed_sec = elapsed_sec();

        config::log_info("sd_convert",
                         "Converted " + src_name + " -> " + out_name + " (" + std::to_string(src_size) +
                             " -> " + std::to_string(out_size) + " bytes in " +
                             std::to_string(res.elapsed_sec) + "s)");
        if (on_progress) {
            on_progress(100, "Conversion complete");
        }
    } catch (const std::exception& ex) {
        res.ok = false;
        res.error = ex.what();
        res.elapsed_sec = elapsed_sec();
        config::log_error("sd_convert", "Conversion failed for " + src_name + ": " + res.error);
    }

    return res;
}

} // namespace minillama::sd_convert
