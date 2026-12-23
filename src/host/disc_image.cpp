#include "disc_image.h"

#include <libchdr/chd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <unordered_set>

namespace ltbia {

namespace {

constexpr uint32_t kPvdLba = 16;

uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string clean_iso_name(std::string_view raw, bool is_dir) {
    // Strip ISO9660 version suffix ";1"
    const size_t semi = raw.find(';');
    if (semi != std::string_view::npos) {
        raw = raw.substr(0, semi);
    }
    // Strip trailing '.' if ISO9660 added an empty extension separator
    if (!raw.empty() && raw.back() == '.') {
        raw.remove_suffix(1);
    }
    (void)is_dir;
    return std::string(raw);
}

bool is_chd_magic(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    char magic[8] = {};
    f.read(magic, sizeof(magic));
    return f.gcount() == 8 && std::memcmp(magic, "MComprHD", 8) == 0;
}

} // namespace

DiscImage::~DiscImage() {
    close();
}

DiscImage::DiscImage(DiscImage&& other) noexcept
    : format_(other.format_),
      sector_count_(other.sector_count_),
      iso_stream_(std::move(other.iso_stream_)),
      chd_(other.chd_),
      chd_hunk_bytes_(other.chd_hunk_bytes_),
      chd_unit_bytes_(other.chd_unit_bytes_),
      chd_data_offset_(other.chd_data_offset_),
      chd_cached_hunk_(other.chd_cached_hunk_),
      chd_hunk_buf_(std::move(other.chd_hunk_buf_)) {
    other.format_ = DiscFormat::Unknown;
    other.sector_count_ = 0;
    other.chd_ = nullptr;
    other.chd_cached_hunk_ = UINT32_MAX;
}

DiscImage& DiscImage::operator=(DiscImage&& other) noexcept {
    if (this != &other) {
        close();
        format_ = other.format_;
        sector_count_ = other.sector_count_;
        iso_stream_ = std::move(other.iso_stream_);
        chd_ = other.chd_;
        chd_hunk_bytes_ = other.chd_hunk_bytes_;
        chd_unit_bytes_ = other.chd_unit_bytes_;
        chd_data_offset_ = other.chd_data_offset_;
        chd_cached_hunk_ = other.chd_cached_hunk_;
        chd_hunk_buf_ = std::move(other.chd_hunk_buf_);

        other.format_ = DiscFormat::Unknown;
        other.sector_count_ = 0;
        other.chd_ = nullptr;
        other.chd_cached_hunk_ = UINT32_MAX;
    }
    return *this;
}

void DiscImage::close() {
    if (iso_stream_.is_open()) {
        iso_stream_.close();
    }
    if (chd_ != nullptr) {
        chd_close(chd_);
        chd_ = nullptr;
    }
    format_ = DiscFormat::Unknown;
    sector_count_ = 0;
    chd_hunk_bytes_ = 0;
    chd_unit_bytes_ = 0;
    chd_data_offset_ = 0;
    chd_cached_hunk_ = UINT32_MAX;
    chd_hunk_buf_.clear();
}

bool DiscImage::open(const std::filesystem::path& path, std::string& error_out) {
    close();

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || !std::filesystem::is_regular_file(path, ec)) {
        error_out = "Input file does not exist or is not a regular file: " + path.string();
        return false;
    }

    const std::string ext = to_lower_ascii(path.extension().string());
    if (ext == ".chd" || is_chd_magic(path)) {
        return open_chd(path, error_out);
    }
    if (ext == ".iso") {
        return open_iso(path, error_out);
    }

    // Fallback: try ISO9660
    return open_iso(path, error_out);
}

bool DiscImage::open_iso(const std::filesystem::path& path, std::string& error_out) {
    std::error_code ec;
    const uint64_t file_size = std::filesystem::file_size(path, ec);
    if (ec || file_size < (kPvdLba + 1) * kIsoSectorSize) {
        error_out = "ISO file is too small to contain an ISO9660 Primary Volume Descriptor.";
        return false;
    }

    iso_stream_.open(path, std::ios::binary);
    if (!iso_stream_) {
        error_out = "Failed to open ISO file: " + path.string();
        return false;
    }

    format_ = DiscFormat::Iso;
    sector_count_ = static_cast<uint32_t>(file_size / kIsoSectorSize);

    if (!verify_pvd(error_out)) {
        close();
        return false;
    }
    return true;
}

