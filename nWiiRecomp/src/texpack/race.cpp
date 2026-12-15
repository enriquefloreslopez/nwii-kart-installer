// Port of local/texwork/upscale3d.py (process, mip_chain, classify,
// handmade_mips): same float32 math and Pillow Lanczos.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <regex>

#include "texpack/pipeline.h"

namespace nwii::tex {
namespace {

bool is_palette(int f) { return f == 8 || f == 9 || f == 10; }
bool is_mono(int f) { return f >= 0 && f <= 3; }

// --- padding / filters (numpy pad 'wrap' = periodic, 'edge' = clamp)
inline int map_idx(int i, int n, bool wrap) {
    if (wrap) return ((i % n) + n) % n;
    return i < 0 ? 0 : (i >= n ? n - 1 : i);
}
Img pad(const Img& x, int p, bool wx, bool wy) {
    Img o(x.w + 2 * p, x.h + 2 * p, x.c);
    for (int y = 0; y < o.h; ++y) {
        const int sy = map_idx(y - p, x.h, wy);
        for (int xx = 0; xx < o.w; ++xx) {
            const int sx = map_idx(xx - p, x.w, wx);
            std::copy_n(x.px(sx, sy), x.c, o.px(xx, y));
        }
    }
    return o;
}

Img resize_f(const Img& x, int nw, int nh, bool wx, bool wy, int P = 4) {
    const double sx = double(nw) / x.w, sy = double(nh) / x.h;
    const Img xp = pad(x, P, wx, wy);
    const int pw = pyround((x.w + 2 * P) * sx), ph = pyround((x.h + 2 * P) * sy);
    const int ox = pyround(P * sx), oy = pyround(P * sy);
    const Img r = pil_resize_f(xp, pw, ph, Filter::Lanczos);
    Img o(nw, nh, x.c);
    for (int y = 0; y < nh; ++y)
        for (int xx = 0; xx < nw; ++xx) {
            const int ry = std::min(oy + y, r.h - 1), rx = std::min(ox + xx, r.w - 1);
            std::copy_n(r.px(rx, ry), x.c, o.px(xx, y));
        }
    return o;
}

Img blur5(const Img& x, bool wx, bool wy) {
    static const float k[5] = {1.f / 16, 4.f / 16, 6.f / 16, 4.f / 16, 1.f / 16};
    const Img xp = pad(x, 2, wx, wy);
    Img t(xp.w, x.h, x.c);
    for (int y = 0; y < x.h; ++y)
        for (int xx = 0; xx < xp.w; ++xx)
            for (int c = 0; c < x.c; ++c) {
                float s = 0.f;
                for (int i = 0; i < 5; ++i) s += k[i] * xp.px(xx, y + i)[c];
                t.px(xx, y)[c] = s;
            }
    Img o(x.w, x.h, x.c);
    for (int y = 0; y < x.h; ++y)
        for (int xx = 0; xx < x.w; ++xx)
            for (int c = 0; c < x.c; ++c) {
                float s = 0.f;
                for (int i = 0; i < 5; ++i) s += k[i] * t.px(xx + i, y)[c];
                o.px(xx, y)[c] = s;
            }
    return o;
}

Img blur3(const Img& x, bool wx, bool wy) {
    const Img xp = pad(x, 1, wx, wy);
    Img t(xp.w, x.h, x.c), o(x.w, x.h, x.c);
    for (int y = 0; y < x.h; ++y)
        for (int xx = 0; xx < xp.w; ++xx)
            for (int c = 0; c < x.c; ++c)
                t.px(xx, y)[c] = 0.25f * xp.px(xx, y)[c] + 0.5f * xp.px(xx, y + 1)[c] + 0.25f * xp.px(xx, y + 2)[c];
    for (int y = 0; y < x.h; ++y)
        for (int xx = 0; xx < x.w; ++xx)
            for (int c = 0; c < x.c; ++c)
                o.px(xx, y)[c] = 0.25f * t.px(xx, y)[c] + 0.5f * t.px(xx + 1, y)[c] + 0.25f * t.px(xx + 2, y)[c];
    return o;
}

void nbr_minmax(const Img& x, bool wx, bool wy, Img& lo, Img& hi) {
    const Img xp = pad(x, 1, wx, wy);
    lo = Img(x.w, x.h, x.c);
    hi = Img(x.w, x.h, x.c);
    for (int y = 0; y < x.h; ++y)
        for (int xx = 0; xx < x.w; ++xx)
            for (int c = 0; c < x.c; ++c) {
                float mn = xp.px(xx, y)[c], mx = mn;
                for (int dy = 0; dy < 3; ++dy)
                    for (int dx = 0; dx < 3; ++dx) {
                        const float v = xp.px(xx + dx, y + dy)[c];
                        mn = std::min(mn, v);
                        mx = std::max(mx, v);
                    }
                lo.px(xx, y)[c] = mn;
                hi.px(xx, y)[c] = mx;
            }
}

Img up_nearest(const Img& x, int nw, int nh) {
    Img o(nw, nh, x.c);
    for (int y = 0; y < nh; ++y)
        for (int xx = 0; xx < nw; ++xx)
            std::copy_n(x.px(int(int64_t(xx) * x.w / nw), int(int64_t(y) * x.h / nh)), x.c, o.px(xx, y));
    return o;
}

Img box_down(const Img& x0) {
    const Img* x = &x0;
    Img tmp;
    if (x0.h == 1 || x0.w == 1) {  // duplicate the single row/column
        tmp = Img(x0.w == 1 ? 2 : x0.w, x0.h == 1 ? 2 : x0.h, x0.c);
        for (int y = 0; y < tmp.h; ++y)
            for (int xx = 0; xx < tmp.w; ++xx)
                std::copy_n(x0.px(std::min(xx, x0.w - 1), std::min(y, x0.h - 1)), x0.c, tmp.px(xx, y));
        x = &tmp;
    }
    const int h2 = std::max(1, x0.h / 2), w2 = std::max(1, x0.w / 2);
    Img o(w2, h2, x0.c);
    for (int y = 0; y < h2; ++y)
        for (int xx = 0; xx < w2; ++xx)
            for (int c = 0; c < x0.c; ++c)
                o.px(xx, y)[c] = 0.25f * (((x->px(2 * xx, 2 * y)[c] + x->px(2 * xx, 2 * y + 1)[c]) +
                                           x->px(2 * xx + 1, 2 * y)[c]) + x->px(2 * xx + 1, 2 * y + 1)[c]);
    return o;
}

// Nearest opaque colour into transparent texels (upscale.py inpaint_opaque).
Img inpaint_opaque(const Img& rgb, const std::vector<float>& alpha, int iters) {
    Img out = rgb;
    const int w = rgb.w, h = rgb.h;
    std::vector<uint8_t> op(size_t(w) * h);
    for (size_t i = 0; i < op.size(); ++i) op[i] = alpha[i] > 0.5f;
    static const int dirs[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    for (int it = 0; it < iters; ++it)
        for (const auto& d : dirs) {
            const int dy = d[0], dx = d[1];
            const std::vector<uint8_t> snap = op;
            const Img rsnap = out;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const int sy = y - dy, sx = x - dx;
                    if (sy < 0 || sy >= h || sx < 0 || sx >= w) continue;
                    const size_t i = size_t(y) * w + x, si = size_t(sy) * w + sx;
                    if (!snap[i] && snap[si]) {
                        std::copy_n(rsnap.px(sx, sy), rgb.c, out.px(x, y));
                        op[i] = 1;
                    }
                }
        }
    return out;
}

bool tiles(const std::vector<float>& col, int w, int h, bool along_x) {
    double d = 0.0, seam = 0.0;
    size_t nd = 0;
    if (along_x) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x + 1 < w; ++x, ++nd) d += std::fabs(col[size_t(y) * w + x + 1] - col[size_t(y) * w + x]);
        for (int y = 0; y < h; ++y) seam += std::fabs(col[size_t(y) * w] - col[size_t(y) * w + w - 1]);
        seam /= h;
    } else {
        for (int y = 0; y + 1 < h; ++y)
            for (int x = 0; x < w; ++x, ++nd) d += std::fabs(col[size_t(y + 1) * w + x] - col[size_t(y) * w + x]);
        for (int x = 0; x < w; ++x) seam += std::fabs(col[x] - col[size_t(h - 1) * w + x]);
        seam /= w;
    }
    d = nd ? d / double(nd) : std::nan("");
    return seam <= 1.5 * d + 0.01;
}

