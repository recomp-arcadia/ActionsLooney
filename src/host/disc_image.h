#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct _chd_file;
typedef struct _chd_file chd_file;

namespace ltbia {

constexpr uint32_t kIsoSectorSize = 2048;

enum class DiscFormat {
    Unknown,
    Iso,
    Chd
};

struct IsoEntry {
    std::string path;
    uint32_t lba = 0;
    uint32_t size = 0;
    bool is_directory = false;
};

class DiscImage {
public:
    DiscImage() = default;
    ~DiscImage();

    DiscImage(const DiscImage&) = delete;
    DiscImage& operator=(const DiscImage&) = delete;
    DiscImage(DiscImage&& other) noexcept;
    DiscImage& operator=(DiscImage&& other) noexcept;

    bool open(const std::filesystem::path& path, std::string& error_out);
    void close();

    DiscFormat format() const { return format_; }
    uint32_t sector_count() const { return sector_count_; }

    bool read_sector(uint32_t lba, uint8_t* out_sector, std::string& error_out);
    bool list_entries(std::vector<IsoEntry>& out_entries, std::string& error_out);
    bool read_file(const IsoEntry& entry, std::vector<uint8_t>& out_data, std::string& error_out);
    bool extract_file(const IsoEntry& entry, const std::filesystem::path& dest_path, std::string& error_out);

    static std::optional<IsoEntry> find_entry(const std::vector<IsoEntry>& entries, std::string_view rel_path_ci);

private:
    bool open_iso(const std::filesystem::path& path, std::string& error_out);
    bool open_chd(const std::filesystem::path& path, std::string& error_out);
    bool verify_pvd(std::string& error_out);

    DiscFormat format_ = DiscFormat::Unknown;
    uint32_t sector_count_ = 0;

    // ISO state
    std::ifstream iso_stream_;

    // CHD state
    chd_file* chd_ = nullptr;
    uint32_t chd_hunk_bytes_ = 0;
    uint32_t chd_unit_bytes_ = 0;
    uint32_t chd_data_offset_ = 0;
    uint32_t chd_cached_hunk_ = UINT32_MAX;
    std::vector<uint8_t> chd_hunk_buf_;
};

} // namespace ltbia
