#include "rvz_reader.h"
#include <algorithm>
#include <cstring>
#include <zstd.h>

namespace nwii::install {

namespace {

constexpr uint32_t kSector = 0x8000;
constexpr uint32_t kSectorData = 0x7C00;
constexpr uint32_t kCompressionNone = 0, kCompressionZstd = 5;

uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }

// RVZ junk data: lagged Fibonacci generator (j = 32, k = 521, xor).
class JunkGenerator {
public:
    void seed(const uint8_t* seed_bytes, uint64_t offset) {
        for (int i = 0; i < 17; ++i) buffer_[i] = be32(seed_bytes + i * 4);
        for (int i = 17; i < kWords; ++i)
            buffer_[i] = (buffer_[i - 17] << 23) ^ (buffer_[i - 16] >> 9) ^ buffer_[i - 1];
        for (int i = 0; i < 4; ++i) advance();
        position_ = 0;
        skip(offset % kSector);
    }
    void generate(uint8_t* out, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            const uint32_t word = buffer_[position_ / 4];
            static constexpr int shifts[4] = {24, 18, 8, 0};
            out[i] = uint8_t(word >> shifts[position_ % 4]);
            skip(1);
        }
    }

private:
    static constexpr int kWords = 521;
    void advance() {
        for (int i = 0; i < 32; ++i) buffer_[i] ^= buffer_[i + kWords - 32];
        for (int i = 32; i < kWords; ++i) buffer_[i] ^= buffer_[i - 32];
    }
    void skip(size_t bytes) {
        position_ += bytes;
        while (position_ >= kWords * 4) {
            advance();
            position_ -= kWords * 4;
        }
    }
    uint32_t buffer_[kWords] = {};
    size_t position_ = 0;
};

}

RvzReader::~RvzReader() {
    if (file_) std::fclose(file_);
}

bool RvzReader::read_file(uint64_t offset, void* out, size_t size) {
#ifdef _WIN32
    if (_fseeki64(file_, (long long)offset, SEEK_SET) != 0) return false;
#else
    if (fseeko(file_, (off_t)offset, SEEK_SET) != 0) return false;
#endif
    return std::fread(out, 1, size, file_) == size;
}

bool RvzReader::decompress(const uint8_t* in, size_t in_size, std::vector<uint8_t>& out,
                           size_t out_size) {
    out.resize(out_size);
    const size_t got = ZSTD_decompress(out.data(), out_size, in, in_size);
    if (ZSTD_isError(got)) return false;
    out.resize(got);
    return true;
}

