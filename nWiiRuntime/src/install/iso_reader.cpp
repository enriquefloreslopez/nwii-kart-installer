#include "iso_reader.h"
#include <algorithm>
#include <cstring>

#ifdef _WIN32
#define fseeko _fseeki64
#define off_t __int64
#endif

namespace nwii::install {

namespace {

uint32_t be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void put32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
uint32_t ror8(uint32_t v) { return v >> 8 | v << 24; }

// ---------------------------------------------------------------- AES tables
struct Tables {
    uint8_t sbox[256], inv[256];
    uint32_t td[4][256];
    Tables() {
        // S-box from the multiplicative inverse in GF(2^8) + affine map.
        uint8_t p = 1, q = 1;
        do {
            p = uint8_t(p ^ (p << 1) ^ (p & 0x80 ? 0x1B : 0));
            q ^= uint8_t(q << 1); q ^= uint8_t(q << 2); q ^= uint8_t(q << 4);
            if (q & 0x80) q ^= 0x09;
            const uint8_t x = uint8_t(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^
                                      (q << 4 | q >> 4));
            sbox[p] = uint8_t(x ^ 0x63);
        } while (p != 1);
        sbox[0] = 0x63;
        for (int i = 0; i < 256; ++i) inv[sbox[i]] = uint8_t(i);
        for (int i = 0; i < 256; ++i) {
            const uint8_t s = inv[i];
            const uint32_t v = uint32_t(mul(s, 0x0E)) << 24 | uint32_t(mul(s, 0x09)) << 16 |
                               uint32_t(mul(s, 0x0D)) << 8 | mul(s, 0x0B);
            td[0][i] = v;
            td[1][i] = ror8(v);
            td[2][i] = ror8(ror8(v));
            td[3][i] = ror8(ror8(ror8(v)));
        }
    }
    static uint8_t mul(uint8_t a, uint8_t b) {
        uint8_t r = 0;
        while (b) {
            if (b & 1) r ^= a;
            a = uint8_t(a << 1 ^ (a & 0x80 ? 0x1B : 0));
            b >>= 1;
        }
        return r;
    }
};
const Tables& T() {
    static const Tables t;
    return t;
}

void decrypt_block(const uint32_t* rk, const uint8_t in[16], uint8_t out[16]) {
    const Tables& t = T();
    uint32_t s0 = be32(in) ^ rk[0], s1 = be32(in + 4) ^ rk[1], s2 = be32(in + 8) ^ rk[2], s3 = be32(in + 12) ^ rk[3];
    for (int r = 1; r < 10; ++r) {
        const uint32_t* k = rk + 4 * r;
        const uint32_t t0 = t.td[0][s0 >> 24] ^ t.td[1][(s3 >> 16) & 0xFF] ^ t.td[2][(s2 >> 8) & 0xFF] ^ t.td[3][s1 & 0xFF] ^ k[0];
        const uint32_t t1 = t.td[0][s1 >> 24] ^ t.td[1][(s0 >> 16) & 0xFF] ^ t.td[2][(s3 >> 8) & 0xFF] ^ t.td[3][s2 & 0xFF] ^ k[1];
        const uint32_t t2 = t.td[0][s2 >> 24] ^ t.td[1][(s1 >> 16) & 0xFF] ^ t.td[2][(s0 >> 8) & 0xFF] ^ t.td[3][s3 & 0xFF] ^ k[2];
        const uint32_t t3 = t.td[0][s3 >> 24] ^ t.td[1][(s2 >> 16) & 0xFF] ^ t.td[2][(s1 >> 8) & 0xFF] ^ t.td[3][s0 & 0xFF] ^ k[3];
        s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    const uint8_t* is = t.inv;
    const uint32_t* k = rk + 40;
    put32(out, (uint32_t(is[s0 >> 24]) << 24 | uint32_t(is[(s3 >> 16) & 0xFF]) << 16 | uint32_t(is[(s2 >> 8) & 0xFF]) << 8 | is[s1 & 0xFF]) ^ k[0]);
    put32(out + 4, (uint32_t(is[s1 >> 24]) << 24 | uint32_t(is[(s0 >> 16) & 0xFF]) << 16 | uint32_t(is[(s3 >> 8) & 0xFF]) << 8 | is[s2 & 0xFF]) ^ k[1]);
    put32(out + 8, (uint32_t(is[s2 >> 24]) << 24 | uint32_t(is[(s1 >> 16) & 0xFF]) << 16 | uint32_t(is[(s0 >> 8) & 0xFF]) << 8 | is[s3 & 0xFF]) ^ k[2]);
    put32(out + 12, (uint32_t(is[s3 >> 24]) << 24 | uint32_t(is[(s2 >> 16) & 0xFF]) << 16 | uint32_t(is[(s1 >> 8) & 0xFF]) << 8 | is[s0 & 0xFF]) ^ k[3]);
}

}  // namespace

void aes128_decrypt_schedule(const uint8_t key[16], uint32_t rk[44]) {
    const Tables& t = T();
    uint32_t w[44];
    for (int i = 0; i < 4; ++i) w[i] = be32(key + 4 * i);
    uint8_t rcon = 1;
    for (int i = 4; i < 44; ++i) {
        uint32_t x = w[i - 1];
        if (i % 4 == 0) {
            x = uint32_t(t.sbox[(x >> 16) & 0xFF]) << 24 | uint32_t(t.sbox[(x >> 8) & 0xFF]) << 16 |
                uint32_t(t.sbox[x & 0xFF]) << 8 | t.sbox[x >> 24];
            x ^= uint32_t(rcon) << 24;
            rcon = uint8_t(rcon << 1 ^ (rcon & 0x80 ? 0x1B : 0));
        }
        w[i] = w[i - 4] ^ x;
    }
    // Equivalent inverse cipher: round keys in reverse, InvMixColumns on 1..9.
    for (int r = 0; r <= 10; ++r)
        for (int j = 0; j < 4; ++j) {
            uint32_t v = w[4 * (10 - r) + j];
            if (r > 0 && r < 10)
                v = t.td[0][t.sbox[v >> 24]] ^ t.td[1][t.sbox[(v >> 16) & 0xFF]] ^
                    t.td[2][t.sbox[(v >> 8) & 0xFF]] ^ t.td[3][t.sbox[v & 0xFF]];
            rk[4 * r + j] = v;
        }
}

void aes128_cbc_decrypt(const uint32_t rk[44], const uint8_t iv[16], const uint8_t* in, uint8_t* out, size_t size) {
    uint8_t prev[16], cur[16];
    std::memcpy(prev, iv, 16);
    for (size_t o = 0; o + 16 <= size; o += 16) {
        std::memcpy(cur, in + o, 16);  // in may equal out
        decrypt_block(rk, cur, out + o);
        for (int i = 0; i < 16; ++i) out[o + i] ^= prev[i];
        std::memcpy(prev, cur, 16);
    }
}

bool aes128_self_test() {
    // FIPS-197 appendix C.1.
    uint8_t key[16], ct[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                               0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    for (int i = 0; i < 16; ++i) key[i] = uint8_t(i);
    uint32_t rk[44];
    aes128_decrypt_schedule(key, rk);
    uint8_t pt[16];
    decrypt_block(rk, ct, pt);
    for (int i = 0; i < 16; ++i)
        if (pt[i] != uint8_t(i * 0x11)) return false;
    return true;
}

// ---------------------------------------------------------------- reader
IsoReader::~IsoReader() {
    if (file_) std::fclose(file_);
}

bool IsoReader::is_wii() const { return be32(dhead_ + 0x18) == 0x5D1C9EA3; }

bool IsoReader::open(const std::string& iso_path, const std::string& keys_path, std::string& error) {
    if (!aes128_self_test()) { error = "AES self test failed"; return false; }
    FILE* k = std::fopen(keys_path.c_str(), "rb");
    if (!k) { error = "cannot open keys.bin"; return false; }
    uint8_t keys[0x400];
    const size_t n = std::fread(keys, 1, sizeof keys, k);
    std::fclose(k);
    // BootMii keys.bin: 0x100 text header, then the OTP (boot1 hash, common key...).
    if (n < 0x124) { error = "keys.bin too small"; return false; }
    std::memcpy(common_key_, keys + 0x114, 16);
    file_ = std::fopen(iso_path.c_str(), "rb");
    if (!file_) { error = "cannot open image"; return false; }
    if (!read_raw(0, sizeof dhead_, dhead_)) { error = "cannot read disc header"; return false; }
    if (!is_wii()) { error = "not a Wii disc"; return false; }
    return true;
}

bool IsoReader::read_raw(uint64_t offset, uint32_t size, uint8_t* out) {
    if (!file_ || fseeko(file_, off_t(offset), SEEK_SET) != 0) return false;
    return std::fread(out, 1, size, file_) == size;
}

bool IsoReader::select_partition(uint64_t partition_offset, uint64_t data_offset, std::string& error) {
    uint8_t ticket[0x2A4];
    if (!read_raw(partition_offset, sizeof ticket, ticket)) { error = "cannot read ticket"; return false; }
    if (ticket[0x1F1] != 0) { error = "unsupported common key index (Korean disc)"; return false; }
    uint8_t iv[16] = {}, title_key[16];
    std::memcpy(iv, ticket + 0x1DC, 8);  // title ID
    uint32_t ck[44];
    aes128_decrypt_schedule(common_key_, ck);
    aes128_cbc_decrypt(ck, iv, ticket + 0x1BF, title_key, 16);
    aes128_decrypt_schedule(title_key, dec_rk_);
    data_start_ = partition_offset + data_offset;
    selected_ = true;
    cached_block_ = UINT64_MAX;
    // The partition's boot.bin starts with the disc's game ID: a wrong key
    // gives noise there.
    uint8_t boot[8];
    if (!read_partition(0, sizeof boot, boot) || std::memcmp(boot, dhead_, 6) != 0) {
        selected_ = false;
        error = "keys.bin does not decrypt this disc (wrong common key)";
        return false;
    }
    return true;
}

bool IsoReader::load_block(uint64_t block) {
    if (block == cached_block_) return true;
    raw_.resize(size_t(kClusters) * 0x8000);
    data_.resize(size_t(kClusters) * 0x7C00);
    const uint64_t off = data_start_ + block * kClusters * 0x8000ull;
    if (fseeko(file_, off_t(off), SEEK_SET) != 0) return false;
    const size_t got = std::fread(raw_.data(), 1, raw_.size(), file_);
    data_clusters_ = uint32_t(got / 0x8000);
    if (!data_clusters_) return false;
    for (uint32_t c = 0; c < data_clusters_; ++c) {
        const uint8_t* cl = raw_.data() + size_t(c) * 0x8000;
        aes128_cbc_decrypt(dec_rk_, cl + 0x3D0, cl + 0x400, data_.data() + size_t(c) * 0x7C00, 0x7C00);
    }
    cached_block_ = block;
    return true;
}

bool IsoReader::read_partition(uint64_t offset, uint32_t size, uint8_t* out) {
    if (!selected_) return false;
    constexpr uint64_t kBlockData = uint64_t(kClusters) * 0x7C00;
    while (size) {
        const uint64_t block = offset / kBlockData;
        const uint64_t within = offset % kBlockData;
        if (!load_block(block)) return false;
        const uint64_t avail = uint64_t(data_clusters_) * 0x7C00;
        if (within >= avail) return false;
        const uint32_t n = uint32_t(std::min<uint64_t>(size, avail - within));
        std::memcpy(out, data_.data() + within, n);
        out += n;
        offset += n;
        size -= n;
    }
    return true;
}

}