bool skip_name(const std::string& name) {
    static const std::regex rx(R"((kage|shadow|hikari|glow|_ind|ind(mip)?$|^ef_|ramp|grad|spec|env|^lm_|_lm\b|mask))",
                               std::regex::icase | std::regex::ECMAScript);
    return std::regex_search(name, rx);
}

void classify(const std::string& name, int w, int h, int fmt, const std::vector<uint8_t>& rgba, std::string& cls,
              std::string& why) {
    cls = "skip";
    if (is_palette(fmt)) { why = "palette format"; return; }
    if (std::min(w, h) < 8) { why = "tiny"; return; }
    if (skip_name(name)) { why = "name hint"; return; }
    const size_t n = size_t(w) * h;
    double mx_std = 0.0;
    for (int c = 0; c < 4; ++c) {
        double m = 0.0;
        for (size_t i = 0; i < n; ++i) m += rgba[i * 4 + c];
        m /= double(n);
        double v = 0.0;
        for (size_t i = 0; i < n; ++i) v += (rgba[i * 4 + c] - m) * (rgba[i * 4 + c] - m);
        mx_std = std::max(mx_std, std::sqrt(v / double(n)));
    }
    if (mx_std < 4.0) { why = "flat"; return; }
    double d0 = 0.0, d1 = 0.0;
    for (int y = 0; y + 1 < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 4; ++c)
                d0 += std::abs(int(rgba[((size_t(y) + 1) * w + x) * 4 + c]) - int(rgba[(size_t(y) * w + x) * 4 + c]));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x + 1 < w; ++x)
            for (int c = 0; c < 4; ++c)
                d1 += std::abs(int(rgba[(size_t(y) * w + x + 1) * 4 + c]) - int(rgba[(size_t(y) * w + x) * 4 + c]));
    d0 /= double(h - 1) * w * 4;
    d1 /= double(h) * (w - 1) * 4;
    if (std::min(d0, d1) < 0.15) { why = "1-D ramp/gradient"; return; }
    int amin = 255;
    size_t soft = 0, low = 0;
    for (size_t i = 0; i < n; ++i) {
        const int a = rgba[i * 4 + 3];
        amin = std::min(amin, a);
        soft += (a > 24 && a < 232);
        low += (a <= 24);
    }
    why.clear();
    if (amin == 255) { cls = is_mono(fmt) ? "mono" : "opaque"; return; }
    if (double(soft) / double(n) < 0.04 && low) { cls = "cutout"; return; }
    cls = "blend";
}