bool RvzReader::open(const std::string& path, std::string& error) {
    file_ = std::fopen(path.c_str(), "rb");
    if (!file_) { error = "cannot open " + path; return false; }
    uint8_t head[0x48];
    if (!read_file(0, head, sizeof(head)) || std::memcmp(head, "RVZ\x01", 4) != 0) {
        error = "not an RVZ image";
        return false;
    }
    const uint32_t disc_size = be32(head + 0x0C);
    iso_size_ = be64(head + 0x24);
    std::vector<uint8_t> disc(std::max<uint32_t>(disc_size, 0xDC));
    if (!read_file(0x48, disc.data(), disc_size)) { error = "truncated header"; return false; }
    disc_type_ = be32(&disc[0x00]);
    compression_ = be32(&disc[0x04]);
    chunk_size_ = be32(&disc[0x0C]);
    std::memcpy(dhead_, &disc[0x10], sizeof(dhead_));
    if (compression_ != kCompressionNone && compression_ != kCompressionZstd) {
        error = "unsupported RVZ compression " + std::to_string(compression_) +
                " (only Zstandard)";
        return false;
    }
    if (chunk_size_ < kSector || (chunk_size_ & (chunk_size_ - 1))) {
        error = "bad chunk size";
        return false;
    }

    const uint32_t n_part = be32(&disc[0x90]);
    const uint32_t part_size = be32(&disc[0x94]);
    const uint64_t part_off = be64(&disc[0x98]);
    const uint32_t n_raw = be32(&disc[0xB4]);
    const uint64_t raw_off = be64(&disc[0xB8]);
    const uint32_t raw_size = be32(&disc[0xC0]);
    const uint32_t n_groups = be32(&disc[0xC4]);
    const uint64_t group_off = be64(&disc[0xC8]);
    const uint32_t group_size = be32(&disc[0xD0]);

    // Partition entries are stored uncompressed.
    std::vector<uint8_t> table(size_t(n_part) * part_size);
    if (!read_file(part_off, table.data(), table.size())) { error = "partition table"; return false; }
    for (uint32_t i = 0; i < n_part; ++i) {
        uint8_t entry[48] = {};
        std::memcpy(entry, &table[size_t(i) * part_size], std::min<uint32_t>(part_size, 48));
        Part part;
        for (int d = 0; d < 2; ++d) {
            const uint8_t* p = entry + 16 + d * 16;
            part.pd[d] = {be32(p), be32(p + 4), be32(p + 8), be32(p + 12)};
        }
        parts_.push_back(part);
    }

    // Raw-data and group tables use the disc's compression.
    auto load_table = [&](uint64_t offset, uint32_t stored, size_t expected,
                          std::vector<uint8_t>& out) {
        std::vector<uint8_t> in(stored);
        if (!read_file(offset, in.data(), stored)) return false;
        if (compression_ == kCompressionNone) { out = std::move(in); return out.size() >= expected; }
        return decompress(in.data(), in.size(), out, expected) && out.size() >= expected;
    };
    std::vector<uint8_t> raw_table, group_table;
    if (!load_table(raw_off, raw_size, size_t(n_raw) * 24, raw_table)) { error = "raw table"; return false; }
    if (!load_table(group_off, group_size, size_t(n_groups) * 12, group_table)) { error = "group table"; return false; }
    for (uint32_t i = 0; i < n_raw; ++i) {
        const uint8_t* p = &raw_table[size_t(i) * 24];
        Raw raw{be64(p), be64(p + 8), be32(p + 16), be32(p + 20)};
        // The first entry starts at 0x80 (dhead) but its groups hold whole
        // sectors: round down and keep the end.
        const uint64_t aligned = raw.offset & ~uint64_t(kSector - 1);
        raw.size += raw.offset - aligned;
        raw.offset = aligned;
        raws_.push_back(raw);
    }
    for (uint32_t i = 0; i < n_groups; ++i) {
        const uint8_t* p = &group_table[size_t(i) * 12];
        groups_.push_back({be32(p), be32(p + 4), be32(p + 8)});
    }
    return true;
}

bool RvzReader::load_group(uint32_t index, bool partition_data, uint32_t expected,
                           uint64_t data_offset) {
    if (index == cached_group_) return true;
    if (index >= groups_.size()) return false;
    const Group& group = groups_[index];
    const bool compressed = (group.data_size & 0x80000000u) != 0;
    const uint32_t stored = group.data_size & 0x7FFFFFFFu;
    group_data_.assign(expected, 0);
    if (stored == 0) {
        cached_group_ = index;
        return true;
    }
    scratch_.resize(stored);
    if (!read_file(uint64_t(group.data_off4) * 4, scratch_.data(), stored)) return false;

    std::vector<uint8_t> plain;
    if (compressed) {
        // Exception lists, packing headers and data decompress together.
        const size_t bound = size_t(expected) + (group.packed_size ? group.packed_size : 0) + 0x40000;
        if (!decompress(scratch_.data(), stored, plain, bound)) return false;
    } else {
        plain = scratch_;
    }

    size_t pos = 0;
    if (partition_data) {
        // Hash exception lists: one per 2 MiB of chunk, at least one.
        const uint32_t lists = std::max<uint32_t>(1, chunk_size_ / 0x200000);
        for (uint32_t l = 0; l < lists; ++l) {
            if (pos + 2 > plain.size()) return false;
            pos += 2 + size_t(be16(&plain[pos])) * 22;
        }
        // Uncompressed groups align the data to 4 bytes after the lists.
        if (!compressed) pos = (pos + 3) & ~size_t(3);
    }

    if (group.packed_size == 0) {
        const size_t n = std::min<size_t>(expected, plain.size() - std::min(pos, plain.size()));
        std::memcpy(group_data_.data(), plain.data() + pos, n);
    } else {
        // RVZ packing: records of literal data or generated junk.
        size_t out = 0;
        JunkGenerator junk;
        while (pos + 4 <= plain.size() && out < expected) {
            uint32_t size = be32(&plain[pos]);
            pos += 4;
            const bool is_junk = (size & 0x80000000u) != 0;
            size &= 0x7FFFFFFFu;
            const size_t n = std::min<size_t>(size, expected - out);
            if (is_junk) {
                if (pos + 68 > plain.size()) return false;
                junk.seed(&plain[pos], data_offset + out);
                pos += 68;
                junk.generate(group_data_.data() + out, n);
            } else {
                if (pos + size > plain.size()) return false;
                std::memcpy(group_data_.data() + out, &plain[pos], n);
                pos += size;
            }
            out += size;
        }
    }
    cached_group_ = index;
    return true;
}

