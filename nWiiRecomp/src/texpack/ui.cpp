// Port of tools/texpack/upscale.py (default, non-legacy mode): budget
// classifier, scale map, SDF alpha for hard edges, Pillow 8-bit resizes.
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <unordered_set>

#include "texpack/pipeline.h"

namespace nwii::tex {
namespace {

struct Analysis {
    double std = 0, edge = 0;
    size_t ncol = 0;
    int bucket = 0;  // 0..2
    int cls = 0;     // 0 skip, 1 hard, 2 soft
};

Analysis analyze(const std::vector<uint8_t>& rgba, int w, int h) {
    Analysis r;
    const size_t n = size_t(w) * h;
    for (int c = 0; c < 4; ++c) {
        double m = 0.0;
        for (size_t i = 0; i < n; ++i) m += rgba[i * 4 + c];
        m /= double(n);
        double v = 0.0;
        for (size_t i = 0; i < n; ++i) v += (rgba[i * 4 + c] - m) * (rgba[i * 4 + c] - m);
        r.std = std::max(r.std, std::sqrt(v / double(n)));
    }
    if (h > 1 || w > 1) {
        std::vector<uint8_t> em(n, 0);
        auto diff = [&](size_t i, size_t j) {
            int mx = 0;
            for (int c = 0; c < 4; ++c) mx = std::max(mx, std::abs(int(rgba[i * 4 + c]) - int(rgba[j * 4 + c])));
            return mx > 24;
        };
        for (int y = 0; y < h; ++y)
            for (int x = 0; x + 1 < w; ++x)
                if (diff(size_t(y) * w + x + 1, size_t(y) * w + x)) em[size_t(y) * w + x] = 1;
        for (int y = 0; y + 1 < h; ++y)
            for (int x = 0; x < w; ++x)
                if (diff(size_t(y + 1) * w + x, size_t(y) * w + x)) em[size_t(y) * w + x] = 1;
        size_t e = 0;
        for (auto v : em) e += v;
        r.edge = double(e) / double(n);
    }
    std::unordered_set<uint32_t> cols;
    for (size_t i = 0; i < n; ++i)
        cols.insert(uint32_t(rgba[i * 4]) | rgba[i * 4 + 1] << 8 | rgba[i * 4 + 2] << 16 | uint32_t(rgba[i * 4 + 3]) << 24);
    r.ncol = cols.size();
    const int ms = std::max(w, h);
    r.bucket = ms <= 64 ? 0 : (ms <= 256 ? 1 : 2);
    const bool flat = r.std < 6.0 && r.edge < 0.02;
    const bool tiny_grad = r.bucket == 0 && r.std < 20.0 && r.ncol < 48;
    if (flat || tiny_grad) r.cls = 0;
    else if (r.edge > 0.22 && r.ncol < 128) r.cls = 1;
    else r.cls = 2;
    return r;
}

// Felzenszwalb 1-D squared distance transform (upscale.py _edt1d).
void edt1d(const double* d, int n, double* out, std::vector<int>& v, std::vector<double>& z) {
    v.assign(size_t(n), 0);
    z.assign(size_t(n) + 1, 0.0);
    int k = 0;
    v[0] = 0;
    z[0] = -std::numeric_limits<double>::infinity();
    z[1] = std::numeric_limits<double>::infinity();
    for (int q = 1; q < n; ++q) {
        double s;
        while (true) {
            s = ((d[q] + double(q) * q) - (d[v[k]] + double(v[k]) * v[k])) / (2.0 * q - 2.0 * v[k]);
            if (s <= z[k]) --k;
            else break;
        }
        ++k;
        v[k] = q;
        z[k] = s;
        z[k + 1] = std::numeric_limits<double>::infinity();
    }
    k = 0;
    for (int q = 0; q < n; ++q) {
        while (z[k + 1] < q) ++k;
        const double dx = q - v[k];
        out[q] = d[v[k]] + dx * dx;
    }
}

std::vector<double> edt2d(const std::vector<uint8_t>& bin, int w, int h) {
    const double big = double(h) * h + double(w) * w + 1.0;
    std::vector<double> d0(bin.size()), d(bin.size()), o(bin.size());
    for (size_t i = 0; i < bin.size(); ++i) d0[i] = bin[i] ? 0.0 : big;
    std::vector<int> v;
    std::vector<double> z, col(static_cast<size_t>(h)), colo(static_cast<size_t>(h)), row(static_cast<size_t>(w)), rowo(static_cast<size_t>(w));
    for (int x = 0; x < w; ++x) {
        for (int y = 0; y < h; ++y) col[y] = d0[size_t(y) * w + x];
        edt1d(col.data(), h, colo.data(), v, z);
        for (int y = 0; y < h; ++y) d[size_t(y) * w + x] = colo[y];
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) row[x] = d[size_t(y) * w + x];
        edt1d(row.data(), w, rowo.data(), v, z);
        for (int x = 0; x < w; ++x) o[size_t(y) * w + x] = std::sqrt(rowo[x]);
    }
    return o;
}

std::vector<double> compute_sdf(const std::vector<double>& a, int w, int h) {
    const size_t n = a.size();
    std::vector<uint8_t> in(n), out(n);
    bool all_in = true, none_in = true;
    for (size_t i = 0; i < n; ++i) {
        in[i] = a[i] >= 0.5;
        out[i] = !in[i];
        all_in &= bool(in[i]);
        none_in &= !in[i];
    }
    if (all_in) return std::vector<double>(n, 1.0);
    if (none_in) return std::vector<double>(n, -1.0);
    const auto d_out = edt2d(out, w, h), d_in = edt2d(in, w, h);
    std::vector<double> s(n);
    for (size_t i = 0; i < n; ++i) s[i] = in[i] ? d_out[i] : -d_in[i];
    return s;
}

// pil_resize(): float [0,1] -> uint8 -> Pillow 8-bit resize -> float.
std::vector<double> pil_resize01(const std::vector<double>& x, int w, int h, int c, int nw, int nh, Filter f) {
    std::vector<uint8_t> u(x.size());
    for (size_t i = 0; i < x.size(); ++i) u[i] = uint8_t(std::min(std::max(x[i], 0.0), 1.0) * 255.0 + 0.5);
    const auto r = pil_resize_u8(u.data(), w, h, c, nw, nh, f);
    std::vector<double> o(r.size());
    for (size_t i = 0; i < r.size(); ++i) o[i] = r[i] / 255.0;
    return o;
}

}  // namespace

