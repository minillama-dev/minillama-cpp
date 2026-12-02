#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr char kMagic[8] = {'M', 'L', 'L', 'M', 'P', 'A', 'C', 'K'};
constexpr uint32_t kFormatVersion = 1;
constexpr std::size_t kCopyBufferSize = 64 * 1024;

struct InputEntry {
    std::string rel_path;
    fs::path src_path;
    uint64_t file_size = 0;
};

fs::path path_from_utf8(std::string_view sv) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(sv.data()), sv.size()));
}

void write_u32_le(std::ostream& out, uint32_t value) {
    uint8_t buf[4] = {
        static_cast<uint8_t>(value & 0xFFu),
        static_cast<uint8_t>((value >> 8) & 0xFFu),
        static_cast<uint8_t>((value >> 16) & 0xFFu),
        static_cast<uint8_t>((value >> 24) & 0xFFu),
    };
    out.write(reinterpret_cast<const char*>(buf), sizeof(buf));
}

void write_u64_le(std::ostream& out, uint64_t value) {
    uint8_t buf[8] = {
        static_cast<uint8_t>(value & 0xFFu),
        static_cast<uint8_t>((value >> 8) & 0xFFu),
        static_cast<uint8_t>((value >> 16) & 0xFFu),
        static_cast<uint8_t>((value >> 24) & 0xFFu),
        static_cast<uint8_t>((value >> 32) & 0xFFu),
        static_cast<uint8_t>((value >> 40) & 0xFFu),
        static_cast<uint8_t>((value >> 48) & 0xFFu),
        static_cast<uint8_t>((value >> 56) & 0xFFu),
    };
    out.write(reinterpret_cast<const char*>(buf), sizeof(buf));
}

bool normalize_and_validate_rel_path(std::string_view raw, std::string& normalized, std::string& error) {
    if (raw.empty()) {
        error = "empty relative path";
        return false;
    }

    std::string s(raw);
    std::replace(s.begin(), s.end(), '\\', '/');

    while (s.size() >= 2 && s[0] == '.' && s[1] == '/') {
        s.erase(0, 2);
    }

    if (s.empty() || s.front() == '/' || s.back() == '/') {
        error = "relative path must not be empty or start/end with '/': " + std::string(raw);
        return false;
    }
    if (s.find(':') != std::string::npos || s.find('\0') != std::string::npos) {
        error = "relative path contains invalid character: " + std::string(raw);
        return false;
    }

    // Validate each path segment
    std::size_t pos = 0;
    std::string cleaned;
    while (pos < s.size()) {
        std::size_t slash = s.find('/', pos);
        std::string_view seg = (slash == std::string::npos)
            ? std::string_view(s).substr(pos)
            : std::string_view(s).substr(pos, slash - pos);

        if (seg.empty() || seg == "." || seg == "..") {
            error = "relative path contains forbidden segment ('', '.', or '..'): " + std::string(raw);
            return false;
        }
        if (!cleaned.empty()) {
            cleaned.push_back('/');
        }
        cleaned.append(seg);

        if (slash == std::string::npos) {
            break;
        }
        pos = slash + 1;
    }

    if (cleaned.size() > 0xFFFFu) {
        error = "relative path is too long: " + std::string(raw);
        return false;
    }

    normalized = std::move(cleaned);
    return true;
}

bool stream_file_exact(const fs::path& src, std::ostream& out, uint64_t expected_size, std::string& error) {
    std::ifstream in(src, std::ios::binary);
    if (!in) {
        error = "failed to open input file: " + src.string();
        return false;
    }

    std::vector<char> buffer(kCopyBufferSize);
    uint64_t total_copied = 0;

    while (in) {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        std::streamsize got = in.gcount();
        if (got > 0) {
            out.write(buffer.data(), got);
            if (!out) {
                error = "failed writing output while copying: " + src.string();
                return false;
            }
            total_copied += static_cast<uint64_t>(got);
        }
    }

    if (!in.eof()) {
        error = "read error while reading: " + src.string();
        return false;
    }
    if (total_copied != expected_size) {
        error = "file size changed during packing for: " + src.string();
        return false;
    }
    return true;
}

