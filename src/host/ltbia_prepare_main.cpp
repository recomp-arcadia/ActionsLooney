#include "disc_image.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr const char* kExpectedBootElf = "SLES_517.94";

std::string to_lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string trim(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return std::string(sv);
}

uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

// Self-contained SHA-256 implementation (no external crypto dependency)
std::string compute_sha256(const std::vector<uint8_t>& data) {
    static constexpr uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
    };
    auto rotr = [](uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); };

    uint32_t h[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
    };

    std::vector<uint8_t> padded = data;
    const uint64_t bit_len = static_cast<uint64_t>(data.size()) * 8ULL;
    padded.push_back(0x80);
    while ((padded.size() % 64) != 56) {
        padded.push_back(0x00);
    }
    for (int i = 7; i >= 0; --i) {
        padded.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFF));
    }

    for (size_t chunk = 0; chunk < padded.size(); chunk += 64) {
        uint32_t w[64] = {};
        for (int i = 0; i < 16; ++i) {
            const size_t idx = chunk + static_cast<size_t>(i) * 4;
            w[i] = (static_cast<uint32_t>(padded[idx]) << 24) |
                   (static_cast<uint32_t>(padded[idx + 1]) << 16) |
                   (static_cast<uint32_t>(padded[idx + 2]) << 8) |
                   static_cast<uint32_t>(padded[idx + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];

        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = hh + S1 + ch + k[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;

            hh = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }

        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (uint32_t val : h) {
        oss << std::setw(8) << val;
    }
    return oss.str();
}

bool parse_boot2_target(const std::string& system_cnf, std::string& out_boot_target) {
    std::istringstream iss(system_cnf);
    std::string line;
    while (std::getline(iss, line)) {
        const std::string lower = to_lower(line);
        const size_t pos = lower.find("boot2");
        if (pos == std::string::npos) continue;
        const size_t eq = line.find('=', pos);
        if (eq == std::string::npos) continue;
        std::string val = trim(line.substr(eq + 1));
        // Strip cdrom0:\ or cdrom0:/ and ;1
        const size_t slash = val.find_last_of("\\/");
        if (slash != std::string::npos) {
            val = val.substr(slash + 1);
        }
        const size_t semi = val.find(';');
        if (semi != std::string::npos) {
            val = val.substr(0, semi);
        }
        out_boot_target = trim(val);
        return !out_boot_target.empty();
    }
    return false;
}

bool validate_ps2_elf(const std::vector<uint8_t>& elf, uint32_t& out_entry, uint16_t& out_phnum, std::string& err) {
    if (elf.size() < 52) {
        err = "ELF file smaller than 52-byte ELF32 header.";
        return false;
    }
    if (elf[0] != 0x7F || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F') {
        err = "Invalid ELF magic.";
        return false;
    }
    if (elf[4] != 1) { // ELFCLASS32
        err = "Not a 32-bit ELF (ELFCLASS32 expected).";
        return false;
    }
    if (elf[5] != 1) { // ELFDATA2LSB
        err = "Not a little-endian ELF (ELFDATA2LSB expected).";
        return false;
    }
    const uint16_t e_type = read_le16(elf.data() + 16);
    const uint16_t e_machine = read_le16(elf.data() + 18);
    out_entry = read_le32(elf.data() + 24);
    out_phnum = read_le16(elf.data() + 44);

    if (e_type != 2) { // ET_EXEC
        err = "ELF is not ET_EXEC.";
        return false;
    }
    if (e_machine != 8) { // EM_MIPS
        err = "ELF machine is not EM_MIPS (8).";
        return false;
    }
    if (out_entry == 0 || out_phnum == 0) {
        err = "ELF has zero entry point or zero program headers.";
        return false;
    }
    return true;
}

std::filesystem::path sanitize_relative_path(const std::filesystem::path& base, const std::string& iso_rel) {
    std::filesystem::path result = base;
    std::istringstream iss(iso_rel);
    std::string part;
    while (std::getline(iss, part, '/')) {
        if (part.empty() || part == "." || part == "..") {
            continue;
        }
        result /= part;
    }
    return result;
}

void print_usage() {
    std::cout << "Usage: ltbia_prepare --input <path.iso|.chd> [--out <dir>] [--extract-elf-only] [--verify-only]\n";
}

} // namespace

int main(int argc, char** argv) {
    std::filesystem::path input_path;
    std::filesystem::path out_dir;
    bool extract_elf_only = false;
    bool verify_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        } else if (arg == "--input" && i + 1 < argc) {
            input_path = argv[++i];
        } else if (arg == "--out" && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (arg == "--extract-elf-only") {
            extract_elf_only = true;
        } else if (arg == "--verify-only") {
            verify_only = true;
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            print_usage();
            return 2;
        }
    }

    if (input_path.empty() || (!verify_only && out_dir.empty())) {
        print_usage();
        return 2;
    }

    ltbia::DiscImage disc;
    std::string err;
    if (!disc.open(input_path, err)) {
        std::cerr << "Error opening disc image: " << err << "\n";
        return 1;
    }

    std::vector<ltbia::IsoEntry> entries;
    if (!disc.list_entries(entries, err)) {
        std::cerr << "Error reading ISO9660 directory tree: " << err << "\n";
        return 1;
    }

    const auto cnf_entry = ltbia::DiscImage::find_entry(entries, "SYSTEM.CNF");
    if (!cnf_entry) {
        std::cerr << "SYSTEM.CNF not found in disc image.\n";
        return 1;
    }

    std::vector<uint8_t> cnf_bytes;
    if (!disc.read_file(*cnf_entry, cnf_bytes, err)) {
        std::cerr << "Failed to read SYSTEM.CNF: " << err << "\n";
        return 1;
    }

    std::string boot_target;
    const std::string cnf_text(cnf_bytes.begin(), cnf_bytes.end());
    if (!parse_boot2_target(cnf_text, boot_target)) {
        std::cerr << "BOOT2 entry missing in SYSTEM.CNF.\n";
        return 1;
    }

    if (to_lower(boot_target) != to_lower(kExpectedBootElf)) {
        std::cerr << "Unexpected BOOT2 target '" << boot_target
                  << "' (expected '" << kExpectedBootElf << "').\n";
        return 1;
    }

    const auto elf_entry = ltbia::DiscImage::find_entry(entries, kExpectedBootElf);
    if (!elf_entry) {
        std::cerr << "Boot ELF '" << kExpectedBootElf << "' not found in disc image.\n";
        return 1;
    }

    std::vector<uint8_t> elf_bytes;
    if (!disc.read_file(*elf_entry, elf_bytes, err)) {
        std::cerr << "Failed to read " << kExpectedBootElf << ": " << err << "\n";
        return 1;
    }

    uint32_t e_entry = 0;
    uint16_t e_phnum = 0;
    if (!validate_ps2_elf(elf_bytes, e_entry, e_phnum, err)) {
        std::cerr << "ELF validation failed: " << err << "\n";
        return 1;
    }

    const std::string sha256 = compute_sha256(elf_bytes);
    std::cout << "Verified: SLES-51794 (" << kExpectedBootElf << ")\n"
              << "  ELF size:    " << elf_bytes.size() << " bytes\n"
              << "  Entry point: 0x" << std::hex << e_entry << std::dec << "\n"
              << "  PHDR count:  " << e_phnum << "\n"
              << "  SHA-256:     " << sha256 << "\n";

    if (verify_only) {
        return 0;
    }

    if (extract_elf_only) {
        if (!disc.extract_file(*cnf_entry, out_dir / "SYSTEM.CNF", err) ||
            !disc.extract_file(*elf_entry, out_dir / kExpectedBootElf, err)) {
            std::cerr << "Extraction failed: " << err << "\n";
            return 1;
        }
        std::cout << "Extracted SYSTEM.CNF and " << kExpectedBootElf << " to " << out_dir << "\n";
        return 0;
    }

    size_t extracted_files = 0;
    for (const auto& entry : entries) {
        const std::filesystem::path dest = sanitize_relative_path(out_dir, entry.path);
        if (!disc.extract_file(entry, dest, err)) {
            std::cerr << "Extraction failed for " << entry.path << ": " << err << "\n";
            return 1;
        }
        if (!entry.is_directory) {
            ++extracted_files;
        }
    }

    std::cout << "Extracted " << extracted_files << " files to " << out_dir << "\n";
    return 0;
}