Img to_float(const std::vector<uint8_t>& rgba, int w, int h) {
    Img f(w, h, 4);
    for (size_t i = 0; i < f.d.size(); ++i) f.d[i] = float(rgba[i]) / 255.0f;
    return f;
}

OutImage to_u8(const Img& x) {  // to_png: (clip(x,0,1)*255+0.5).astype(uint8)
    OutImage o;
    o.w = x.w; o.h = x.h;
    o.rgba.resize(x.d.size());
    for (size_t i = 0; i < x.d.size(); ++i) {
        const float v = std::min(std::max(x.d[i], 0.f), 1.f) * 255.f + 0.5f;
        o.rgba[i] = uint8_t(v);
    }
    return o;
}

Img channels(const Img& x, int c0, int n) {
    Img o(x.w, x.h, n);
    for (size_t i = 0, e = size_t(x.w) * x.h; i < e; ++i)
        for (int k = 0; k < n; ++k) o.d[i * n + k] = x.d[i * x.c + c0 + k];
    return o;
}

void deblock_cmpr(Img& rgb, const std::vector<uint8_t>& opaque) {
    const int w = rgb.w, h = rgb.h;
    auto edge = [&](float* p, float* q, bool m) {
        float d[3];
        float mx = 0.f;
        for (int c = 0; c < 3; ++c) { d[c] = q[c] - p[c]; mx = std::max(mx, std::fabs(d[c])); }
        if (!(double(mx) < 20.0 / 255.0) || !m) return;
        for (int c = 0; c < 3; ++c) {
            const float dd = d[c] * 0.25f;
            p[c] = p[c] + dd;
            q[c] = q[c] - dd;
        }
    };
    for (int b = 4; b < w; b += 4)  // axis 1 (columns) first
        for (int y = 0; y < h; ++y)
            edge(rgb.px(b - 1, y), rgb.px(b, y), opaque[size_t(y) * w + b - 1] && opaque[size_t(y) * w + b]);
    for (int b = 4; b < h; b += 4)
        for (int x = 0; x < w; ++x)
            edge(rgb.px(x, b - 1), rgb.px(x, b), opaque[size_t(b - 1) * w + x] && opaque[size_t(b) * w + x]);
}