void print_usage(const char* argv0) {
    std::cerr << "Usage: " << argv0
              << " <stub.exe> <output-setup.exe> <rel_path=src_file> [<rel_path2=src_file2> ...]\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        print_usage(argc > 0 ? argv[0] : "packer.exe");
        return 1;
    }

    const fs::path stub_path = path_from_utf8(argv[1]);
    const fs::path output_path = path_from_utf8(argv[2]);

    std::error_code ec;
    if (!fs::exists(stub_path, ec) || !fs::is_regular_file(stub_path, ec)) {
        std::cerr << "Error: stub executable not found or not a regular file: "
                  << stub_path.string() << "\n";
        return 1;
    }

    const uint64_t stub_size = fs::file_size(stub_path, ec);
    if (ec || stub_size == 0) {
        std::cerr << "Error: failed to read stub size or stub is empty: "
                  << stub_path.string() << "\n";
        return 1;
    }

    if (fs::exists(output_path, ec) && fs::equivalent(stub_path, output_path, ec)) {
        std::cerr << "Error: output file must not be the same file as stub.exe\n";
        return 1;
    }

    std::vector<InputEntry> entries;
    entries.reserve(static_cast<std::size_t>(argc - 3));
    std::set<std::string> seen_paths;

    for (int i = 3; i < argc; ++i) {
        std::string_view arg(argv[i]);
        std::size_t eq = arg.find('=');
        if (eq == std::string_view::npos || eq == 0 || eq + 1 >= arg.size()) {
            std::cerr << "Error: invalid file mapping (expected rel_path=src_file): " << arg << "\n";
            return 1;
        }

        std::string_view raw_rel = arg.substr(0, eq);
        std::string_view raw_src = arg.substr(eq + 1);

        std::string rel_path;
        std::string err;
        if (!normalize_and_validate_rel_path(raw_rel, rel_path, err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }

        std::string lower_rel = rel_path;
        std::transform(lower_rel.begin(), lower_rel.end(), lower_rel.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (!seen_paths.insert(lower_rel).second) {
            std::cerr << "Error: duplicate relative path in archive: " << rel_path << "\n";
            return 1;
        }

        fs::path src_path = path_from_utf8(raw_src);
        if (!fs::exists(src_path, ec) || !fs::is_regular_file(src_path, ec)) {
            std::cerr << "Error: input file not found or not a regular file: "
                      << src_path.string() << "\n";
            return 1;
        }
        if (fs::exists(output_path, ec) && fs::equivalent(src_path, output_path, ec)) {
            std::cerr << "Error: output file must not overwrite input file: "
                      << src_path.string() << "\n";
            return 1;
        }

        uint64_t fsize = fs::file_size(src_path, ec);
        if (ec) {
            std::cerr << "Error: failed to get file size for: " << src_path.string() << "\n";
            return 1;
        }

        entries.push_back(InputEntry{std::move(rel_path), std::move(src_path), fsize});
    }

    if (entries.empty()) {
        std::cerr << "Error: at least one input file is required.\n";
        return 1;
    }

    if (output_path.has_parent_path()) {
        fs::create_directories(output_path.parent_path(), ec);
        if (ec) {
            std::cerr << "Error: failed to create output directory: "
                      << output_path.parent_path().string() << "\n";
            return 1;
        }
    }

    std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::cerr << "Error: failed to create output file: " << output_path.string() << "\n";
        return 1;
    }

    std::string err;
    if (!stream_file_exact(stub_path, out, stub_size, err)) {
        out.close();
        fs::remove(output_path, ec);
        std::cerr << "Error: " << err << "\n";
        return 1;
    }

    const uint64_t manifest_offset = stub_size;
    uint64_t total_payload_bytes = 0;

    for (const auto& entry : entries) {
        const uint32_t path_len = static_cast<uint32_t>(entry.rel_path.size());
        write_u32_le(out, path_len);
        out.write(entry.rel_path.data(), static_cast<std::streamsize>(path_len));
        write_u64_le(out, entry.file_size);
        if (!out) {
            out.close();
            fs::remove(output_path, ec);
            std::cerr << "Error: failed writing entry header for: " << entry.rel_path << "\n";
            return 1;
        }

        if (!stream_file_exact(entry.src_path, out, entry.file_size, err)) {
            out.close();
            fs::remove(output_path, ec);
            std::cerr << "Error: " << err << "\n";
            return 1;
        }

        total_payload_bytes += entry.file_size;
        std::cout << "  + " << entry.rel_path << " (" << entry.file_size << " bytes)\n";
    }

    // Write 24-byte MLLMPACK trailer:
    //   uint64 manifest_offset (8)
    //   uint32 file_count      (4)
    //   uint32 version = 1     (4)
    //   char   magic[8]        (8) = "MLLMPACK"
    write_u64_le(out, manifest_offset);
    write_u32_le(out, static_cast<uint32_t>(entries.size()));
    write_u32_le(out, kFormatVersion);
    out.write(kMagic, sizeof(kMagic));

    out.flush();
    if (!out) {
        out.close();
        fs::remove(output_path, ec);
        std::cerr << "Error: failed writing MLLMPACK trailer.\n";
        return 1;
    }

    const auto final_pos = out.tellp();
    out.close();

    std::cout << "Packed " << entries.size() << " files (" << total_payload_bytes
              << " payload bytes, manifest_offset=" << manifest_offset
              << ", total=" << static_cast<uint64_t>(final_pos)
              << " bytes) -> " << output_path.string() << "\n";
    return 0;
}