bool DiscImage::open_chd(const std::filesystem::path& path, std::string& error_out) {
    chd_file* handle = nullptr;
    const std::string utf8_path = path.string();
    const chd_error err = chd_open(utf8_path.c_str(), CHD_OPEN_READ, nullptr, &handle);
    if (err != CHDERR_NONE || handle == nullptr) {
        error_out = std::string("chd_open failed: ") + chd_error_string(err);
        return false;
    }

    const chd_header* hdr = chd_get_header(handle);
    if (hdr == nullptr || hdr->hunkbytes == 0 || hdr->unitbytes == 0) {
        chd_close(handle);
        error_out = "Invalid CHD header (zero hunkbytes or unitbytes).";
        return false;
    }

    chd_ = handle;
    format_ = DiscFormat::Chd;
    chd_hunk_bytes_ = hdr->hunkbytes;
    chd_unit_bytes_ = hdr->unitbytes;
    chd_cached_hunk_ = UINT32_MAX;
    chd_hunk_buf_.resize(chd_hunk_bytes_);
    sector_count_ = static_cast<uint32_t>(hdr->logicalbytes / chd_unit_bytes_);

    // Determine user-data offset inside each unit
    if (chd_unit_bytes_ == kIsoSectorSize) {
        chd_data_offset_ = 0;
        if (!verify_pvd(error_out)) {
            close();
            return false;
        }
        return true;
    }

    if (chd_unit_bytes_ == 2352 || chd_unit_bytes_ == 2448) {
        // Probe Mode 1 (offset 16), Mode 2 Form 1 (offset 24), then raw 2048-in-unit (offset 0)
        for (uint32_t candidate_offset : {16u, 24u, 0u}) {
            chd_data_offset_ = candidate_offset;
            std::string dummy_err;
            if (verify_pvd(dummy_err)) {
                return true;
            }
        }
        close();
        error_out = "CHD does not contain a valid ISO9660 Primary Volume Descriptor at LBA 16.";
        return false;
    }

    close();
    error_out = "Unsupported CHD unitbytes: " + std::to_string(chd_unit_bytes_);
    return false;
}

bool DiscImage::verify_pvd(std::string& error_out) {
    std::array<uint8_t, kIsoSectorSize> pvd{};
    if (!read_sector(kPvdLba, pvd.data(), error_out)) {
        return false;
    }
    if (pvd[0] != 0x01 || std::memcmp(pvd.data() + 1, "CD001", 5) != 0) {
        error_out = "Invalid ISO9660 Primary Volume Descriptor at LBA 16.";
        return false;
    }
    return true;
}

bool DiscImage::read_sector(uint32_t lba, uint8_t* out_sector, std::string& error_out) {
    if (format_ == DiscFormat::Unknown || out_sector == nullptr) {
        error_out = "Disc image is not open.";
        return false;
    }
    if (lba >= sector_count_) {
        error_out = "Sector LBA out of range: " + std::to_string(lba);
        return false;
    }

    if (format_ == DiscFormat::Iso) {
        const uint64_t offset = static_cast<uint64_t>(lba) * kIsoSectorSize;
        iso_stream_.clear();
        iso_stream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        iso_stream_.read(reinterpret_cast<char*>(out_sector), kIsoSectorSize);
        if (iso_stream_.gcount() != static_cast<std::streamsize>(kIsoSectorSize)) {
            error_out = "Failed to read ISO sector at LBA " + std::to_string(lba);
            return false;
        }
        return true;
    }

    // CHD read
    const uint64_t unit_byte_pos = static_cast<uint64_t>(lba) * chd_unit_bytes_;
    const uint32_t hunk_index = static_cast<uint32_t>(unit_byte_pos / chd_hunk_bytes_);
    const uint32_t in_hunk_offset = static_cast<uint32_t>(unit_byte_pos % chd_hunk_bytes_);

    if (in_hunk_offset + chd_data_offset_ + kIsoSectorSize > chd_hunk_bytes_) {
        error_out = "CHD sector spans across hunk boundary unexpectedly.";
        return false;
    }

    if (chd_cached_hunk_ != hunk_index) {
        const chd_error err = chd_read(chd_, hunk_index, chd_hunk_buf_.data());
        if (err != CHDERR_NONE) {
            chd_cached_hunk_ = UINT32_MAX;
            error_out = std::string("chd_read failed at hunk ") + std::to_string(hunk_index) +
                        ": " + chd_error_string(err);
            return false;
        }
        chd_cached_hunk_ = hunk_index;
    }

    std::memcpy(out_sector, chd_hunk_buf_.data() + in_hunk_offset + chd_data_offset_, kIsoSectorSize);
    return true;
}

