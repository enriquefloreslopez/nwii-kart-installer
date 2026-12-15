// THP frames are baseline JPEG (4:2:0, 8-bit, Huffman) with two quirks the
// SDK decoder relies on: the entropy-coded data has no 0xFF00 byte stuffing
// (an 0xFF there is plain data), and the output is not an image but three
// GX I8 textures in 8x4 tiles, which the game draws with a YUV->RGB TEV
// setup. The game's own decoder (THPVideoDecode and the paired-single IDCT
// it calls) costs most of a frame on the tablet when the main menu plays
// four 512x512 videos; this one does the same work natively.

#include "thp_decode.h"
#include <cstdlib>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace nwii::thp {

namespace {

constexpr int kErrNoSoi = 3;
constexpr int kErrMarker = 11;

constexpr uint8_t kZigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

#if defined(_MSC_VER)
#define THP_INLINE __forceinline
#define THP_LAMBDA_INLINE
#else
#define THP_INLINE inline __attribute__((always_inline))
#define THP_LAMBDA_INLINE __attribute__((always_inline))
#endif

inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

THP_INLINE uint8_t clamp8(int x) {
    return uint8_t(unsigned(x) > 255 ? (x < 0 ? 0 : 255) : x);
}

// Big-endian bit reader without unstuffing. Past the end it feeds zeros.
struct BitReader {
    const uint8_t* p;
    const uint8_t* end;
    uint64_t buf = 0;
    int bits = 0;

    THP_INLINE void fill() {
        if (bits > 56) return;
        if (end - p >= 8) {
            // Load eight bytes at once; the bits past the last whole byte
            // are ORed in again (with the same values) by the next refill.
            uint64_t w;
            std::memcpy(&w, p, 8);
#if defined(_MSC_VER)
            w = _byteswap_uint64(w);
#else
            w = __builtin_bswap64(w);
#endif
            buf |= w >> bits;
            const int n = (63 - bits) >> 3;
            p += n;
            bits += n * 8;
            return;
        }
        while (bits <= 56) {
            const uint64_t b = p < end ? *p++ : 0;
            buf |= b << (56 - bits);
            bits += 8;
        }
    }
    THP_INLINE uint32_t peek(int n) { return uint32_t(buf >> (64 - n)); }
    THP_INLINE void skip(int n) { buf <<= n; bits -= n; }
    THP_INLINE int receive_extend(int s) {
        if (s == 0) return 0;
        const int v = int(peek(s));
        skip(s);
        return v < (1 << (s - 1)) ? v - (1 << s) + 1 : v;
    }
    inline void align() { skip(bits & 7); }
};

// Integer IDCT (the jidctint algorithm with 12-bit constants, as in
// stb_image). Input is dequantised, in natural order; output adds 128.
#define F2F(x) int((x) * 4096 + 0.5f)
#define FSH(x) ((x) * 4096)
#define IDCT_1D(s0, s1, s2, s3, s4, s5, s6, s7)                       \
    int t0, t1, t2, t3, p1, p2, p3, p4, p5, x0, x1, x2, x3;          \
    p2 = s2; p3 = s6;                                                 \
    p1 = (p2 + p3) * F2F(0.5411961f);                                 \
    t2 = p1 + p3 * F2F(-1.847759065f);                                \
    t3 = p1 + p2 * F2F(0.765366865f);                                 \
    p2 = s0; p3 = s4;                                                 \
    t0 = FSH(p2 + p3); t1 = FSH(p2 - p3);                             \
    x0 = t0 + t3; x3 = t0 - t3; x1 = t1 + t2; x2 = t1 - t2;           \
    t0 = s7; t1 = s5; t2 = s3; t3 = s1;                               \
    p3 = t0 + t2; p4 = t1 + t3; p1 = t0 + t3; p2 = t1 + t2;           \
    p5 = (p3 + p4) * F2F(1.175875602f);                               \
    t0 = t0 * F2F(0.298631336f); t1 = t1 * F2F(2.053119869f);         \
    t2 = t2 * F2F(3.072711026f); t3 = t3 * F2F(1.501321110f);         \
    p1 = p5 + p1 * F2F(-0.899976223f);                                \
    p2 = p5 + p2 * F2F(-2.562915447f);                                \
    p3 = p3 * F2F(-1.961570560f); p4 = p4 * F2F(-0.390180644f);       \
    t3 += p1 + p4; t2 += p2 + p3; t1 += p2 + p4; t0 += p1 + p3;

void idct_block(uint8_t out[64], const int16_t d[64]) {
    int val[64];
    for (int i = 0; i < 8; ++i) {
        const int16_t* c = d + i;
        int* v = val + i;
        if ((c[8] | c[16] | c[24] | c[32] | c[40] | c[48] | c[56]) == 0) {
            const int dc = c[0] * 4;
            v[0] = v[8] = v[16] = v[24] = v[32] = v[40] = v[48] = v[56] = dc;
        } else {
            IDCT_1D(c[0], c[8], c[16], c[24], c[32], c[40], c[48], c[56])
            x0 += 512; x1 += 512; x2 += 512; x3 += 512;
            v[0] = (x0 + t3) >> 10; v[56] = (x0 - t3) >> 10;
            v[8] = (x1 + t2) >> 10; v[48] = (x1 - t2) >> 10;
            v[16] = (x2 + t1) >> 10; v[40] = (x2 - t1) >> 10;
            v[24] = (x3 + t0) >> 10; v[32] = (x3 - t0) >> 10;
        }
    }
    for (int i = 0; i < 8; ++i) {
        const int* v = val + i * 8;
        uint8_t* o = out + i * 8;
        IDCT_1D(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7])
        const int bias = 65536 + (128 << 17);
        x0 += bias; x1 += bias; x2 += bias; x3 += bias;
        o[0] = clamp8((x0 + t3) >> 17); o[7] = clamp8((x0 - t3) >> 17);
        o[1] = clamp8((x1 + t2) >> 17); o[6] = clamp8((x1 - t2) >> 17);
        o[2] = clamp8((x2 + t1) >> 17); o[5] = clamp8((x2 - t1) >> 17);
        o[3] = clamp8((x3 + t0) >> 17); o[4] = clamp8((x3 - t0) >> 17);
    }
}