struct Processed {
    Img img;  // RGBA float level 0
    bool wx = false, wy = false;
};

Processed process(const std::vector<uint8_t>& rgba8, int w, int h, int fmt, const std::string& cls, int s,
                  float sharpen, float detail) {
    const int nw = w * s, nh = h * s;
    const Img f = to_float(rgba8, w, h);
    Img rgb = channels(f, 0, 3);
    std::vector<float> a(size_t(w) * h);
    for (size_t i = 0; i < a.size(); ++i) a[i] = f.d[i * 4 + 3];
    std::vector<float> col(a.size());
    for (size_t i = 0; i < a.size(); ++i) col[i] = ((rgb.d[i * 3] + rgb.d[i * 3 + 1]) + rgb.d[i * 3 + 2]) / 3.0f;
    const bool wx = tiles(col, w, h, true), wy = tiles(col, w, h, false);
    std::vector<uint8_t> opaque(a.size());
    for (size_t i = 0; i < a.size(); ++i) opaque[i] = a[i] > 0.5f;
    if (fmt == 14) deblock_cmpr(rgb, opaque);
    Img src;
    if (cls == "cutout") {
        rgb = inpaint_opaque(rgb, a, 8);
        src = rgb;
    } else if (cls == "blend") {
        src = rgb;
        for (size_t i = 0; i < a.size(); ++i)
            for (int c = 0; c < 3; ++c) src.d[i * 3 + c] = rgb.d[i * 3 + c] * a[i];
    } else {
        src = rgb;
    }
    Img up = resize_f(src, nw, nh, wx, wy);
    const float amt = (cls == "mono" || is_mono(fmt)) ? 0.f : sharpen * (cls == "cutout" ? 0.7f : 1.0f);
    if (amt > 0) {
        const Img b = blur5(up, wx, wy);
        for (size_t i = 0; i < up.d.size(); ++i) up.d[i] = up.d[i] + amt * (up.d[i] - b.d[i]);
    }
    if (detail > 0 && cls == "opaque" && !is_mono(fmt)) {
        Img y(nw, nh, 1);
        for (size_t i = 0; i < y.d.size(); ++i)
            y.d[i] = up.d[i * 3] * 0.299f + up.d[i * 3 + 1] * 0.587f + up.d[i * 3 + 2] * 0.114f;
        const Img yb = blur3(y, wx, wy);
        for (size_t i = 0; i < y.d.size(); ++i) {
            const float dd = detail * (y.d[i] - yb.d[i]);
            for (int c = 0; c < 3; ++c) up.d[i * 3 + c] = up.d[i * 3 + c] + dd;
        }
    }
    {
        Img lo, hi;
        nbr_minmax(src, wx, wy, lo, hi);
        const Img lu = up_nearest(lo, nw, nh), hu = up_nearest(hi, nw, nh);
        for (size_t i = 0; i < up.d.size(); ++i) up.d[i] = std::min(std::max(up.d[i], lu.d[i]), hu.d[i]);
    }
    Img out(nw, nh, 4);
    Img aimg(w, h, 1);
    aimg.d = a;
    if (cls == "cutout") {
        const Img au = resize_f(aimg, nw, nh, wx, wy);
        for (size_t i = 0; i < au.d.size(); ++i) {
            for (int c = 0; c < 3; ++c) out.d[i * 4 + c] = std::min(std::max(up.d[i * 3 + c], 0.f), 1.f);
            out.d[i * 4 + 3] = au.d[i] >= 0.5f ? 1.f : 0.f;
        }
    } else if (cls == "blend") {
        Img alo, ahi;
        nbr_minmax(aimg, wx, wy, alo, ahi);
        const Img alu = up_nearest(alo, nw, nh), ahu = up_nearest(ahi, nw, nh);
        Img au = resize_f(aimg, nw, nh, wx, wy);
        for (size_t i = 0; i < au.d.size(); ++i) au.d[i] = std::min(std::max(au.d[i], alu.d[i]), ahu.d[i]);
        bool any_low = false;
        for (float v : au.d) any_low |= v < 1e-3f;
        Img fill;
        if (any_low) fill = resize_f(inpaint_opaque(rgb, a, 8), nw, nh, wx, wy);
        for (size_t i = 0; i < au.d.size(); ++i) {
            const float av = au.d[i];
            for (int c = 0; c < 3; ++c) {
                float v = std::min(up.d[i * 3 + c], av) / std::max(av, 1e-4f);
                if (av < 1e-3f) v = fill.d[i * 3 + c];
                out.d[i * 4 + c] = std::min(std::max(v, 0.f), 1.f);
            }
            out.d[i * 4 + 3] = av;
        }
    } else {
        for (size_t i = 0; i < size_t(nw) * nh; ++i) {
            for (int c = 0; c < 3; ++c) out.d[i * 4 + c] = std::min(std::max(up.d[i * 3 + c], 0.f), 1.f);
            out.d[i * 4 + 3] = 1.f;
        }
    }
    return {std::move(out), wx, wy};
}