bool RvzReader::read_raw(uint64_t disc_offset, uint32_t size, uint8_t* out) {
    while (size > 0) {
        if (disc_offset < sizeof(dhead_)) {
            const uint32_t n = std::min<uint32_t>(size, uint32_t(sizeof(dhead_) - disc_offset));
            std::memcpy(out, dhead_ + disc_offset, n);
            disc_offset += n; out += n; size -= n;
            continue;
        }
        const Raw* raw = nullptr;
        for (const auto& r : raws_)
            if (disc_offset >= r.offset && disc_offset < r.offset + r.size) { raw = &r; break; }
        if (!raw) return false;
        const uint64_t rel = disc_offset - raw->offset;
        const uint32_t group = raw->group_index + uint32_t(rel / chunk_size_);
        const uint32_t in_group = uint32_t(rel % chunk_size_);
        const uint64_t group_start = raw->offset + (rel / chunk_size_) * chunk_size_;
        const uint32_t group_len = uint32_t(std::min<uint64_t>(chunk_size_, raw->offset + raw->size - group_start));
        if (!load_group(group, false, group_len, group_start)) return false;
        const uint32_t n = std::min<uint32_t>(size, group_len - in_group);
        std::memcpy(out, group_data_.data() + in_group, n);
        disc_offset += n; out += n; size -= n;
    }
    return true;
}

int RvzReader::partition_at(uint64_t data_disc_offset) const {
    for (size_t i = 0; i < parts_.size(); ++i)
        if (uint64_t(parts_[i].pd[0].first_sector) * kSector == data_disc_offset) return int(i);
    return -1;
}

bool RvzReader::read_partition(size_t partition, uint64_t offset, uint32_t size, uint8_t* out) {
    if (partition >= parts_.size()) return false;
    const Part& part = parts_[partition];
    const uint32_t sectors_per_group = chunk_size_ / kSector;
    while (size > 0) {
        const uint64_t sector = part.pd[0].first_sector + offset / kSectorData;
        const PartData* pd = nullptr;
        for (const auto& d : part.pd)
            if (d.n_sectors && sector >= d.first_sector && sector < uint64_t(d.first_sector) + d.n_sectors) { pd = &d; break; }
        if (!pd) return false;
        const uint64_t rel_sector = sector - pd->first_sector;
        const uint32_t group = pd->group_index + uint32_t(rel_sector / sectors_per_group);
        const uint32_t group_sectors = uint32_t(std::min<uint64_t>(
            sectors_per_group, pd->n_sectors - (rel_sector / sectors_per_group) * sectors_per_group));
        // Junk offsets count partition data bytes without hashes.
        const uint64_t group_data_offset =
            (uint64_t(pd->first_sector - part.pd[0].first_sector) +
             (rel_sector / sectors_per_group) * sectors_per_group) * kSectorData;
        if (!load_group(group, true, group_sectors * kSectorData, group_data_offset)) return false;
        const uint32_t in_group = uint32_t(rel_sector % sectors_per_group) * kSectorData +
                                  uint32_t(offset % kSectorData);
        const uint32_t n = std::min<uint32_t>(size, group_sectors * kSectorData - in_group);
        std::memcpy(out, group_data_.data() + in_group, n);
        offset += n; out += n; size -= n;
    }
    return true;
}

}