#if defined(__aarch64__)
// The same IDCT on NEON, four lanes at a time (bit-identical to the scalar
// version: same constants, same integer rounding). Both passes run down the
// columns; the 8x8 block is transposed in between and again at the end.
template <int kShift>
inline void idct8_neon(int32x4_t s[8], int32_t bias) {
    int32x4_t p2 = s[2], p3 = s[6];
    int32x4_t p1 = vmulq_n_s32(vaddq_s32(p2, p3), F2F(0.5411961f));
    int32x4_t t2 = vmlaq_n_s32(p1, p3, F2F(-1.847759065f));
    int32x4_t t3 = vmlaq_n_s32(p1, p2, F2F(0.765366865f));
    p2 = s[0]; p3 = s[4];
    int32x4_t t0 = vshlq_n_s32(vaddq_s32(p2, p3), 12);
    int32x4_t t1 = vshlq_n_s32(vsubq_s32(p2, p3), 12);
    const int32x4_t b = vdupq_n_s32(bias);
    const int32x4_t x0 = vaddq_s32(vaddq_s32(t0, t3), b), x3 = vaddq_s32(vsubq_s32(t0, t3), b);
    const int32x4_t x1 = vaddq_s32(vaddq_s32(t1, t2), b), x2 = vaddq_s32(vsubq_s32(t1, t2), b);
    t0 = s[7]; t1 = s[5]; t2 = s[3]; t3 = s[1];
    p3 = vaddq_s32(t0, t2);
    int32x4_t p4 = vaddq_s32(t1, t3);
    p1 = vaddq_s32(t0, t3);
    p2 = vaddq_s32(t1, t2);
    const int32x4_t p5 = vmulq_n_s32(vaddq_s32(p3, p4), F2F(1.175875602f));
    t0 = vmulq_n_s32(t0, F2F(0.298631336f));
    t1 = vmulq_n_s32(t1, F2F(2.053119869f));
    t2 = vmulq_n_s32(t2, F2F(3.072711026f));
    t3 = vmulq_n_s32(t3, F2F(1.501321110f));
    p1 = vmlaq_n_s32(p5, p1, F2F(-0.899976223f));
    p2 = vmlaq_n_s32(p5, p2, F2F(-2.562915447f));
    p3 = vmulq_n_s32(p3, F2F(-1.961570560f));
    p4 = vmulq_n_s32(p4, F2F(-0.390180644f));
    t3 = vaddq_s32(t3, vaddq_s32(p1, p4));
    t2 = vaddq_s32(t2, vaddq_s32(p2, p3));
    t1 = vaddq_s32(t1, vaddq_s32(p2, p4));
    t0 = vaddq_s32(t0, vaddq_s32(p1, p3));
    s[0] = vshrq_n_s32(vaddq_s32(x0, t3), kShift);
    s[7] = vshrq_n_s32(vsubq_s32(x0, t3), kShift);
    s[1] = vshrq_n_s32(vaddq_s32(x1, t2), kShift);
    s[6] = vshrq_n_s32(vsubq_s32(x1, t2), kShift);
    s[2] = vshrq_n_s32(vaddq_s32(x2, t1), kShift);
    s[5] = vshrq_n_s32(vsubq_s32(x2, t1), kShift);
    s[3] = vshrq_n_s32(vaddq_s32(x3, t0), kShift);
    s[4] = vshrq_n_s32(vsubq_s32(x3, t0), kShift);
}