double quantile(std::vector<float> v, double q) {  // numpy 'linear'
    std::sort(v.begin(), v.end());
    const double pos = q * double(v.size() - 1);
    const size_t lo = size_t(std::floor(pos));
    const size_t hi = std::min(lo + 1, v.size() - 1);
    const double t = pos - double(lo);
    const double a = v[lo], b = v[hi];
    return t >= 0.5 ? b - (b - a) * (1.0 - t) : a + (b - a) * t;
}

std::vector<Img> mip_chain(const Img& img, const std::string& cls, int nlev, bool wx, bool wy, float mip_sharpen,
                           const std::vector<Img>* orig) {
    const size_t n0 = size_t(img.w) * img.h;
    size_t covn = 0;
    for (size_t i = 0; i < n0; ++i) covn += img.d[i * 4 + 3] >= 0.5f;
    const double cov = double(covn) / double(n0);
    Img ref(img.w, img.h, 4);
    for (size_t i = 0; i < n0; ++i) {
        const float a = img.d[i * 4 + 3];
        for (int c = 0; c < 3; ++c) ref.d[i * 4 + c] = img.d[i * 4 + c] * a;
        ref.d[i * 4 + 3] = a;
    }
    Img lz = channels(ref, 0, 3);
    std::vector<Img> levels;
    for (int L = 1; L <= nlev; ++L) {
        ref = box_down(ref);
        const int lh = ref.h, lw = ref.w;
        if (orig && size_t(L - 1) < orig->size() && (*orig)[L - 1].w == lw && (*orig)[L - 1].h == lh) {
            const Img& o = (*orig)[L - 1];
            Img lv = o;
            if (cls == "cutout")
                for (size_t i = 0; i < size_t(lw) * lh; ++i) lv.d[i * 4 + 3] = o.d[i * 4 + 3] >= 0.5f ? 1.f : 0.f;
            levels.push_back(std::move(lv));
            lz = Img(lw, lh, 3);
            for (size_t i = 0; i < size_t(lw) * lh; ++i)
                for (int c = 0; c < 3; ++c) lz.d[i * 3 + c] = o.d[i * 4 + c] * o.d[i * 4 + 3];
            continue;
        }
        Img pm;
        if (std::min(lh, lw) < 4) {
            pm = ref;
            lz = channels(ref, 0, 3);
        } else {
            lz = resize_f(lz, lw, lh, wx, wy);
            const float amt = float(std::min(0.4, double(mip_sharpen) + 0.05 * (L - 1)));
            const Img b = blur5(lz, wx, wy);
            Img lo, hi;
            nbr_minmax(channels(ref, 0, 3), wx, wy, lo, hi);
            pm = Img(lw, lh, 4);
            for (size_t i = 0; i < size_t(lw) * lh; ++i) {
                for (int c = 0; c < 3; ++c) {
                    const float v = lz.d[i * 3 + c] + amt * (lz.d[i * 3 + c] - b.d[i * 3 + c]);
                    pm.d[i * 4 + c] = std::min(std::max(v, lo.d[i * 3 + c]), hi.d[i * 3 + c]);
                }
                pm.d[i * 4 + 3] = ref.d[i * 4 + 3];
            }
        }
        const size_t n = size_t(lw) * lh;
        Img lv(lw, lh, 4);
        double t = 0.5;
        if (cls == "cutout") {
            double tt = 0.5;
            if (cov > 0 && cov < 1) {
                std::vector<float> av(n);
                for (size_t i = 0; i < n; ++i) av[i] = pm.d[i * 4 + 3];
                tt = quantile(std::move(av), 1.0 - cov);
            }
            t = std::min(std::max(tt, 1e-3), 0.999);
        }
        for (size_t i = 0; i < n; ++i) {
            const float a = pm.d[i * 4 + 3];
            for (int c = 0; c < 3; ++c) {
                const float v = std::min(pm.d[i * 4 + c], a) / std::max(a, 1e-4f);
                lv.d[i * 4 + c] = std::min(std::max(v, 0.f), 1.f);
            }
            lv.d[i * 4 + 3] = cls == "cutout" ? (double(a) >= t ? 1.f : 0.f) : a;
        }
        levels.push_back(std::move(lv));
        if (lh == 1 && lw == 1) break;
    }
    return levels;
}

