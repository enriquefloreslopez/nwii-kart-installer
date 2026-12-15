#include "texpack/core.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace nwii::tex {

static uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

// ---------------------------------------------------------------- archives
bool yaz0(const std::vector<uint8_t>& d, std::vector<uint8_t>& out) {
    if (d.size() < 16 || std::memcmp(d.data(), "Yaz0", 4) != 0) {
        out = d;
        return true;
    }
    const size_t size = be32(&d[4]);
    out.clear();
    out.reserve(size);
    size_t p = 16;
    while (out.size() < size) {
        if (p >= d.size()) return false;
        const uint8_t code = d[p++];
        for (int i = 0; i < 8 && out.size() < size; ++i) {
            if (code & (0x80 >> i)) {
                if (p >= d.size()) return false;
                out.push_back(d[p++]);
            } else {
                if (p + 1 >= d.size()) return false;
                const uint8_t b1 = d[p], b2 = d[p + 1];
                p += 2;
                const size_t dist = (size_t(b1 & 0xF) << 8 | b2) + 1;
                size_t n = b1 >> 4;
                if (n == 0) {
                    if (p >= d.size()) return false;
                    n = size_t(d[p++]) + 0x12;
                } else {
                    n += 2;
                }
                if (dist > out.size()) return false;
                for (size_t k = 0; k < n; ++k) out.push_back(out[out.size() - dist]);
            }
        }
    }
    return true;
}

bool u8_list(const std::vector<uint8_t>& d, std::vector<U8Member>& out) {
    out.clear();
    if (d.size() < 16 || be32(&d[0]) != 0x55AA382Du) return false;
    const size_t root = be32(&d[4]);
    if (root + 12 > d.size()) return false;
    const uint32_t n = be32(&d[root + 8]);
    const size_t strtab = root + size_t(n) * 12;
    if (strtab > d.size()) return false;
    auto name_at = [&](uint32_t off) {
        std::string s;
        for (size_t i = strtab + off; i < d.size() && d[i]; ++i) s.push_back(char(d[i]));
        return s;
    };
    std::vector<std::pair<uint32_t, std::string>> dirs;
    for (uint32_t i = 1; i < n; ++i) {
        while (!dirs.empty() && i >= dirs.back().first) dirs.pop_back();
        const uint8_t* e = &d[root + size_t(i) * 12];
        const uint32_t name = uint32_t(e[1]) << 16 | e[2] << 8 | e[3];
        const uint32_t a = be32(e + 4), b = be32(e + 8);
        const std::string full = (dirs.empty() ? std::string() : dirs.back().second) + "/" + name_at(name);
        if (e[0] == 1) {
            dirs.emplace_back(b, full);
        } else {
            if (size_t(a) + b > d.size()) return false;
            bool dup = false;  // a dict in Python: a later duplicate replaces the earlier one in place
            for (auto& m : out)
                if (m.path == full) { m.off = a; m.size = b; dup = true; }
            if (!dup) out.push_back({full, a, b});
        }
    }
    return true;
}

// ---------------------------------------------------------------- GX
struct Block { int bw, bh, bpp; };
static bool block_of(int fmt, Block& b) {
    switch (fmt) {
    case 0: b = {8, 8, 4}; return true;
    case 1: case 2: b = {8, 4, 8}; return true;
    case 3: case 4: case 5: b = {4, 4, 16}; return true;
    case 6: b = {4, 4, 32}; return true;
    case 8: b = {8, 8, 4}; return true;
    case 9: b = {8, 4, 8}; return true;
    case 10: b = {4, 4, 16}; return true;
    case 14: b = {8, 8, 4}; return true;
    default: return false;
    }
}
bool gx_known(int fmt) { Block b; return block_of(fmt, b); }
bool gx_decodable(int fmt) { return (fmt >= 0 && fmt <= 6) || fmt == 14; }
size_t gx_data_size(int w, int h, int fmt) {
    Block b;
    if (!block_of(fmt, b)) return 0;
    return size_t((w + b.bw - 1) / b.bw) * ((h + b.bh - 1) / b.bh) * b.bw * b.bh * b.bpp / 8;
}