bool ui_wanted(const std::vector<uint8_t>& rgba, int w, int h) { return analyze(rgba, w, h).cls != 0; }

UiResult ui_process(const TexRef& t) {
    UiResult r;
    const int w = t.w, h = t.h;
    if (w < 1 || h < 1 || !gx_decodable(t.fmt)) return r;
    const auto rgba = gx_decode(t.raw, w, h, t.fmt);
    const Analysis an = analyze(rgba, w, h);
    if (an.cls == 0) return r;
    static const double kScale[2][3] = {{3.0, 2.0, 1.5}, {2.0, 1.5, 1.5}};
    const double s = kScale[an.cls - 1][an.bucket];
    int nw = std::min(pyround(w * s), 3 * w), nh = std::min(pyround(h * s), 3 * h);
    nw = std::max(w, nw);
    nh = std::max(h, nh);

    const size_t n = size_t(w) * h, nn = size_t(nw) * nh;
    r.img.w = nw;
    r.img.h = nh;
    r.img.rgba.resize(nn * 4);
    if (nw == w && nh == h) {
        r.img.rgba = rgba;
    } else {
        std::vector<double> a(n), rgb(n * 3), premul(n * 3);
        for (size_t i = 0; i < n; ++i) {
            a[i] = rgba[i * 4 + 3] / 255.0;
            for (int c = 0; c < 3; ++c) rgb[i * 3 + c] = rgba[i * 4 + c] / 255.0;
        }
        // inpaint_opaque(rgb, a, iters=4)
        std::vector<double> fill = rgb;
        {
            std::vector<uint8_t> op(n);
            for (size_t i = 0; i < n; ++i) op[i] = a[i] > 0.5;
            static const int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
            for (int it = 0; it < 4; ++it)
                for (const auto& d : dirs) {
                    const auto snap = op;
                    const auto fs = fill;
                    for (int y = 0; y < h; ++y)
                        for (int x = 0; x < w; ++x) {
                            const int sy = y - d[0], sx = x - d[1];
                            if (sy < 0 || sy >= h || sx < 0 || sx >= w) continue;
                            const size_t i = size_t(y) * w + x, si = size_t(sy) * w + sx;
                            if (!snap[i] && snap[si]) {
                                for (int c = 0; c < 3; ++c) fill[i * 3 + c] = fs[si * 3 + c];
                                op[i] = 1;
                            }
                        }
                }
        }
        size_t soft = 0;
        for (size_t i = 0; i < n; ++i) soft += (a[i] > 0.094 && a[i] < 0.910);
        const double soft_frac = double(soft) / double(n);
        for (size_t i = 0; i < n; ++i)
            for (int c = 0; c < 3; ++c) premul[i * 3 + c] = rgb[i * 3 + c] * a[i];
        const auto premul_up = pil_resize01(premul, w, h, 3, nw, nh, Filter::Lanczos);
        std::vector<double> a_up;
        if (soft_frac > 0.30) {
            a_up = pil_resize01(a, w, h, 1, nw, nh, Filter::Lanczos);
        } else {
            const auto sdf = compute_sdf(a, w, h);
            double smin = sdf[0], smax = sdf[0];
            for (double v : sdf) { smin = std::min(smin, v); smax = std::max(smax, v); }
            const double span = std::max(smax - smin, 1e-6);
            std::vector<double> sn(n);
            for (size_t i = 0; i < n; ++i) sn[i] = (sdf[i] - smin) / span;
            auto su = pil_resize01(sn, w, h, 1, nw, nh, Filter::Bilinear);
            const double eff = std::max(double(nw) / w, double(nh) / h);
            const double edge_w = 1.0 / (2.0 * eff);
            a_up.resize(nn);
            for (size_t i = 0; i < nn; ++i) {
                const double sv = smin + su[i] * span;
                double tt = std::min(std::max((sv / edge_w + 1.0) / 2.0, 0.0), 1.0);
                a_up[i] = tt * tt * (3.0 - 2.0 * tt);
            }
        }
        std::vector<double> fill_up;
        for (size_t i = 0; i < nn; ++i)
            if (a_up[i] < 0.01) { fill_up = pil_resize01(fill, w, h, 3, nw, nh, Filter::Lanczos); break; }
        for (size_t i = 0; i < nn; ++i) {
            const double as = std::max(a_up[i], 1e-4);
            for (int c = 0; c < 3; ++c) {
                double v = std::min(std::max(premul_up[i * 3 + c] / as, 0.0), 1.0);
                if (a_up[i] < 0.01) v = fill_up[i * 3 + c];
                r.img.rgba[i * 4 + c] = uint8_t(v * 255.0 + 0.5);
            }
            r.img.rgba[i * 4 + 3] = uint8_t(a_up[i] * 255.0 + 0.5);
        }
    }
    r.skip = false;
    // astc_cfg[(cls, bucket)]
    AstcSpec& sp = r.spec;
    static const int kBlock[2][3] = {{4, 5, 6}, {5, 6, 8}};
    static const float kQual[2][3] = {{98.f, 98.f, 60.f}, {60.f, 60.f, 60.f}};
    static const bool kPerc[2][3] = {{true, true, true}, {true, true, false}};
    sp.bx = sp.by = kBlock[an.cls - 1][an.bucket];
    sp.quality = kQual[an.cls - 1][an.bucket];
    sp.perceptual = kPerc[an.cls - 1][an.bucket];
    bool opaque = true;
    for (size_t i = 0; i < n; ++i) opaque &= rgba[i * 4 + 3] == 255;
    sp.rgb1 = opaque;
    return r;
}

}  // namespace nwii::tex