inline void transpose4(int32x4_t& a, int32x4_t& b, int32x4_t& c, int32x4_t& d) {
    const int32x4x2_t ab = vtrnq_s32(a, b), cd = vtrnq_s32(c, d);
    a = vcombine_s32(vget_low_s32(ab.val[0]), vget_low_s32(cd.val[0]));
    b = vcombine_s32(vget_low_s32(ab.val[1]), vget_low_s32(cd.val[1]));
    c = vcombine_s32(vget_high_s32(ab.val[0]), vget_high_s32(cd.val[0]));
    d = vcombine_s32(vget_high_s32(ab.val[1]), vget_high_s32(cd.val[1]));
}

THP_INLINE void idct_block_neon(uint8_t out[64], const int16_t d[64]) {
    int32x4_t lo[8], hi[8]; // row r, columns 0-3 / 4-7
    for (int r = 0; r < 8; ++r) {
        const int16x8_t row = vld1q_s16(d + r * 8);
        lo[r] = vmovl_s16(vget_low_s16(row));
        hi[r] = vmovl_high_s16(row);
    }
    idct8_neon<10>(lo, 512);
    idct8_neon<10>(hi, 512);
    transpose4(lo[0], lo[1], lo[2], lo[3]);
    transpose4(hi[0], hi[1], hi[2], hi[3]);
    transpose4(lo[4], lo[5], lo[6], lo[7]);
    transpose4(hi[4], hi[5], hi[6], hi[7]);
    // a[c] = column c, rows 0-3; b[c] = column c, rows 4-7.
    int32x4_t a[8] = {lo[0], lo[1], lo[2], lo[3], hi[0], hi[1], hi[2], hi[3]};
    int32x4_t b[8] = {lo[4], lo[5], lo[6], lo[7], hi[4], hi[5], hi[6], hi[7]};
    const int32_t bias = 65536 + (128 << 17);
    idct8_neon<17>(a, bias);
    idct8_neon<17>(b, bias);
    transpose4(a[0], a[1], a[2], a[3]);
    transpose4(a[4], a[5], a[6], a[7]);
    transpose4(b[0], b[1], b[2], b[3]);
    transpose4(b[4], b[5], b[6], b[7]);
    for (int r = 0; r < 4; ++r) {
        const int16x8_t top = vcombine_s16(vqmovn_s32(a[r]), vqmovn_s32(a[4 + r]));
        const int16x8_t bot = vcombine_s16(vqmovn_s32(b[r]), vqmovn_s32(b[4 + r]));
        vst1_u8(out + r * 8, vqmovun_s16(top));
        vst1_u8(out + (r + 4) * 8, vqmovun_s16(bot));
    }
}
#endif

#undef IDCT_1D
#undef FSH
#undef F2F

// Stores an 8x8 block at (x, y) of an I8 texture `width` texels wide. I8
// tiles are 8x4 texels (32 bytes) in row-major tile order, so the block's
// top four rows are one tile and the bottom four the tile below it.
THP_INLINE void store_tiled(uint8_t* plane, int width, int x, int y, const uint8_t blk[64]) {
    uint8_t* top = plane + ((y >> 2) * (width >> 3) + (x >> 3)) * 32;
    std::memcpy(top, blk, 32);
    std::memcpy(top + width * 4, blk + 32, 32);
}

THP_INLINE void fill_tiled(uint8_t* plane, int width, int x, int y, uint8_t value) {
    uint8_t* top = plane + ((y >> 2) * (width >> 3) + (x >> 3)) * 32;
    std::memset(top, value, 32);
    std::memset(top + width * 4, value, 32);
}

} // namespace

