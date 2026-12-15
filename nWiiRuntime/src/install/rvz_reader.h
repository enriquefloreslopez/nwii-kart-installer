#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace nwii::install {

// Reader for Dolphin's RVZ disc images (Zstandard or uncompressed groups).
// RVZ keeps Wii partition data decrypted and without hash blocks, so files
// can be extracted without any console key. Format reference:
// Dolphin docs/WiaAndRvz.md.
class RvzReader {
public:
    ~RvzReader();
    bool open(const std::string& path, std::string& error);

    bool is_wii() const { return disc_type_ == 2; }
    uint64_t iso_size() const { return iso_size_; }
    const uint8_t* disc_header() const { return dhead_; }

    // Bytes outside partitions (partition table, partition headers, TMD).
    bool read_raw(uint64_t disc_offset, uint32_t size, uint8_t* out);

    // Decrypted partition data, addressed without hash blocks: offset 0 is
    // the partition's boot.bin. Returns false when the range is unmapped.
    bool read_partition(size_t partition, uint64_t offset, uint32_t size, uint8_t* out);

    // Index of the partition whose data starts at this disc offset.
    int partition_at(uint64_t data_disc_offset) const;
    size_t partition_count() const { return parts_.size(); }

private:
    struct PartData { uint32_t first_sector, n_sectors, group_index, n_groups; };
    struct Part { PartData pd[2]; };
    struct Raw { uint64_t offset, size; uint32_t group_index, n_groups; };
    struct Group { uint32_t data_off4, data_size, packed_size; };

    // data_offset: where the group starts (disc offset for raw data,
    // hash-free partition offset for partitions); seeds RVZ junk data.
    bool load_group(uint32_t index, bool partition_data, uint32_t expected,
                    uint64_t data_offset);
    bool decompress(const uint8_t* in, size_t in_size, std::vector<uint8_t>& out,
                    size_t out_size);
    bool read_file(uint64_t offset, void* out, size_t size);

    FILE* file_ = nullptr;
    uint32_t disc_type_ = 0, compression_ = 0, chunk_size_ = 0;
    uint64_t iso_size_ = 0;
    uint8_t dhead_[0x80] = {};
    std::vector<Part> parts_;
    std::vector<Raw> raws_;
    std::vector<Group> groups_;

    // One decoded group is kept: extraction reads sequentially.
    uint32_t cached_group_ = UINT32_MAX;
    std::vector<uint8_t> group_data_;
    std::vector<uint8_t> scratch_;
};

}
