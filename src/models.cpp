#include "minillama/models.hpp"
#include "minillama/config.hpp"
#include "minillama/net.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace minillama::models {

namespace {

std::string path_to_utf8(const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

fs::path utf8_to_path(const std::string& s) {
    std::u8string u8(reinterpret_cast<const char8_t*>(s.data()), s.size());
    return fs::path(u8);
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string to_upper_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

bool ends_with_ci(const std::string& s, const std::string& suffix) {
    if (suffix.size() > s.size()) {
        return false;
    }
    const size_t offset = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool starts_with_ci(const std::string& s, const std::string& prefix) {
    if (prefix.size() > s.size()) {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool is_mmproj_file(const fs::path& p) {
    const std::string name = to_lower_ascii(path_to_utf8(p.filename()));
    return ends_with_ci(name, ".mmproj.gguf") || name.find("mmproj") != std::string::npos;
}

// Parse "<base>-00001-of-00004" split GGUF stem pattern.
bool parse_split_stem(const std::string& stem,
                      std::string& base_out,
                      int& part_out,
                      int& total_out) {
    // Suffix is "-NNNNN-of-TTTTT" -> exact length 15
    constexpr size_t kSuffixLen = 15;
    if (stem.size() <= kSuffixLen) {
        return false;
    }
    const size_t pos = stem.size() - kSuffixLen;
    if (stem[pos] != '-' || stem[pos + 6] != '-' || stem[pos + 7] != 'o' ||
        stem[pos + 8] != 'f' || stem[pos + 9] != '-') {
        return false;
    }
    int part = 0;
    int total = 0;
    for (size_t i = 0; i < 5; ++i) {
        unsigned char c1 = static_cast<unsigned char>(stem[pos + 1 + i]);
        unsigned char c2 = static_cast<unsigned char>(stem[pos + 10 + i]);
        if (!std::isdigit(c1) || !std::isdigit(c2)) {
            return false;
        }
        part = part * 10 + (c1 - '0');
        total = total * 10 + (c2 - '0');
    }
    if (part <= 0 || total <= 0 || part > total) {
        return false;
    }
    base_out = stem.substr(0, pos);
    part_out = part;
    total_out = total;
    return !base_out.empty();
}

std::string file_type_to_quant(uint32_t ft) {
    switch (ft) {
        case 0:  return "F32";
        case 1:  return "F16";
        case 2:  return "Q4_0";
        case 3:  return "Q4_1";
        case 7:  return "Q8_0";
        case 8:  return "Q5_0";
        case 9:  return "Q5_1";
        case 10: return "Q2_K";
        case 11: return "Q3_K_S";
        case 12: return "Q3_K_M";
        case 13: return "Q3_K_L";
        case 14: return "Q4_K_S";
        case 15: return "Q4_K_M";
        case 16: return "Q5_K_S";
        case 17: return "Q5_K_M";
        case 18: return "Q6_K";
        case 19: return "IQ2_XXS";
        case 20: return "IQ2_XS";
        case 21: return "Q2_K_S";
        case 22: return "IQ3_XS";
        case 23: return "IQ3_XXS";
        case 24: return "IQ1_S";
        case 25: return "IQ4_NL";
        case 26: return "IQ3_S";
        case 27: return "IQ3_M";
        case 28: return "IQ2_S";
        case 29: return "IQ2_M";
        case 30: return "IQ4_XS";
        case 31: return "IQ1_M";
        case 32: return "BF16";
        case 36: return "TQ1_0";
        case 37: return "TQ2_0";
        case 38: return "MXFP4_MOE";
        default: return "";
    }
}

bool is_quant_boundary(char c) {
    return c == '-' || c == '.' || c == '_' || c == '/' || c == '\\' || c == ':' || c == ' ';
}

std::string parse_quant_from_filename(const std::string& filename) {
    const std::string upper = to_upper_ascii(filename);
    // Ordered longest / most specific first so Q4_K_M matches before Q4_K, BF16 before F16, etc.
    static constexpr const char* kQuants[] = {
        "MXFP4_MOE", "Q4_0_4_4", "Q4_0_4_8", "Q4_0_8_8",
        "IQ2_XXS", "IQ3_XXS", "Q2_K_XL", "Q3_K_XL", "Q4_K_XL", "Q5_K_XL", "Q6_K_XL", "Q8_K_XL",
        "F8_E4M3",
        "Q2_K_S", "Q3_K_S", "Q3_K_M", "Q3_K_L",
        "Q4_K_S", "Q4_K_M", "Q4_K_L",
        "Q5_K_S", "Q5_K_M", "Q5_K_L",
        "Q6_K_L",
        "IQ1_S", "IQ1_M", "IQ2_XS", "IQ2_S", "IQ2_M", "IQ3_XS", "IQ3_S", "IQ3_M", "IQ4_NL", "IQ4_XS",
        "TQ1_0", "TQ2_0", "MXFP4",
        "Q2_K", "Q3_K", "Q4_K", "Q5_K", "Q6_K", "Q8_K",
        "Q4_0", "Q4_1", "Q5_0", "Q5_1", "Q8_0",
        "BF16", "FP16", "F16", "FP32", "F32"
    };

    for (const char* q : kQuants) {
        const std::string tok(q);
        size_t pos = 0;
        while ((pos = upper.find(tok, pos)) != std::string::npos) {
            const bool left_ok = (pos == 0) || is_quant_boundary(upper[pos - 1]);
            const size_t after = pos + tok.size();
            const bool right_ok = (after == upper.size()) || is_quant_boundary(upper[after]);
            if (left_ok && right_ok) {
                if (tok == "FP16") return "F16";
                if (tok == "FP32") return "F32";
                return tok;
            }
            ++pos;
        }
    }
    return "";
}

std::string make_slug(std::string s) {
    s = trim(s);
    std::replace(s.begin(), s.end(), '\\', '/');
    if (ends_with_ci(s, ".gguf")) {
        s.resize(s.size() - 5);
    }
    std::string out;
    out.reserve(s.size());
    bool prev_dash = false;
    for (char c : s) {
        if (c == '/' || c == ':') {
            if (!prev_dash) {
                out.push_back('-');
                prev_dash = true;
            }
        } else {
            out.push_back(c);
            prev_dash = false;
        }
    }
    return out;
}

// Bounds-checked buffered binary GGUF v2/v3 reader (zero per-token seek syscalls).
class GgufReader {
public:
    explicit GgufReader(const fs::path& path)
        : in_(path, std::ios::binary), buf_(262144) {
        if (!in_.is_open()) {
            return;
        }
        in_.seekg(0, std::ios::end);
        const std::streampos end_pos = in_.tellg();
        if (end_pos < 0) {
            return;
        }
        file_size_ = static_cast<uint64_t>(end_pos);
        in_.seekg(0, std::ios::beg);
        ok_ = !in_.fail();
    }

    bool is_open() const { return ok_; }
    uint64_t file_size() const { return file_size_; }
    uint64_t remaining() const { return pos_ <= file_size_ ? (file_size_ - pos_) : 0; }

    bool read_bytes(void* dst, size_t n) {
        if (!ok_ || n > remaining()) {
            ok_ = false;
            return false;
        }
        if (n == 0) {
            return true;
        }
        auto* out = reinterpret_cast<uint8_t*>(dst);
        size_t left = n;
        while (left > 0) {
            if (buf_pos_ < buf_end_) {
                const size_t avail = buf_end_ - buf_pos_;
                const size_t take = std::min(avail, left);
                std::memcpy(out, buf_.data() + buf_pos_, take);
                buf_pos_ += take;
                out += take;
                left -= take;
                pos_ += take;
            } else if (left >= buf_.size()) {
                in_.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(left));
                if (!in_ || static_cast<size_t>(in_.gcount()) != left) {
                    ok_ = false;
                    return false;
                }
                pos_ += left;
                left = 0;
            } else {
                if (!refill()) {
                    ok_ = false;
                    return false;
                }
            }
        }
        return true;
    }

    bool skip_bytes(uint64_t n) {
        if (!ok_ || n > remaining()) {
            ok_ = false;
            return false;
        }
        if (n == 0) {
            return true;
        }
        const size_t avail = buf_end_ - buf_pos_;
        if (n <= avail) {
            buf_pos_ += static_cast<size_t>(n);
            pos_ += n;
            return true;
        }
        // Drain buffer and seek directly for large skips
        const uint64_t seek_delta = n - avail;
        buf_pos_ = buf_end_ = 0;
        if (seek_delta > static_cast<uint64_t>(std::numeric_limits<std::streamoff>::max())) {
            ok_ = false;
            return false;
        }
        in_.seekg(static_cast<std::streamoff>(seek_delta), std::ios::cur);
        if (in_.fail()) {
            ok_ = false;
            return false;
        }
        pos_ += n;
        return true;
    }

    bool read_u8(uint8_t& v) { return read_bytes(&v, 1); }
    bool read_i8(int8_t& v) { return read_bytes(&v, 1); }

    bool read_u16(uint16_t& v) {
        uint8_t b[2];
        if (!read_bytes(b, 2)) return false;
        v = static_cast<uint16_t>(b[0]) | (static_cast<uint16_t>(b[1]) << 8);
        return true;
    }

    bool read_i16(int16_t& v) {
        uint16_t u = 0;
        if (!read_u16(u)) return false;
        v = static_cast<int16_t>(u);
        return true;
    }

    bool read_u32(uint32_t& v) {
        uint8_t b[4];
        if (!read_bytes(b, 4)) return false;
        v = static_cast<uint32_t>(b[0]) |
            (static_cast<uint32_t>(b[1]) << 8) |
            (static_cast<uint32_t>(b[2]) << 16) |
            (static_cast<uint32_t>(b[3]) << 24);
        return true;
    }

    bool read_i32(int32_t& v) {
        uint32_t u = 0;
        if (!read_u32(u)) return false;
        v = static_cast<int32_t>(u);
        return true;
    }

    bool read_u64(uint64_t& v) {
        uint8_t b[8];
        if (!read_bytes(b, 8)) return false;
        v = static_cast<uint64_t>(b[0]) |
            (static_cast<uint64_t>(b[1]) << 8) |
            (static_cast<uint64_t>(b[2]) << 16) |
            (static_cast<uint64_t>(b[3]) << 24) |
            (static_cast<uint64_t>(b[4]) << 32) |
            (static_cast<uint64_t>(b[5]) << 40) |
            (static_cast<uint64_t>(b[6]) << 48) |
            (static_cast<uint64_t>(b[7]) << 56);
        return true;
    }

    bool read_i64(int64_t& v) {
        uint64_t u = 0;
        if (!read_u64(u)) return false;
        v = static_cast<int64_t>(u);
        return true;
    }

    bool read_string(std::string& out, uint64_t max_len = 4u * 1024u * 1024u) {
        uint64_t len = 0;
        if (!read_u64(len)) return false;
        if (len > remaining() || len > max_len) {
            ok_ = false;
            return false;
        }
        out.resize(static_cast<size_t>(len));
        if (len > 0 && !read_bytes(out.data(), static_cast<size_t>(len))) {
            return false;
        }
        return true;
    }

    static uint64_t scalar_size(uint32_t vtype) {
        switch (vtype) {
            case 0:  // UINT8
            case 1:  // INT8
            case 7:  // BOOL
                return 1;
            case 2:  // UINT16
            case 3:  // INT16
                return 2;
            case 4:  // UINT32
            case 5:  // INT32
            case 6:  // FLOAT32
                return 4;
            case 10: // UINT64
            case 11: // INT64
            case 12: // FLOAT64
                return 8;
            default:
                return 0;
        }
    }

    bool read_int_scalar(uint32_t vtype, int64_t& out) {
        switch (vtype) {
            case 0: { uint8_t v = 0;  if (!read_u8(v))  return false; out = static_cast<int64_t>(v); return true; }
            case 1: { int8_t v = 0;   if (!read_i8(v))  return false; out = static_cast<int64_t>(v); return true; }
            case 2: { uint16_t v = 0; if (!read_u16(v)) return false; out = static_cast<int64_t>(v); return true; }
            case 3: { int16_t v = 0;  if (!read_i16(v)) return false; out = static_cast<int64_t>(v); return true; }
            case 4: { uint32_t v = 0; if (!read_u32(v)) return false; out = static_cast<int64_t>(v); return true; }
            case 5: { int32_t v = 0;  if (!read_i32(v)) return false; out = static_cast<int64_t>(v); return true; }
            case 10: {
                uint64_t v = 0;
                if (!read_u64(v)) return false;
                out = (v > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                          ? std::numeric_limits<int64_t>::max()
                          : static_cast<int64_t>(v);
                return true;
            }
            case 11: { int64_t v = 0; if (!read_i64(v)) return false; out = v; return true; }
            default: return false;
        }
    }

    bool skip_value(uint32_t vtype, int depth = 0) {
        if (!ok_ || depth > 16) {
            ok_ = false;
            return false;
        }
        if (const uint64_t sz = scalar_size(vtype); sz > 0) {
            return skip_bytes(sz);
        }
        if (vtype == 8) { // STRING
            uint64_t len = 0;
            if (!read_u64(len)) return false;
            return skip_bytes(len);
        }
        if (vtype == 9) { // ARRAY
            uint32_t elem_type = 0;
            uint64_t count = 0;
            if (!read_u32(elem_type) || !read_u64(count)) return false;
            if (const uint64_t elem_sz = scalar_size(elem_type); elem_sz > 0) {
                if (count > remaining() / elem_sz) {
                    ok_ = false;
                    return false;
                }
                return skip_bytes(count * elem_sz);
            }
            if (elem_type == 8) {
                for (uint64_t i = 0; i < count; ++i) {
                    uint64_t slen = 0;
                    if (!read_u64(slen) || !skip_bytes(slen)) return false;
                }
                return true;
            }
            if (elem_type == 9) {
                for (uint64_t i = 0; i < count; ++i) {
                    if (!skip_value(9, depth + 1)) return false;
                }
                return true;
            }
            ok_ = false;
            return false;
        }
        ok_ = false;
        return false;
    }

private:
    bool refill() {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf_.size(), remaining()));
        if (want == 0) return false;
        in_.read(reinterpret_cast<char*>(buf_.data()), static_cast<std::streamsize>(want));
        const auto got = in_.gcount();
        if (got <= 0) return false;
        buf_pos_ = 0;
        buf_end_ = static_cast<size_t>(got);
        return true;
    }

    std::ifstream in_;
    std::vector<uint8_t> buf_;
    size_t buf_pos_ = 0;
    size_t buf_end_ = 0;
    uint64_t file_size_ = 0;
    uint64_t pos_ = 0;
    bool ok_ = false;
};

struct SplitGroup {
    fs::path parent_dir;
    std::string base_stem;
    int total_parts = 0;
    int best_part = std::numeric_limits<int>::max();
    fs::path primary_path;
    uint64_t total_size = 0;
    bool is_split = false;
};

bool is_path_within(const fs::path& child, const fs::path& root) {
    std::error_code ec1, ec2;
    fs::path norm_child = fs::weakly_canonical(child, ec1);
    fs::path norm_root = fs::weakly_canonical(root, ec2);
    if (ec1 || ec2) {
        norm_child = child.lexically_normal();
        norm_root = root.lexically_normal();
    }
#ifdef _WIN32
    const std::string c = to_lower_ascii(path_to_utf8(norm_child));
    std::string r = to_lower_ascii(path_to_utf8(norm_root));
#else
    const std::string c = path_to_utf8(norm_child);
    std::string r = path_to_utf8(norm_root);
#endif
    while (r.size() > 1 && (r.back() == '\\' || r.back() == '/')) {
        r.pop_back();
    }
    if (c.size() < r.size() || c.compare(0, r.size(), r) != 0) {
        return false;
    }
    if (c.size() == r.size()) {
        return true;
    }
    if (r == "/") {
        return true;
    }
    return c[r.size()] == '\\' || c[r.size()] == '/';
}

fs::path find_matching_mmproj(const fs::path& model_path,
                              const std::string& base_stem,
                              const fs::path& models_root,
                              const std::vector<fs::path>& all_mmprojs) {
    const fs::path parent = model_path.parent_path();
    const std::string exact_lower = to_lower_ascii(base_stem + ".mmproj.gguf");
    const std::string stem_lower = to_lower_ascii(base_stem);

    // 1. Exact "<base>.mmproj.gguf" in the same directory
    for (const auto& mm : all_mmprojs) {
        if (mm.parent_path() == parent) {
            if (to_lower_ascii(path_to_utf8(mm.filename())) == exact_lower) {
                return mm;
            }
        }
    }

    // 2. Same directory mmproj containing the model's base stem
    for (const auto& mm : all_mmprojs) {
        if (mm.parent_path() == parent) {
            const std::string fn = to_lower_ascii(path_to_utf8(mm.filename()));
            if (!stem_lower.empty() && fn.find(stem_lower) != std::string::npos) {
                return mm;
            }
        }
    }

    // 3. Model is inside its own subdirectory under models_dir(): pair any *mmproj*.gguf in that subdir
    std::error_code ec;
    const bool in_subdir = !fs::equivalent(parent, models_root, ec) && !ec;
    if (in_subdir) {
        for (const auto& mm : all_mmprojs) {
            if (mm.parent_path() == parent) {
                return mm;
            }
        }
    }

    return {};
}

// Persistent heap-allocated pull state so detached worker threads never touch a destroyed mutex at exit.
struct PullContext {
    std::mutex mu;
    PullState state;
};

PullContext& pull_ctx() {
    static auto* ctx = new PullContext();
    return *ctx;
}

std::string format_bytes(uint64_t n) {
    std::ostringstream oss;
    oss << std::fixed;
    if (n >= (1ULL << 30)) {
        oss << std::setprecision(2) << (static_cast<double>(n) / static_cast<double>(1ULL << 30)) << " GB";
    } else if (n >= (1ULL << 20)) {
        oss << std::setprecision(1) << (static_cast<double>(n) / static_cast<double>(1ULL << 20)) << " MB";
    } else if (n >= (1ULL << 10)) {
        oss << std::setprecision(0) << (static_cast<double>(n) / static_cast<double>(1ULL << 10)) << " KB";
    } else {
        oss << n << " B";
    }
    return oss.str();
}

std::string sanitize_filename(std::string name) {
    // Take basename after '/' or '\'
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) {
        name = name.substr(slash + 1);
    }
    // Strip URL query or fragment
    const size_t q = name.find_first_of("?#");
    if (q != std::string::npos) {
        name = name.substr(0, q);
    }
    // Replace Windows-forbidden characters
    for (char& c : name) {
        if (c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*' ||
            static_cast<unsigned char>(c) < 32) {
            c = '_';
        }
    }
    return trim(name);
}

std::string encode_url_path(const std::string& path) {
    std::string out;
    size_t start = 0;
    while (start < path.size()) {
        const size_t slash = path.find('/', start);
        const std::string seg = (slash == std::string::npos)
                                    ? path.substr(start)
                                    : path.substr(start, slash - start);
        if (!out.empty()) {
            out.push_back('/');
        }
        out += net::url_encode(seg);
        if (slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    return out;
}

struct ParsedPullSpec {
    bool is_hf_repo_quant = false;
    std::string hf_repo;       // owner/repo
    std::string hf_quant_hint; // e.g. Q4_K_M if not explicit .gguf
    std::string url;
    std::string filename;
};

bool parse_pull_spec(const std::string& raw_spec, ParsedPullSpec& out, std::string& err) {
    const std::string spec = trim(raw_spec);
    if (spec.empty()) {
        err = "Pull spec must not be empty";
        return false;
    }

    // 1. Direct URL (including https://huggingface.co/.../blob/...)
    if (starts_with_ci(spec, "https://") || starts_with_ci(spec, "http://")) {
        std::string url = spec;
        const std::string lower = to_lower_ascii(url);
        if (lower.find("huggingface.co/") != std::string::npos || lower.find("hf.co/") != std::string::npos) {
            const size_t blob_pos = url.find("/blob/");
            if (blob_pos != std::string::npos) {
                url.replace(blob_pos, 6, "/resolve/");
            }
        }
        std::string fn = sanitize_filename(url);
        if (fn.empty() || !ends_with_ci(fn, ".gguf")) {
            err = "URL must point to a .gguf file";
            return false;
        }
        out.url = url;
        out.filename = fn;
        return true;
    }

    // 2. hf:owner/repo:file.gguf  (or hf:owner/repo:QUANT, hf.co/owner/repo:file.gguf, owner/repo:file.gguf)
    std::string body = spec;
    if (starts_with_ci(body, "hf:")) {
        body = body.substr(3);
    } else if (starts_with_ci(body, "hf.co/")) {
        body = body.substr(6);
    } else if (starts_with_ci(body, "huggingface.co/")) {
        body = body.substr(15);
    }

    const size_t colon = body.find(':');
    if (colon == std::string::npos) {
        err = "Invalid spec format. Expected 'hf:owner/repo:file.gguf' or an https://...gguf URL";
        return false;
    }

    const std::string repo = trim(body.substr(0, colon));
    const std::string target = trim(body.substr(colon + 1));

    const size_t slash = repo.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= repo.size() ||
        repo.find('/', slash + 1) != std::string::npos || target.empty()) {
        err = "Invalid HuggingFace spec. Expected 'hf:owner/repo:file.gguf'";
        return false;
    }

    if (ends_with_ci(target, ".gguf")) {
        out.url = "https://huggingface.co/" + repo + "/resolve/main/" + encode_url_path(target);
        out.filename = sanitize_filename(target);
        if (out.filename.empty()) {
            err = "Invalid GGUF filename in spec";
            return false;
        }
        return true;
    }

    // Quant tag shorthand, e.g. hf:owner/repo:Q4_K_M -> resolve via HF API in worker
    out.is_hf_repo_quant = true;
    out.hf_repo = repo;
    out.hf_quant_hint = target;
    out.filename = sanitize_filename(repo + "-" + target + ".gguf");
    return true;
}

} // namespace

bool parse_gguf_metadata(const fs::path& path, ModelInfo& out) {
    GgufReader r(path);
    if (!r.is_open()) {
        return false;
    }

    char magic[4] = {};
    if (!r.read_bytes(magic, 4) || std::memcmp(magic, "GGUF", 4) != 0) {
        return false;
    }

    uint32_t version = 0;
    uint64_t n_tensors = 0;
    uint64_t n_kv = 0;
    if (!r.read_u32(version) || (version != 2 && version != 3)) {
        return false;
    }
    if (!r.read_u64(n_tensors) || !r.read_u64(n_kv)) {
        return false;
    }
    (void)n_tensors;

    std::string arch;
    bool has_file_type = false;
    uint32_t file_type = 0;
    std::unordered_map<std::string, int64_t> int_fields;

    for (uint64_t i = 0; i < n_kv; ++i) {
        std::string key;
        if (!r.read_string(key, 1024u * 1024u)) {
            return false;
        }
        uint32_t vtype = 0;
        if (!r.read_u32(vtype)) {
            return false;
        }

        if (key == "general.architecture" && vtype == 8) {
            if (!r.read_string(arch, 65536u)) {
                return false;
            }
        } else if (key == "general.file_type") {
            int64_t v = 0;
            if (r.read_int_scalar(vtype, v)) {
                if (v >= 0) {
                    file_type = static_cast<uint32_t>(v);
                    has_file_type = true;
                }
            } else {
                if (!r.skip_value(vtype)) {
                    return false;
                }
            }
        } else if (ends_with_ci(key, ".context_length") || ends_with_ci(key, ".block_count")) {
            int64_t v = 0;
            if (r.read_int_scalar(vtype, v)) {
                int_fields[key] = v;
            } else {
                if (!r.skip_value(vtype)) {
                    return false;
                }
            }
        } else {
            // Once all four needed header fields are collected, stop before scanning huge
            // tokenizer arrays (e.g. 250k+ strings in tokenizer.ggml.tokens).
            if (!arch.empty() && has_file_type &&
                int_fields.count(arch + ".context_length") &&
                int_fields.count(arch + ".block_count")) {
                break;
            }
            if (!r.skip_value(vtype)) {
                return false;
            }
        }
    }

    if (out.path.empty()) {
        out.path = path;
    }
    if (out.size_bytes == 0) {
        out.size_bytes = r.file_size();
    }
    if (!arch.empty()) {
        out.arch = arch;
    }

    auto lookup_int = [&](const std::string& suffix) -> int {
        if (!arch.empty()) {
            auto it = int_fields.find(arch + suffix);
            if (it != int_fields.end() && it->second > 0) {
                return static_cast<int>(std::min<int64_t>(
                    it->second, std::numeric_limits<int>::max()));
            }
        }
        for (const auto& [k, val] : int_fields) {
            if (ends_with_ci(k, suffix) && val > 0) {
                return static_cast<int>(std::min<int64_t>(
                    val, std::numeric_limits<int>::max()));
            }
        }
        return 0;
    };

    const int ctx = lookup_int(".context_length");
    if (ctx > 0) {
        out.context_length = ctx;
    }
    const int layers = lookup_int(".block_count");
    if (layers > 0) {
        out.layer_count = layers;
    }

    if (has_file_type) {
        const std::string q = file_type_to_quant(file_type);
        if (!q.empty()) {
            out.quant = q;
        }
    }
    if (out.quant.empty()) {
        out.quant = parse_quant_from_filename(path_to_utf8(path.filename()));
    }

    return true;
}

std::vector<ModelInfo> list_models() {
    std::vector<ModelInfo> result;
    const fs::path root = config::models_dir();
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        return result;
    }

    std::vector<fs::path> mmproj_files;
    std::vector<fs::path> gguf_files;

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    fs::recursive_directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        std::error_code st_ec;
        if (!it->is_regular_file(st_ec) || st_ec) {
            continue;
        }
        const fs::path p = it->path();
        if (!ends_with_ci(path_to_utf8(p.extension()), ".gguf")) {
            continue;
        }
        if (is_mmproj_file(p)) {
            mmproj_files.push_back(p);
        } else {
            gguf_files.push_back(p);
        }
    }

    std::sort(mmproj_files.begin(), mmproj_files.end());
    std::sort(gguf_files.begin(), gguf_files.end());

    // Group split GGUF shards so multi-part models appear once with total size.
    std::map<std::string, SplitGroup> grouped;
    std::vector<SplitGroup> standalone;

    for (const auto& p : gguf_files) {
        std::error_code sz_ec;
        const uint64_t fsize = fs::file_size(p, sz_ec);
        const uint64_t safe_size = sz_ec ? 0 : fsize;
        const std::string stem = path_to_utf8(p.stem());

        std::string base;
        int part = 0;
        int total = 0;
        if (parse_split_stem(stem, base, part, total)) {
            const std::string key = to_lower_ascii(path_to_utf8(p.parent_path())) + "|" +
                                    to_lower_ascii(base) + "|" + std::to_string(total);
            auto& g = grouped[key];
            if (g.primary_path.empty()) {
                g.parent_dir = p.parent_path();
                g.base_stem = base;
                g.total_parts = total;
                g.is_split = true;
            }
            g.total_size += safe_size;
            if (part < g.best_part) {
                g.best_part = part;
                g.primary_path = p;
            }
        } else {
            SplitGroup g;
            g.parent_dir = p.parent_path();
            g.base_stem = stem;
            g.primary_path = p;
            g.total_size = safe_size;
            g.is_split = false;
            standalone.push_back(std::move(g));
        }
    }

    std::vector<SplitGroup> entries;
    entries.reserve(standalone.size() + grouped.size());
    for (auto& g : standalone) {
        entries.push_back(std::move(g));
    }
    for (auto& kv : grouped) {
        entries.push_back(std::move(kv.second));
    }

    // Count duplicate base stems to disambiguate models stored in subdirectories.
    std::unordered_map<std::string, int> stem_counts;
    for (const auto& g : entries) {
        ++stem_counts[to_lower_ascii(g.base_stem)];
    }

    for (const auto& g : entries) {
        ModelInfo info;
        info.path = g.primary_path;
        info.size_bytes = g.total_size;
        info.is_split = g.is_split;

        if (stem_counts[to_lower_ascii(g.base_stem)] > 1) {
            std::error_code rel_ec;
            fs::path rel = fs::relative(g.parent_dir, root, rel_ec);
            if (!rel_ec && !rel.empty() && rel != ".") {
                std::string rel_s = path_to_utf8(rel);
                std::replace(rel_s.begin(), rel_s.end(), '\\', '/');
                info.name = rel_s + "/" + g.base_stem;
            } else {
                info.name = g.base_stem;
            }
        } else {
            info.name = g.base_stem;
        }

        const fs::path mm = find_matching_mmproj(g.primary_path, g.base_stem, root, mmproj_files);
        if (!mm.empty()) {
            std::error_code mm_ec;
            const uint64_t mm_sz = fs::file_size(mm, mm_ec);
            info.mmproj = mm;
            info.mmproj_size_bytes = mm_ec ? 0 : mm_sz;
            info.vision = true;
        }

        parse_gguf_metadata(g.primary_path, info);
        if (info.quant.empty()) {
            info.quant = parse_quant_from_filename(g.base_stem);
        }

        result.push_back(std::move(info));
    }

    std::sort(result.begin(), result.end(), [](const ModelInfo& a, const ModelInfo& b) {
        return to_lower_ascii(a.name) < to_lower_ascii(b.name);
    });

    return result;
}

std::optional<ModelInfo> find_model(const std::string& name_or_path) {
    const std::string query = trim(name_or_path);
    if (query.empty()) {
        return std::nullopt;
    }

    const auto all = list_models();

    // Direct filesystem path check
    const fs::path direct = utf8_to_path(query);
    std::error_code ec;
    if (fs::exists(direct, ec) && fs::is_regular_file(direct, ec)) {
        for (const auto& m : all) {
            std::error_code eq_ec;
            if (fs::equivalent(m.path, direct, eq_ec) && !eq_ec) {
                return m;
            }
        }
        ModelInfo info;
        info.path = direct;
        const std::string stem = path_to_utf8(direct.stem());
        std::string base;
        int part = 0;
        int total = 0;
        if (parse_split_stem(stem, base, part, total)) {
            info.name = base;
            info.is_split = true;
        } else {
            info.name = stem;
        }
        std::error_code sz_ec;
        info.size_bytes = fs::file_size(direct, sz_ec);
        if (sz_ec) info.size_bytes = 0;

        const fs::path sibling_mm = direct.parent_path() / utf8_to_path(info.name + ".mmproj.gguf");
        if (fs::exists(sibling_mm, ec) && fs::is_regular_file(sibling_mm, ec)) {
            info.mmproj = sibling_mm;
            info.mmproj_size_bytes = fs::file_size(sibling_mm, ec);
            info.vision = true;
        }
        parse_gguf_metadata(direct, info);
        if (info.quant.empty()) {
            info.quant = parse_quant_from_filename(info.name);
        }
        return info;
    }

    const std::string q_lower = to_lower_ascii(query);
    const std::string q_slug = to_lower_ascii(make_slug(query));

    // 1. Exact match on name, filename, or stem
    for (const auto& m : all) {
        if (to_lower_ascii(m.name) == q_lower ||
            to_lower_ascii(path_to_utf8(m.path.filename())) == q_lower ||
            to_lower_ascii(path_to_utf8(m.path.stem())) == q_lower ||
            to_lower_ascii(make_slug(m.name)) == q_slug) {
            return m;
        }
    }

    // 2. Unique prefix match
    std::vector<ModelInfo> prefix_hits;
    for (const auto& m : all) {
        if (starts_with_ci(m.name, query) || starts_with_ci(make_slug(m.name), q_slug)) {
            prefix_hits.push_back(m);
        }
    }
    if (prefix_hits.size() == 1) {
        return prefix_hits.front();
    }

    // 3. Unique substring match
    std::vector<ModelInfo> sub_hits;
    for (const auto& m : all) {
        if (to_lower_ascii(m.name).find(q_lower) != std::string::npos) {
            sub_hits.push_back(m);
        }
    }
    if (sub_hits.size() == 1) {
        return sub_hits.front();
    }

    return std::nullopt;
}

bool delete_model(const std::string& name, std::string* error_out) {
    auto found = find_model(name);
    if (!found.has_value()) {
        if (error_out) *error_out = "Model not found: " + name;
        return false;
    }

    const fs::path root = config::models_dir();
    if (!is_path_within(found->path, root)) {
        if (error_out) *error_out = "Refusing to delete model outside models directory";
        return false;
    }

    std::error_code ec;
    if (found->is_split) {
        std::string base;
        int part = 0;
        int total = 0;
        const std::string stem = path_to_utf8(found->path.stem());
        if (parse_split_stem(stem, base, part, total)) {
            const fs::path parent = found->path.parent_path();
            for (const auto& entry : fs::directory_iterator(parent, ec)) {
                if (ec) break;
                if (!entry.is_regular_file(ec)) continue;
                const fs::path p = entry.path();
                if (!ends_with_ci(path_to_utf8(p.extension()), ".gguf")) continue;
                std::string eb;
                int ep = 0;
                int et = 0;
                if (parse_split_stem(path_to_utf8(p.stem()), eb, ep, et) &&
                    to_lower_ascii(eb) == to_lower_ascii(base) && et == total) {
                    std::error_code rm_ec;
                    fs::remove(p, rm_ec);
                    if (rm_ec) {
                        if (error_out) {
                            *error_out = "Failed to remove shard " + path_to_utf8(p.filename()) + ": " + rm_ec.message();
                        }
                        return false;
                    }
                }
            }
        }
    } else {
        fs::remove(found->path, ec);
        if (ec) {
            if (error_out) *error_out = "Failed to delete model file: " + ec.message();
            return false;
        }
    }

    if (!found->mmproj.empty() && is_path_within(found->mmproj, root)) {
        std::error_code mm_ec;
        if (fs::exists(found->mmproj, mm_ec)) {
            // Only remove mmproj if no other remaining model in the same folder references it.
            bool still_used = false;
            for (const auto& other : list_models()) {
                if (!other.mmproj.empty()) {
                    std::error_code eq_ec;
                    if (fs::equivalent(other.mmproj, found->mmproj, eq_ec) && !eq_ec) {
                        still_used = true;
                        break;
                    }
                }
            }
            if (!still_used) {
                fs::remove(found->mmproj, mm_ec);
            }
        }
    }

    // Clean up empty model subdirectory if it is strictly inside models_dir()
    const fs::path parent = found->path.parent_path();
    std::error_code eq_ec;
    if (!fs::equivalent(parent, root, eq_ec) && !eq_ec && is_path_within(parent, root)) {
        std::error_code emp_ec;
        if (fs::is_empty(parent, emp_ec) && !emp_ec) {
            fs::remove(parent, emp_ec);
        }
    }

    config::log_info("models", "Deleted model: " + found->name);
    return true;
}

json model_to_json(const ModelInfo& m) {
    const double size_gb = std::round((static_cast<double>(m.size_bytes) /
                                       (1024.0 * 1024.0 * 1024.0)) * 100.0) / 100.0;
    const std::string low_arch = to_lower_ascii(m.arch);
    const std::string low_name = to_lower_ascii(m.name);
    const bool is_moe = (low_arch.find("moe") != std::string::npos) ||
                        (low_arch.find("exp") != std::string::npos) ||
                        (low_name.find("-a3b") != std::string::npos) ||
                        (low_name.find("-moe") != std::string::npos);
    return json{
        {"name", m.name},
        {"path", path_to_utf8(m.path)},
        {"mmproj", m.mmproj.empty() ? std::string("") : path_to_utf8(m.mmproj)},
        {"has_mmproj", !m.mmproj.empty()},
        {"size", m.size_bytes},
        {"size_bytes", m.size_bytes},
        {"size_gb", size_gb},
        {"mmproj_size_bytes", m.mmproj_size_bytes},
        {"arch", m.arch},
        {"quant", m.quant},
        {"max_ctx", m.context_length},
        {"context_length", m.context_length},
        {"layer_count", m.layer_count},
        {"is_moe", is_moe},
        {"is_split", m.is_split},
        {"vision", m.vision}
    };
}

json list_models_json() {
    json arr = json::array();
    for (const auto& m : list_models()) {
        arr.push_back(model_to_json(m));
    }
    return arr;
}

bool start_pull(const std::string& spec, const std::string& hf_token, std::string* error_out) {
    ParsedPullSpec parsed;
    std::string parse_err;
    if (!parse_pull_spec(spec, parsed, parse_err)) {
        if (error_out) *error_out = parse_err;
        return false;
    }

    std::string token = trim(hf_token);
    if (token.empty()) {
        token = trim(config::get_string(config::load_config(), "hf_token", ""));
    }

    auto& ctx = pull_ctx();
    {
        std::lock_guard<std::mutex> lock(ctx.mu);
        if (ctx.state.state == "running") {
            if (error_out) *error_out = "A model download is already in progress";
            return false;
        }
        ctx.state = PullState{};
        ctx.state.state = "running";
        ctx.state.spec = trim(spec);
        ctx.state.filename = parsed.filename;
        ctx.state.progress = 0;
        ctx.state.downloaded = 0;
        ctx.state.total = 0;
        ctx.state.message = parsed.is_hf_repo_quant
                                ? ("Resolving " + parsed.hf_repo + " (" + parsed.hf_quant_hint + ")...")
                                : ("Downloading " + parsed.filename + "...");
        ctx.state.error.clear();
    }

    std::thread([parsed, token]() {
        auto& pctx = pull_ctx();

        auto set_error = [&](const std::string& msg) {
            config::log_error("models", "Pull failed: " + msg);
            std::lock_guard<std::mutex> lock(pctx.mu);
            pctx.state.state = "error";
            pctx.state.error = msg;
            pctx.state.message = "Pull failed: " + msg;
        };

        std::map<std::string, std::string> headers;
        headers["User-Agent"] = std::string("MiniLlama/") + config::kVersion;
        if (!token.empty()) {
            headers["Authorization"] = "Bearer " + token;
        }

        std::string download_url = parsed.url;
        std::string filename = parsed.filename;

        // If user passed hf:owner/repo:Q4_K_M, resolve matching .gguf via HF tree API
        if (parsed.is_hf_repo_quant) {
            const std::string api_url =
                "https://huggingface.co/api/models/" + parsed.hf_repo + "/tree/main?recursive=true";
            auto resp = net::http_get(api_url, headers, 30000);
            if (!resp.ok()) {
                set_error("Failed to query HuggingFace repo " + parsed.hf_repo +
                          " (HTTP " + std::to_string(resp.status) +
                          (resp.error.empty() ? "" : (": " + resp.error)) + ")");
                return;
            }
            std::string matched_path;
            try {
                auto tree = json::parse(resp.body);
                if (tree.is_array()) {
                    const std::string hint_upper = to_upper_ascii(parsed.hf_quant_hint);
                    std::string first_gguf;
                    for (const auto& item : tree) {
                        if (!item.is_object()) continue;
                        const std::string item_path = item.value("path", "");
                        if (!ends_with_ci(item_path, ".gguf")) continue;
                        if (to_lower_ascii(item_path).find("mmproj") != std::string::npos) continue;
                        if (first_gguf.empty()) first_gguf = item_path;
                        if (to_upper_ascii(item_path).find(hint_upper) != std::string::npos) {
                            matched_path = item_path;
                            break;
                        }
                    }
                    if (matched_path.empty() && parsed.hf_quant_hint.empty()) {
                        matched_path = first_gguf;
                    }
                }
            } catch (const std::exception& e) {
                set_error(std::string("Invalid HuggingFace API JSON: ") + e.what());
                return;
            }

            if (matched_path.empty()) {
                set_error("No GGUF matching '" + parsed.hf_quant_hint + "' found in " + parsed.hf_repo);
                return;
            }

            download_url = "https://huggingface.co/" + parsed.hf_repo + "/resolve/main/" +
                           encode_url_path(matched_path);
            filename = sanitize_filename(matched_path);
            {
                std::lock_guard<std::mutex> lock(pctx.mu);
                pctx.state.filename = filename;
                pctx.state.message = "Downloading " + filename + "...";
            }
        }

        std::error_code dir_ec;
        const fs::path dest_dir = config::models_dir();
        fs::create_directories(dest_dir, dir_ec);
        if (dir_ec) {
            set_error("Failed to create models directory: " + dir_ec.message());
            return;
        }

        const fs::path dest_path = dest_dir / utf8_to_path(filename);
        config::log_info("models", "Pulling " + download_url + " -> " + path_to_utf8(dest_path));

        std::string dl_error;
        const bool ok = net::download_file(
            download_url,
            dest_path,
            headers,
            [&pctx, filename](uint64_t downloaded, uint64_t total, const std::string& status) {
                int pct = 0;
                if (total > 0) {
                    pct = static_cast<int>(std::min<uint64_t>(100, (downloaded * 100ULL) / total));
                }
                std::string msg = status;
                if (msg.empty()) {
                    if (total > 0) {
                        msg = "Downloading " + filename + " (" + format_bytes(downloaded) +
                              " / " + format_bytes(total) + ")";
                    } else {
                        msg = "Downloading " + filename + " (" + format_bytes(downloaded) + ")";
                    }
                }
                std::lock_guard<std::mutex> lock(pctx.mu);
                pctx.state.downloaded = downloaded;
                pctx.state.total = total;
                pctx.state.progress = pct;
                pctx.state.message = msg;
            },
            &dl_error);

        if (!ok) {
            set_error(dl_error.empty() ? "Download failed" : dl_error);
            return;
        }

        config::log_info("models", "Finished pull: " + filename);
        {
            std::lock_guard<std::mutex> lock(pctx.mu);
            pctx.state.state = "done";
            pctx.state.progress = 100;
            if (pctx.state.total > 0) {
                pctx.state.downloaded = pctx.state.total;
            }
            pctx.state.message = "Downloaded " + filename;
            pctx.state.error.clear();
        }
    }).detach();

    return true;
}

PullState get_pull_state() {
    auto& ctx = pull_ctx();
    std::lock_guard<std::mutex> lock(ctx.mu);
    return ctx.state;
}

json get_pull_state_json() {
    const PullState s = get_pull_state();
    return json{
        {"state", s.state},
        {"spec", s.spec},
        {"filename", s.filename},
        {"progress", s.progress},
        {"downloaded", s.downloaded},
        {"total", s.total},
        {"message", s.message},
        {"error", s.error}
    };
}

} // namespace minillama::models