bool FrameDecoder::Huffman::build(const uint8_t counts[16], const uint8_t* values, int nvalues) {
    std::memset(fast, 0, sizeof(fast));
    std::memcpy(vals, values, nvalues);
    int code = 0, k = 0;
    for (int len = 1; len <= 16; ++len) {
        valoff[len] = k - code;
        for (int i = 0; i < counts[len - 1]; ++i, ++k, ++code) {
            if (len <= 9) {
                const int shift = 9 - len;
                for (int j = 0; j < (1 << shift); ++j)
                    fast[(code << shift) | j] = uint16_t(len << 8 | vals[k]);
            }
        }
        maxcode[len] = counts[len - 1] ? code - 1 : -1;
        if (code > (1 << len)) return false;
        code <<= 1;
    }
    maxcode[17] = 0x7FFFFFFF;
    for (int i = 0; i < 512; ++i) {
        fast_ac[i] = 0;
        if (!fast[i]) continue;
        const int len = fast[i] >> 8, rs = fast[i] & 0xFF;
        const int run = rs >> 4, magbits = rs & 15;
        if (magbits == 0 || len + magbits > 9) continue;
        int k = ((i << len) & 511) >> (9 - magbits);
        if (k < (1 << (magbits - 1))) k += 1 - (1 << magbits);
        if (k >= -128 && k <= 127)
            fast_ac[i] = int16_t(k * 256 + run * 16 + len + magbits);
    }
    return k == nvalues;
}

int FrameDecoder::parse(const uint8_t* data, size_t size) {
    const uint8_t* p = data;
    const uint8_t* end = data + size;
    if (size < 4 || p[0] != 0xFF || p[1] != 0xD8) return kErrNoSoi;
    p += 2;
    restart_interval_ = 0;
    while (p + 4 <= end) {
        if (*p++ != 0xFF) return kErrMarker;
        while (p < end && *p == 0xFF) ++p;
        const uint8_t marker = *p++;
        if ((marker >= 0xD0 && marker <= 0xD8) || marker == 0x01) continue;
        const uint16_t len = be16(p);
        const uint8_t* seg = p + 2;
        const uint8_t* next = p + len;
        if (len < 2 || next > end) return kErrMarker;
        switch (marker) {
        case 0xDB: // DQT
            while (seg + 65 <= next) {
                const int pq = seg[0] >> 4, tq = seg[0] & 3;
                ++seg;
                for (int i = 0; i < 64; ++i)
                    qt_[tq][i] = pq ? be16(seg + i * 2) : seg[i];
                seg += pq ? 128 : 64;
            }
            break;
        case 0xC4: // DHT
            while (seg + 17 <= next) {
                const int tc = seg[0] >> 4, th = seg[0] & 3;
                int n = 0;
                for (int i = 0; i < 16; ++i) n += seg[1 + i];
                if (n > 256 || seg + 17 + n > next) return kErrMarker;
                Huffman& h = tc ? ac_[th] : dc_[th];
                if (!h.build(seg + 1, seg + 17, n)) return kErrMarker;
                seg += 17 + n;
            }
            break;
        case 0xC0: { // SOF0
            height_ = be16(seg + 1);
            width_ = be16(seg + 3);
            if (seg[0] != 8 || seg[5] != 3) return kErrMarker;
            for (int i = 0; i < 3; ++i) {
                comp_[i].id = seg[6 + i * 3];
                comp_[i].h = seg[7 + i * 3] >> 4;
                comp_[i].v = seg[7 + i * 3] & 15;
                comp_[i].tq = seg[8 + i * 3] & 3;
            }
            // THP is always 4:2:0 with 16x16 MCUs; the tiled output assumes it.
            if (comp_[0].h != 2 || comp_[0].v != 2 || comp_[1].h != 1 || comp_[1].v != 1 ||
                comp_[2].h != 1 || comp_[2].v != 1 || (width_ & 15) || (height_ & 15) ||
                width_ == 0 || height_ == 0)
                return kErrMarker;
            break;
        }
        case 0xDD: // DRI
            restart_interval_ = be16(seg);
            break;
        case 0xDA: { // SOS: entropy data follows
            const int ns = seg[0];
            if (ns != 3) return kErrMarker;
            for (int i = 0; i < 3; ++i) {
                const uint8_t id = seg[1 + i * 2];
                if (id != comp_[i].id) return kErrMarker; // scan order Y, U, V
                comp_[i].td = seg[2 + i * 2] >> 4 & 3;
                comp_[i].ta = seg[2 + i * 2] & 3;
            }
            scan_ = next;
            end_ = end;
            return 0;
        }
        default:
            if (marker == 0xD9) return kErrMarker; // EOI before any scan
            if (marker == 0xC4 || marker == 0xDB || marker == 0xFE || (marker >= 0xE0 && marker <= 0xEF))
                break;
            return kErrMarker;
        }
        p = next;
    }
    return kErrMarker;
}

