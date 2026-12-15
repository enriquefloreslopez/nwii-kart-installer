#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace nwii::install {

// Reader for plain (encrypted) Wii disc images (.iso), decrypted with the
// common key from the user's own BootMii keys.bin dump (nothing of Nintendo's
// is embedded). Only the game partition is decrypted: AES-128-CBC per 0x8000
// cluster (0x400 hash block + 0x7C00 data; the data IV is bytes 0x3D0..0x3DF
// of the encrypted hash block). Hashes are not checked: the recipe's SHA-256
// of main.dol / StaticR.rel validates the result.
class IsoReader {
public:
    ~IsoReader();
    // keys_path: BootMii keys.bin (common key at 0x114).
    bool open(const std::string& iso_path, const std::string& keys_path, std::string& error);

    const uint8_t* disc_header() const { return dhead_; }
    bool is_wii() const;

    bool read_raw(uint64_t disc_offset, uint32_t size, uint8_t* out);
    // Selects the partition at partition_offset (ticket there): decrypts its
    // title key. data_offset is from the partition header (0x2B8 << 2).
    bool select_partition(uint64_t partition_offset, uint64_t data_offset, std::string& error);
    // Decrypted data of the selected partition (offset 0 = its boot.bin).
    bool read_partition(uint64_t offset, uint32_t size, uint8_t* out);

private:
    bool load_block(uint64_t block);

    FILE* file_ = nullptr;
    uint8_t dhead_[0x80] = {};
    uint8_t common_key_[16] = {};
    uint32_t dec_rk_[44] = {};  // title key, decryption schedule
    uint64_t data_start_ = 0;   // disc offset of the partition's first cluster
    bool selected_ = false;
    // A block of kClusters clusters is decrypted at once (sequential reads).
    static constexpr uint32_t kClusters = 64;
    uint64_t cached_block_ = UINT64_MAX;
    std::vector<uint8_t> raw_, data_;
    uint32_t data_clusters_ = 0;  // clusters available in data_
};

// AES-128 (FIPS-197), exposed for the self test.
void aes128_decrypt_schedule(const uint8_t key[16], uint32_t rk[44]);
void aes128_cbc_decrypt(const uint32_t rk[44], const uint8_t iv[16], const uint8_t* in, uint8_t* out, size_t size);
bool aes128_self_test();

}
