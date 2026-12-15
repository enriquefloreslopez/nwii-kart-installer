// Procedural controller picture for the pause/controller screens
// (tt_gccon_body, 512x512 RGBA) and its glow mask (tt_gccon_light, white +
// alpha): a generic modern gamepad in the Xbox Series style, drawn with
// signed distance fields. No logo or trademark, no photo, nothing from the
// game. Layout in a 256x256 design space (the original textures' size).
#include <algorithm>
#include <cmath>

#include "texpack/pipeline.h"
#include "texpack/xbox_font.h"

namespace nwii::tex {
namespace {

struct V2 { double x, y; };
inline double len(double x, double y) { return std::sqrt(x * x + y * y); }
inline double clamp01(double v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

double sd_circle(V2 p, V2 c, double r) { return len(p.x - c.x, p.y - c.y) - r; }
double sd_rbox(V2 p, V2 c, double hx, double hy, double r) {
    const double qx = std::fabs(p.x - c.x) - hx + r, qy = std::fabs(p.y - c.y) - hy + r;
    return len(std::max(qx, 0.0), std::max(qy, 0.0)) + std::min(std::max(qx, qy), 0.0) - r;
}
// Capsule with radius r1 at a and r2 at b (round cone, 2-D).
double sd_cone(V2 p, V2 a, V2 b, double r1, double r2) {
    const double bax = b.x - a.x, bay = b.y - a.y, pax = p.x - a.x, pay = p.y - a.y;
    const double h = clamp01((pax * bax + pay * bay) / (bax * bax + bay * bay));
    return len(pax - bax * h, pay - bay * h) - (r1 + (r2 - r1) * h);
}
double smin(double a, double b, double k) {
    const double h = clamp01(0.5 + 0.5 * (b - a) / k);
    return b + (a - b) * h - k * h * (1 - h);
}

// The body silhouette (design units; negative inside).
double sd_body(V2 p) {
    const V2 m{256 - p.x, p.y};  // mirror: build the left half only
    const V2 q = p.x < 128 ? p : m;
    double d = sd_rbox(q, {128, 109}, 82, 26, 25);                   // upper body
    d = smin(d, sd_cone(q, {80, 118}, {56, 180}, 34, 20), 22);       // grip, angled outwards
    d = smin(d, sd_rbox(q, {128, 124}, 30, 13, 11), 16);             // lower middle (arch between grips)
    return d;
}

struct Rgba { double r, g, b, a; };
void over(Rgba& dst, double r, double g, double b, double cov) {
    cov = clamp01(cov);
    dst.r = r * cov + dst.r * (1 - cov);
    dst.g = g * cov + dst.g * (1 - cov);
    dst.b = b * cov + dst.b * (1 - cov);
    dst.a = cov + dst.a * (1 - cov);
}
// Coverage of an SDF at one sample with a 1-texel ramp (px = texels per unit).
inline double cov(double d, double px) { return clamp01(0.5 - d * px); }

const double kPx = 2.0;  // 512 / 256

Rgba shade(V2 p) {
    Rgba c{0, 0, 0, 0};
    const double db = sd_body(p);
    // game style: white outer rim, black outline, then the body
    over(c, 1, 1, 1, cov(db - 7.0, kPx));
    over(c, 0.06, 0.06, 0.07, cov(db - 3.5, kPx));
    if (db < 0.5) {
        // carbon-black body: soft top light, darker towards the grips and edges
        const double top = clamp01((150 - p.y) / 90.0);
        const double hl = std::exp(-((p.x - 128) * (p.x - 128) / 5000.0 + (p.y - 100) * (p.y - 100) / 1400.0));
        const double edge = clamp01(1.0 + db / 7.0);  // 1 at the edge, 0 inside 7 units
        double v = 0.15 + 0.07 * top + 0.09 * hl - 0.08 * edge;
        const double rim = std::exp(-std::pow((db + 2.2) / 1.2, 2.0)) * clamp01((140 - p.y) / 60.0);  // lit top lip
        v += 0.10 * rim;
        over(c, v, v, v * 1.06, cov(db, kPx));
    }
    auto disc = [&](V2 ctr, double r, double g, double b, double rad) { over(c, r, g, b, cov(sd_circle(p, ctr, rad), kPx)); };
    // thumbsticks: well with a shadow, domed rim lit from the top-left, concave top
    for (V2 s0 : {V2{88, 110}, V2{153, 140}}) {
        disc(s0, 0.05, 0.05, 0.06, 15.5);
        const double dc = sd_circle(p, s0, 12.0);
        if (dc < 0.5) {
            const double lx = (p.x - s0.x) / 12.0, ly = (p.y - s0.y) / 12.0;
            const double lit = clamp01(0.5 - 0.5 * (lx * 0.6 + ly * 0.8));  // light from the top-left
            const double v = 0.16 + 0.20 * lit;
            over(c, v, v, v * 1.05, cov(dc, kPx));
        }
        const double dt = sd_circle(p, s0, 9.0);
        if (dt < 0.5) {
            const double ly = (p.y - s0.y) / 9.0;
            const double v = 0.10 + 0.08 * clamp01(0.5 + 0.5 * ly);  // concave: darker at the top
            over(c, v, v, v * 1.05, cov(dt, kPx));
        }
        const double rr = std::fabs(sd_circle(p, s0, 10.5));
        over(c, 0.30, 0.30, 0.32, 0.5 * clamp01(1.0 - rr * 1.5));  // grip ring
    }
    // D-pad: shallow dish with a lit rim and a faceted cross
    {
        const V2 dc{106, 141};
        disc(dc, 0.05, 0.05, 0.06, 15.0);
        const double dd = sd_circle(p, dc, 13.6);
        if (dd < 0.5) {
            const double r = len(p.x - dc.x, p.y - dc.y) / 13.6;
            const double v = 0.12 + 0.10 * r * r * clamp01(0.5 - 0.5 * (p.y - dc.y) / 13.6);
            over(c, v, v, v * 1.05, cov(dd, kPx));
        }
        const double cross = std::min(sd_rbox(p, dc, 4.4, 12, 1.4), sd_rbox(p, dc, 12, 4.4, 1.4));
        if (cross < 0.5) {
            // each arm darker towards the centre, lighter towards its tip; top arms catch the light
            const double ax = std::fabs(p.x - dc.x), ay = std::fabs(p.y - dc.y);
            const double tip = clamp01((std::max(ax, ay) - 3.0) / 9.0);
            const double up = clamp01(0.5 - 0.5 * (p.y - dc.y) / 12.0);
            const double v = 0.20 + 0.12 * tip + 0.08 * up;
            over(c, v, v, v * 1.05, cov(cross, kPx));
            disc(dc, 0.14, 0.14, 0.15, 2.6);  // centre dimple
        }
    }
    // centre: neutral round guide button, view / menu / share
    disc({128, 88}, 0.04, 0.04, 0.05, 8.4);   // bezel
    disc({128, 88}, 0.55, 0.56, 0.59, 6.8);   // glossy neutral button, no logo
    {
        const double dg = sd_circle(p, {128, 88}, 6.8);
        if (dg < 0) {
            const double hl = std::exp(-(((p.x - 126) * (p.x - 126)) + (p.y - 85.5) * (p.y - 85.5)) / 6.0);
            over(c, 0.95, 0.95, 0.96, 0.8 * hl);
        }
    }
    disc({114, 102}, 0.07, 0.07, 0.08, 3.6);
    disc({142, 102}, 0.07, 0.07, 0.08, 3.6);
    over(c, 0.07, 0.07, 0.08, cov(sd_rbox(p, {128, 114}, 4.0, 2.4, 1.2), kPx));
    // face buttons: dark caps (letters are drawn with the font afterwards)
    for (V2 b : {V2{172, 98}, V2{159, 111}, V2{185, 111}, V2{172, 124}}) {
        disc(b, 0.05, 0.05, 0.06, 7.6);
        disc(b, 0.12, 0.12, 0.14, 6.6);
    }
    return c;
}

// Separable gaussian blur of one channel (sigma in texels).
std::vector<double> blur(const std::vector<double>& x, int w, int h, double sigma) {
    const int r = int(std::ceil(sigma * 3));
    std::vector<double> k(size_t(2 * r + 1));
    double s = 0;
    for (int i = -r; i <= r; ++i) s += k[size_t(i + r)] = std::exp(-0.5 * i * i / (sigma * sigma));
    for (auto& v : k) v /= s;
    std::vector<double> t(x.size()), o(x.size());
    for (int y = 0; y < h; ++y)
        for (int xx = 0; xx < w; ++xx) {
            double a = 0;
            for (int i = -r; i <= r; ++i) a += k[size_t(i + r)] * x[size_t(y) * w + std::clamp(xx + i, 0, w - 1)];
            t[size_t(y) * w + xx] = a;
        }
    for (int y = 0; y < h; ++y)
        for (int xx = 0; xx < w; ++xx) {
            double a = 0;
            for (int i = -r; i <= r; ++i) a += k[size_t(i + r)] * t[size_t(std::clamp(y + i, 0, h - 1)) * w + xx];
            o[size_t(y) * w + xx] = a;
        }
    return o;
}

uint8_t u8(double v) { return uint8_t(std::lround(clamp01(v) * 255.0)); }

}  // namespace

bool xbox_body(OutImage& body, OutImage& glow, std::string& err) {
    constexpr int N = 512, SS = 3;  // 3x3 samples per texel
    body.w = body.h = glow.w = glow.h = N;
    body.rgba.assign(size_t(N) * N * 4, 0);
    std::vector<double> rim(size_t(N) * N);
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            Rgba acc{0, 0, 0, 0};
            for (int sy = 0; sy < SS; ++sy)
                for (int sx = 0; sx < SS; ++sx) {
                    const V2 p{(x + (sx + 0.5) / SS) / kPx, (y + (sy + 0.5) / SS) / kPx};
                    const Rgba c = shade(p);
                    acc.r += c.r * c.a; acc.g += c.g * c.a; acc.b += c.b * c.a; acc.a += c.a;
                }
            uint8_t* o = &body.rgba[(size_t(y) * N + x) * 4];
            const double a = acc.a / (SS * SS);
            if (acc.a > 0) { o[0] = u8(acc.r / acc.a); o[1] = u8(acc.g / acc.a); o[2] = u8(acc.b / acc.a); }
            o[3] = u8(a);
            rim[size_t(y) * N + x] = cov(sd_body({(x + 0.5) / kPx, (y + 0.5) / kPx}) - 7.0, kPx);
        }
    // coloured letters on the face buttons (embedded Roboto Bold)
    const struct { double x, y; const char* s; uint8_t r, g, b; } letters[] = {
        {172, 98, "Y", 245, 200, 30}, {159, 111, "X", 40, 120, 230}, {185, 111, "B", 230, 60, 50}, {172, 124, "A", 92, 190, 60}};
    for (const auto& L : letters)
        if (!draw_label(body, L.x * kPx, L.y * kPx, L.s, 19.0f, L.r, L.g, L.b, err)) return false;
    // glow: blurred white silhouette (IA8 in the game: white + alpha)
    const auto g = blur(rim, N, N, 5.0);
    glow.rgba.assign(size_t(N) * N * 4, 255);
    for (size_t i = 0; i < g.size(); ++i) glow.rgba[i * 4 + 3] = u8(g[i]);
    return true;
}

}  // namespace nwii::tex