bool DiscImage::list_entries(std::vector<IsoEntry>& out_entries, std::string& error_out) {
    out_entries.clear();

    std::array<uint8_t, kIsoSectorSize> pvd{};
    if (!read_sector(kPvdLba, pvd.data(), error_out)) {
        return false;
    }

    // Root directory record starts at offset 156 in PVD
    const uint8_t* root_rec = pvd.data() + 156;
    const uint32_t root_lba = read_le32(root_rec + 2);
    const uint32_t root_size = read_le32(root_rec + 10);

    std::unordered_set<uint32_t> visited_dirs;

    auto walk_dir = [&](auto& self, uint32_t dir_lba, uint32_t dir_size, const std::string& prefix) -> bool {
        if (!visited_dirs.insert(dir_lba).second) {
            return true;
        }

        const uint32_t num_sectors = (dir_size + kIsoSectorSize - 1) / kIsoSectorSize;
        std::vector<uint8_t> dir_buf(num_sectors * kIsoSectorSize);

        for (uint32_t s = 0; s < num_sectors; ++s) {
            if (!read_sector(dir_lba + s, dir_buf.data() + s * kIsoSectorSize, error_out)) {
                return false;
            }
        }

        uint32_t pos = 0;
        while (pos < dir_size && pos < dir_buf.size()) {
            const uint8_t rec_len = dir_buf[pos];
            if (rec_len == 0) {
                // Advance to next 2048-byte sector boundary
                pos = ((pos / kIsoSectorSize) + 1) * kIsoSectorSize;
                continue;
            }
            if (pos + rec_len > dir_buf.size() || rec_len < 34) {
                break;
            }

            const uint8_t* rec = dir_buf.data() + pos;
            const uint32_t extent_lba = read_le32(rec + 2);
            const uint32_t data_len = read_le32(rec + 10);
            const uint8_t flags = rec[25];
            const uint8_t name_len = rec[32];

            if (pos + 33 + name_len <= dir_buf.size() && name_len > 0) {
                const bool is_special = (name_len == 1 && (rec[33] == 0x00 || rec[33] == 0x01));
                if (!is_special) {
                    const bool is_dir = (flags & 0x02) != 0;
                    const std::string_view raw_name(reinterpret_cast<const char*>(rec + 33), name_len);
                    const std::string name = clean_iso_name(raw_name, is_dir);
                    if (!name.empty()) {
                        const std::string full_path = prefix.empty() ? name : (prefix + "/" + name);
                        out_entries.push_back(IsoEntry{full_path, extent_lba, data_len, is_dir});
                        if (is_dir) {
                            if (!self(self, extent_lba, data_len, full_path)) {
                                return false;
                            }
                        }
                    }
                }
            }
            pos += rec_len;
        }
        return true;
    };

    return walk_dir(walk_dir, root_lba, root_size, "");
}

bool DiscImage::read_file(const IsoEntry& entry, std::vector<uint8_t>& out_data, std::string& error_out) {
    if (entry.is_directory) {
        error_out = "Cannot read directory as file: " + entry.path;
        return false;
    }
    out_data.resize(entry.size);
    if (entry.size == 0) {
        return true;
    }

    std::array<uint8_t, kIsoSectorSize> sector_buf{};
    uint32_t remaining = entry.size;
    uint32_t lba = entry.lba;
    size_t offset = 0;

    while (remaining > 0) {
        if (!read_sector(lba, sector_buf.data(), error_out)) {
            return false;
        }
        const uint32_t to_copy = std::min(remaining, kIsoSectorSize);
        std::memcpy(out_data.data() + offset, sector_buf.data(), to_copy);
        offset += to_copy;
        remaining -= to_copy;
        ++lba;
    }
    return true;
}

bool DiscImage::extract_file(const IsoEntry& entry, const std::filesystem::path& dest_path, std::string& error_out) {
    if (entry.is_directory) {
        std::error_code ec;
        std::filesystem::create_directories(dest_path, ec);
        if (ec) {
            error_out = "Failed to create directory: " + dest_path.string();
            return false;
        }
        return true;
    }

    std::error_code ec;
    if (dest_path.has_parent_path()) {
        std::filesystem::create_directories(dest_path.parent_path(), ec);
        if (ec) {
            error_out = "Failed to create parent directories for: " + dest_path.string();
            return false;
        }
    }

    std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        error_out = "Failed to open output file for writing: " + dest_path.string();
        return false;
    }

    std::array<uint8_t, kIsoSectorSize> sector_buf{};
    uint32_t remaining = entry.size;
    uint32_t lba = entry.lba;

    while (remaining > 0) {
        if (!read_sector(lba, sector_buf.data(), error_out)) {
            return false;
        }
        const uint32_t to_write = std::min(remaining, kIsoSectorSize);
        out.write(reinterpret_cast<const char*>(sector_buf.data()), static_cast<std::streamsize>(to_write));
        if (!out) {
            error_out = "Write error while extracting: " + dest_path.string();
            return false;
        }
        remaining -= to_write;
        ++lba;
    }

    return true;
}

std::optional<IsoEntry> DiscImage::find_entry(const std::vector<IsoEntry>& entries, std::string_view rel_path_ci) {
    const std::string needle = to_lower_ascii(rel_path_ci);
    for (const auto& e : entries) {
        if (to_lower_ascii(e.path) == needle) {
            return e;
        }
    }
    return std::nullopt;
}

} // namespace ltbia