void FrameDecoder::decode(uint8_t* y_plane, uint8_t* u_plane, uint8_t* v_plane) {
    BitReader br{scan_, end_};
    br.fill();
    for (Component& c : comp_) c.pred = 0;

    alignas(16) int16_t coef[64];
    alignas(16) uint8_t blk[64];

    auto decode_symbol = [&](const Huffman& h) THP_LAMBDA_INLINE -> int {
        br.fill();
        const uint16_t f = h.fast[br.peek(9)];
        if (f) {
            br.skip(f >> 8);
            return f & 0xFF;
        }
        int len = 10;
        uint32_t code = br.peek(len);
        while (len <= 16 && int32_t(code) > h.maxcode[len]) code = br.peek(++len);
        if (len > 16) { br.skip(16); return 0; } // corrupt data: treat as EOB
        br.skip(len);
        return h.vals[(h.valoff[len] + int(code)) & 0xFF];
    };

    // Decodes one block; returns true when it has AC terms (needs the IDCT),
    // false when only coef[0] is set.
    auto decode_block = [&](Component& c) THP_LAMBDA_INLINE -> bool {
        const uint16_t* q = qt_[c.tq];
        const int t = decode_symbol(dc_[c.td]);
        br.fill();
        c.pred += br.receive_extend(t);
        std::memset(coef, 0, sizeof(coef));
        coef[0] = int16_t(c.pred * q[0]);
        bool ac = false;
        const Huffman& h = ac_[c.ta];
        for (int k = 1; k < 64;) {
            br.fill();
            const int c = h.fast_ac[br.peek(9)];
            if (c) {
                k += (c >> 4) & 15;
                br.skip(c & 15);
                if (k > 63) break;
                coef[kZigzag[k]] = int16_t((c >> 8) * q[k]);
                ac = true;
                ++k;
                continue;
            }
            const int rs = decode_symbol(h);
            const int r = rs >> 4, s = rs & 15;
            if (s == 0) {
                if (r != 15) break;
                k += 16;
                continue;
            }
            k += r;
            if (k > 63) break;
            br.fill();
            coef[kZigzag[k]] = int16_t(br.receive_extend(s) * q[k]);
            ac = true;
            ++k;
        }
        return ac;
    };

    auto emit = [&](Component& c, uint8_t* plane, int width, int x, int y) THP_LAMBDA_INLINE {
        if (decode_block(c)) {
#if defined(__aarch64__) && !defined(NWII_THP_SCALAR)
            idct_block_neon(blk, coef);
#else
            idct_block(blk, coef);
#endif
            store_tiled(plane, width, x, y, blk);
        } else {
            // DC only: the IDCT reduces to ((dc + 4) >> 3) + 128.
            fill_tiled(plane, width, x, y, clamp8(((coef[0] + 4) >> 3) + 128));
        }
    };

    const int mcus_x = width_ / 16, mcus_y = height_ / 16;
    const int cw = width_ / 2;
    int until_restart = restart_interval_;
    for (int my = 0; my < mcus_y; ++my) {
        for (int mx = 0; mx < mcus_x; ++mx) {
            const int x = mx * 16, y = my * 16;
            emit(comp_[0], y_plane, width_, x, y);
            emit(comp_[0], y_plane, width_, x + 8, y);
            emit(comp_[0], y_plane, width_, x, y + 8);
            emit(comp_[0], y_plane, width_, x + 8, y + 8);
            emit(comp_[1], u_plane, cw, mx * 8, my * 8);
            emit(comp_[2], v_plane, cw, mx * 8, my * 8);
            if (restart_interval_ && --until_restart == 0) {
                // The SDK only realigns to a byte and resets the predictors.
                until_restart = restart_interval_;
                br.align();
                for (Component& c : comp_) c.pred = 0;
            }
        }
    }
}

} // namespace nwii::thp