bool has_mip_word(const std::string& name) {
    std::string l = name;
    for (auto& ch : l) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return l.find("mip") != std::string::npos;
}

}  // namespace

RaceResult race_process(const TexRef& t, bool kart, const RaceParams& p) {
    RaceResult r;
    std::vector<uint8_t> rgba;
    if (!is_palette(t.fmt)) rgba = gx_decode(t.raw, t.w, t.h, t.fmt);
    classify(t.name, t.w, t.h, t.fmt, rgba, r.cls, r.why);
    int s = p.scale;
    while (s > 1 && std::max(t.w, t.h) * s > p.max_side) s /= 2;
    if (r.cls != "skip" && s == 1) { r.cls = "skip"; r.why = "already >= max-side"; }
    if (r.cls == "skip") return r;

    Processed pr = process(rgba, t.w, t.h, t.fmt, r.cls, s, p.sharpen, p.detail);
    const int nlev = t.nimg <= 1 ? 0 : (t.nimg - 1) + int(std::log2(double(s)));
    std::vector<Img> hm;
    bool use_hm = false;
    if (nlev && s == 2 && t.levels.size() >= 2) {
        for (const auto& lv : t.levels) hm.push_back(to_float(gx_decode(lv.raw, lv.w, lv.h, t.fmt), lv.w, lv.h));
        use_hm = true;
        if (!has_mip_word(t.name)) {
            const Img b = box_down(hm[0]);
            double d = 0.0;
            for (size_t i = 0; i < b.d.size() && i < hm[1].d.size(); ++i) d += std::fabs(b.d[i] - hm[1].d[i]);
            d /= double(b.d.size());
            if (d < 0.04) use_hm = false;
        }
    }
    std::vector<Img> lv;
    if (nlev) lv = mip_chain(pr.img, r.cls, nlev, pr.wx, pr.wy, p.mip_sharpen, use_hm ? &hm : nullptr);
    r.levels.push_back(to_u8(pr.img));
    for (const auto& m : lv) r.levels.push_back(to_u8(m));

    AstcSpec& sp = r.spec;
    if (r.cls == "opaque" || r.cls == "mono") {
        sp.bx = sp.by = kart ? 5 : 6;
        sp.rgb1 = true;
    } else if (r.cls == "cutout") {
        sp.bx = sp.by = 5;
        sp.a_radius = 1;
        sp.cw[3] = 4.f;
    } else {
        sp.bx = sp.by = 5;
        sp.a_radius = 1;
    }
    sp.quality = 60.f;
    return r;
}

}  // namespace nwii::tex