uint64_t fnv64(const uint8_t* p, size_t size) {
    uint64_t h = 14695981039346656037ull;
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);  // little-endian hosts only (x86-64, arm64)
        h = (h ^ w) * 1099511628211ull;
    }
    for (; i < size; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

void brres_tex0_race(const uint8_t* d, size_t n, std::vector<TexRef>& out) {
    size_t pos = 0;
    while (true) {
        const uint8_t* hit = nullptr;
        for (size_t i = pos; i + 4 <= n; ++i)
            if (d[i] == 'T' && d[i + 1] == 'E' && d[i + 2] == 'X' && d[i + 3] == '0') { hit = d + i; break; }
        if (!hit) return;
        const size_t i = size_t(hit - d);
        if (i + 0x30 > n) return;
        pos = i + 4;
        const uint32_t doff = be32(d + i + 0x10), noff = be32(d + i + 0x14);
        const int w = be16(d + i + 0x1C), h = be16(d + i + 0x1E);
        const uint32_t fmt = be32(d + i + 0x20), nimg = be32(d + i + 0x24);
        if (!gx_known(int(fmt)) || fmt > 14 || !(w > 0 && w <= 4096 && h > 0 && h <= 4096) || nimg < 1 || nimg > 12)
            continue;
        TexRef t;
        if (noff) {
            for (size_t k = i + noff; k < n && k < i + size_t(noff) + 64 && d[k]; ++k) t.name.push_back(char(d[k]));
        }
        const size_t sz = gx_data_size(w, h, int(fmt));
        if (i + doff + sz > n) continue;
        t.w = w; t.h = h; t.fmt = int(fmt); t.nimg = int(nimg);
        t.raw = d + i + doff; t.size = sz;
        size_t off = i + doff;
        for (uint32_t l = 0; l < nimg; ++l) {
            const int lw = std::max(1, w >> l), lh = std::max(1, h >> l);
            const size_t lsz = gx_data_size(lw, lh, int(fmt));
            if (off + lsz > n) break;
            t.levels.push_back({lw, lh, d + off, lsz});
            off += lsz;
        }
        out.push_back(std::move(t));
    }
}

void brres_tex0_ui(const uint8_t* d, size_t n, std::vector<TexRef>& out) {
    size_t pos = 0;
    while (true) {
        const uint8_t* hit = nullptr;
        for (size_t i = pos; i + 4 <= n; ++i)
            if (d[i] == 'T' && d[i + 1] == 'E' && d[i + 2] == 'X' && d[i + 3] == '0') { hit = d + i; break; }
        if (!hit) return;
        const size_t i = size_t(hit - d);
        if (i + 0x24 > n) return;
        pos = i + 4;
        const uint32_t doff = be32(d + i + 0x10);
        const int w = be16(d + i + 0x1C), h = be16(d + i + 0x1E);
        const uint32_t fmt = be32(d + i + 0x20);
        if (fmt > 14 || !gx_decodable(int(fmt)) || w == 0 || h == 0 || w > 4096 || h > 4096) continue;
        const size_t sz = gx_data_size(w, h, int(fmt));
        for (size_t cand : {i + size_t(doff), size_t(doff)}) {
            if (cand + sz <= n) {
                TexRef t;
                t.w = w; t.h = h; t.fmt = int(fmt); t.raw = d + cand; t.size = sz;
                t.levels.push_back({w, h, t.raw, sz});
                out.push_back(std::move(t));
                break;
            }
        }
    }
}

void tpl_images(const uint8_t* d, size_t n, std::vector<TexRef>& out) {
    if (n < 12) return;
    const uint32_t cnt = be32(d + 4), tab = be32(d + 8);
    for (uint32_t i = 0; i < cnt; ++i) {
        if (size_t(tab) + 8 * i + 8 > n) break;
        const uint32_t ih = be32(d + tab + 8 * i);
        if (ih == 0 || size_t(ih) + 12 > n) continue;
        const int h = be16(d + ih), w = be16(d + ih + 2);
        const uint32_t fmt = be32(d + ih + 4), off = be32(d + ih + 8);
        if (fmt > 14 || !gx_known(int(fmt))) continue;
        const size_t sz = gx_data_size(w, h, int(fmt));
        if (size_t(off) + sz <= n) {
            TexRef t;
            t.w = w; t.h = h; t.fmt = int(fmt); t.raw = d + off; t.size = sz;
            t.levels.push_back({w, h, t.raw, sz});
            out.push_back(std::move(t));
        }
    }
}

std::vector<uint8_t> gx_decode(const uint8_t* raw, int w, int h, int fmt) {
    std::vector<uint8_t> o(size_t(w) * h * 4, 0);
    auto put = [&](int x, int y, int r, int g, int b, int a) {
        if (x >= w || y >= h) return;
        uint8_t* p = &o[(size_t(y) * w + x) * 4];
        p[0] = uint8_t(r); p[1] = uint8_t(g); p[2] = uint8_t(b); p[3] = uint8_t(a);
    };
    Block b;
    if (!block_of(fmt, b)) return o;
    const int bx_n = (w + b.bw - 1) / b.bw, by_n = (h + b.bh - 1) / b.bh;
    const size_t bbytes = size_t(b.bw) * b.bh * b.bpp / 8;
    for (int by = 0; by < by_n; ++by)
        for (int bx = 0; bx < bx_n; ++bx) {
            const uint8_t* blk = raw + (size_t(by) * bx_n + bx) * bbytes;
            const int x0 = bx * b.bw, y0 = by * b.bh;
            if (fmt == 14) {
                for (int s = 0; s < 4; ++s) {
                    const uint8_t* sb = blk + s * 8;
                    const int c0 = sb[0] << 8 | sb[1], c1 = sb[2] << 8 | sb[3];
                    int pal[4][4];
                    auto rgb = [](int c, int* p) {
                        p[0] = ((c >> 11) & 31) * 255 / 31;
                        p[1] = ((c >> 5) & 63) * 255 / 63;
                        p[2] = (c & 31) * 255 / 31;
                    };
                    rgb(c0, pal[0]); rgb(c1, pal[1]);
                    pal[0][3] = pal[1][3] = pal[2][3] = 255;
                    for (int k = 0; k < 3; ++k) {
                        if (c0 > c1) {
                            pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3;
                            pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3;
                        } else {
                            pal[2][k] = (pal[0][k] + pal[1][k]) / 2;
                            pal[3][k] = 0;
                        }
                    }
                    pal[3][3] = c0 > c1 ? 255 : 0;
                    const int sx = x0 + (s & 1) * 4, sy = y0 + (s >> 1) * 4;
                    for (int r = 0; r < 4; ++r)
                        for (int c = 0; c < 4; ++c) {
                            const int ix = (sb[4 + r] >> (6 - 2 * c)) & 3;
                            put(sx + c, sy + r, pal[ix][0], pal[ix][1], pal[ix][2], pal[ix][3]);
                        }
                }
                continue;
            }
            for (int ly = 0; ly < b.bh; ++ly)
                for (int lx = 0; lx < b.bw; ++lx) {
                    const int i = ly * b.bw + lx, x = x0 + lx, y = y0 + ly;
                    switch (fmt) {
                    case 0: {
                        const int byte = blk[i / 2];
                        const int v = ((lx & 1) ? (byte & 0xF) : (byte >> 4)) * 255 / 15;
                        put(x, y, v, v, v, v);
                        break;
                    }
                    case 1: put(x, y, blk[i], blk[i], blk[i], blk[i]); break;
                    case 2: {
                        const int v = blk[i], a = (v >> 4) * 255 / 15, l = (v & 15) * 255 / 15;
                        put(x, y, l, l, l, a);
                        break;
                    }
                    case 3: put(x, y, blk[2 * i + 1], blk[2 * i + 1], blk[2 * i + 1], blk[2 * i]); break;
                    case 4: {
                        const int v = blk[2 * i] << 8 | blk[2 * i + 1];
                        put(x, y, ((v >> 11) & 31) * 255 / 31, ((v >> 5) & 63) * 255 / 63, (v & 31) * 255 / 31, 255);
                        break;
                    }
                    case 5: {
                        const int v = blk[2 * i] << 8 | blk[2 * i + 1];
                        if (v & 0x8000)
                            put(x, y, ((v >> 10) & 31) * 255 / 31, ((v >> 5) & 31) * 255 / 31, (v & 31) * 255 / 31, 255);
                        else
                            put(x, y, ((v >> 8) & 15) * 255 / 15, ((v >> 4) & 15) * 255 / 15, (v & 15) * 255 / 15,
                                ((v >> 12) & 7) * 255 / 7);
                        break;
                    }
                    case 6:
                        put(x, y, blk[2 * i + 1], blk[32 + 2 * i], blk[32 + 2 * i + 1], blk[2 * i]);
                        break;
                    default: break;
                    }
                }
        }
    return o;
}

// ---------------------------------------------------------------- resample
int pyround(double v) { return int(std::nearbyint(v)); }

static double sinc(double x) {
    if (x == 0.0) return 1.0;
    x *= 3.14159265358979323846;
    return std::sin(x) / x;
}
static double lanczos(double x) { return (-3.0 <= x && x < 3.0) ? sinc(x) * sinc(x / 3) : 0.0; }
static double bilinear(double x) {
    if (x < 0.0) x = -x;
    return x < 1.0 ? 1.0 - x : 0.0;
}

struct Coeffs {
    int ksize = 0;
    std::vector<int> bounds;  // xmin, count
    std::vector<double> k;
};
static Coeffs precompute(int in_size, int out_size, Filter f) {
    const double support0 = f == Filter::Lanczos ? 3.0 : 1.0;
    double (*fn)(double) = f == Filter::Lanczos ? lanczos : bilinear;
    Coeffs c;
    const double scale = double(in_size) / out_size;
    double filterscale = scale < 1.0 ? 1.0 : scale;
    const double support = support0 * filterscale;
    c.ksize = int(std::ceil(support)) * 2 + 1;
    c.bounds.resize(size_t(out_size) * 2);
    c.k.assign(size_t(out_size) * c.ksize, 0.0);
    for (int xx = 0; xx < out_size; ++xx) {
        const double center = (xx + 0.5) * scale;
        double ww = 0.0;
        const double ss = 1.0 / filterscale;
        int xmin = int(center - support + 0.5);
        if (xmin < 0) xmin = 0;
        int xmax = int(center + support + 0.5);
        if (xmax > in_size) xmax = in_size;
        xmax -= xmin;
        double* k = &c.k[size_t(xx) * c.ksize];
        for (int x = 0; x < xmax; ++x) {
            const double w = fn((x + xmin - center + 0.5) * ss);
            k[x] = w;
            ww += w;
        }
        for (int x = 0; x < xmax; ++x)
            if (ww != 0.0) k[x] /= ww;
        c.bounds[size_t(xx) * 2] = xmin;
        c.bounds[size_t(xx) * 2 + 1] = xmax;
    }
    return c;
}

Img pil_resize_f(const Img& in, int nw, int nh, Filter f) {
    const int C = in.c;
    Img cur = in;
    if (nw != in.w) {
        const Coeffs k = precompute(in.w, nw, f);
        Img t(nw, cur.h, C);
        for (int y = 0; y < cur.h; ++y)
            for (int xx = 0; xx < nw; ++xx) {
                const int xmin = k.bounds[2 * xx], cnt = k.bounds[2 * xx + 1];
                const double* kk = &k.k[size_t(xx) * k.ksize];
                for (int ch = 0; ch < C; ++ch) {
                    double ss = 0.0;
                    for (int x = 0; x < cnt; ++x) ss += double(cur.px(x + xmin, y)[ch]) * kk[x];
                    t.px(xx, y)[ch] = float(ss);
                }
            }
        cur = std::move(t);
    }
    if (nh != in.h) {
        const Coeffs k = precompute(in.h, nh, f);
        Img t(cur.w, nh, C);
        for (int yy = 0; yy < nh; ++yy) {
            const int ymin = k.bounds[2 * yy], cnt = k.bounds[2 * yy + 1];
            const double* kk = &k.k[size_t(yy) * k.ksize];
            for (int x = 0; x < cur.w; ++x)
                for (int ch = 0; ch < C; ++ch) {
                    double ss = 0.0;
                    for (int y = 0; y < cnt; ++y) ss += double(cur.px(x, y + ymin)[ch]) * kk[y];
                    t.px(x, yy)[ch] = float(ss);
                }
        }
        cur = std::move(t);
    }
    return cur;
}

static constexpr int kPrec = 32 - 8 - 2;
static std::vector<int32_t> normalize8(const Coeffs& c) {
    std::vector<int32_t> o(c.k.size());
    for (size_t i = 0; i < c.k.size(); ++i)
        o[i] = c.k[i] < 0 ? int32_t(-0.5 + c.k[i] * (1 << kPrec)) : int32_t(0.5 + c.k[i] * (1 << kPrec));
    return o;
}
static uint8_t clip8(int32_t v) {
    if (v >= (1 << kPrec << 8)) return 255;
    if (v <= 0) return 0;
    return uint8_t(v >> kPrec);
}

std::vector<uint8_t> pil_resize_u8(const uint8_t* in, int w, int h, int C, int nw, int nh, Filter f) {
    std::vector<uint8_t> cur(in, in + size_t(w) * h * C);
    int cw = w;
    if (nw != w) {
        const Coeffs k = precompute(w, nw, f);
        const auto kk = normalize8(k);
        std::vector<uint8_t> t(size_t(nw) * h * C);
        for (int y = 0; y < h; ++y)
            for (int xx = 0; xx < nw; ++xx) {
                const int xmin = k.bounds[2 * xx], cnt = k.bounds[2 * xx + 1];
                const int32_t* kp = &kk[size_t(xx) * k.ksize];
                for (int ch = 0; ch < C; ++ch) {
                    int32_t ss = 1 << (kPrec - 1);
                    for (int x = 0; x < cnt; ++x) ss += int32_t(cur[(size_t(y) * cw + x + xmin) * C + ch]) * kp[x];
                    t[(size_t(y) * nw + xx) * C + ch] = clip8(ss);
                }
            }
        cur.swap(t);
        cw = nw;
    }
    if (nh != h) {
        const Coeffs k = precompute(h, nh, f);
        const auto kk = normalize8(k);
        std::vector<uint8_t> t(size_t(cw) * nh * C);
        for (int yy = 0; yy < nh; ++yy) {
            const int ymin = k.bounds[2 * yy], cnt = k.bounds[2 * yy + 1];
            const int32_t* kp = &kk[size_t(yy) * k.ksize];
            for (int x = 0; x < cw; ++x)
                for (int ch = 0; ch < C; ++ch) {
                    int32_t ss = 1 << (kPrec - 1);
                    for (int y = 0; y < cnt; ++y) ss += int32_t(cur[(size_t(y + ymin) * cw + x) * C + ch]) * kp[y];
                    t[(size_t(yy) * cw + x) * C + ch] = clip8(ss);
                }
        }
        cur.swap(t);
    }
    return cur;
}

std::vector<uint8_t> pil_resize_rgba(const uint8_t* in, int w, int h, int nw, int nh, Filter f) {
    std::vector<uint8_t> pm(in, in + size_t(w) * h * 4);
    for (size_t i = 0; i < pm.size(); i += 4) {  // rgba2rgbA (MULDIV255)
        const unsigned a = pm[i + 3];
        if (a == 255) continue;
        for (int k = 0; k < 3; ++k) {
            const unsigned t = pm[i + k] * a + 128;
            pm[i + k] = uint8_t((t + (t >> 8)) >> 8);
        }
    }
    auto o = pil_resize_u8(pm.data(), w, h, 4, nw, nh, f);
    for (size_t i = 0; i < o.size(); i += 4) {  // rgbA2rgba
        const unsigned a = o[i + 3];
        if (a == 255 || a == 0) continue;
        for (int k = 0; k < 3; ++k) {
            const unsigned v = (255u * o[i + k] + a / 2) / a;  // Pillow: CLIP8 of the rounded ratio
            o[i + k] = uint8_t(v > 255 ? 255 : v);
        }
    }
    return o;
}

}  // namespace nwii::tex
