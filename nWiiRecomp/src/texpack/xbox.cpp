// Xbox Series button icons for the controller screens, drawn as
// tools/texpack/xbox_art.py does (320x320, aliased shapes + anti-aliased bold
// text, Lanczos to 80x80). Fully procedural: nothing traced from the game.
// Labels use the embedded Roboto Bold (Apache-2.0, third_party/roboto).
#include <cmath>
#include <cstdio>
#include <cstring>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

#include "texpack/pipeline.h"
#include "texpack/xbox_font.h"

namespace nwii::tex {
namespace {

constexpr int N = 320;

struct Canvas {
    std::vector<uint8_t> p = std::vector<uint8_t>(size_t(N) * N * 4, 0);
    void set(int x, int y, const uint8_t c[4]) {
        if (x < 0 || y < 0 || x >= N || y >= N) return;
        std::memcpy(&p[(size_t(y) * N + x) * 4], c, 4);
    }
    void blend(int x, int y, const uint8_t c[4], int m) {  // Pillow fill_mask_L (BLEND per channel)
        if (x < 0 || y < 0 || x >= N || y >= N || m <= 0) return;
        uint8_t* o = &p[(size_t(y) * N + x) * 4];
        for (int k = 0; k < 4; ++k) {
            const unsigned t = unsigned(o[k]) * (255 - m) + unsigned(c[k]) * m + 128;
            o[k] = uint8_t((t + (t >> 8)) >> 8);
        }
    }
};

// ImageDraw.rounded_rectangle([x0,y0,x1,y1], radius) (inclusive box).
void rounded_rect(Canvas& cv, int x0, int y0, int x1, int y1, int r, const uint8_t c[4]) {
    const double rr = (r + 0.42) * (r + 0.42);  // best match to Pillow's corner pixels
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            const int cx = x < x0 + r ? x0 + r : (x > x1 - r ? x1 - r : x);
            const int cy = y < y0 + r ? y0 + r : (y > y1 - r ? y1 - r : y);
            const double dx = x - cx, dy = y - cy;
            if (dx * dx + dy * dy <= rr) cv.set(x, y, c);
        }
}

// ImageDraw.polygon (convex, integer vertices, edges included).
void polygon(Canvas& cv, const std::vector<std::pair<double, double>>& v, const uint8_t c[4]) {
    double minx = 1e9, maxx = -1e9, miny = 1e9, maxy = -1e9;
    for (auto& p : v) {
        minx = std::fmin(minx, p.first); maxx = std::fmax(maxx, p.first);
        miny = std::fmin(miny, p.second); maxy = std::fmax(maxy, p.second);
    }
    for (int y = int(miny); y <= int(maxy); ++y)
        for (int x = int(minx); x <= int(maxx); ++x) {
            bool pos = false, neg = false;
            for (size_t i = 0; i < v.size(); ++i) {
                const auto& a = v[i];
                const auto& b = v[(i + 1) % v.size()];
                const double cr = (b.first - a.first) * (y - a.second) - (b.second - a.second) * (x - a.first);
                if (cr > 1e-9) pos = true;
                if (cr < -1e-9) neg = true;
            }
            if (!(pos && neg)) cv.set(x, y, c);
        }
}

// ImageDraw.text(xy, s, font=size px, anchor='mm').
void text_mm(Canvas& cv, const stbtt_fontinfo& f, double cx, double cy, const char* s, float px, const uint8_t c[4]) {
    const float sc = stbtt_ScaleForMappingEmToPixels(&f, px);
    int asc, desc, gap;
    stbtt_GetFontVMetrics(&f, &asc, &desc, &gap);
    const double a = std::ceil(asc * sc), d = std::floor(desc * sc);  // FreeType size metrics
    double width = 0;
    for (const char* q = s; *q; ++q) {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&f, *q, &adv, &lsb);
        width += std::round(adv * sc);  // hinted advances are whole pixels
        if (q[1]) width += stbtt_GetCodepointKernAdvance(&f, q[0], q[1]) * sc;
    }
    double pen = std::floor(cx - width / 2.0);
    const double base = std::floor(cy + (a + d) / 2.0 + 0.5);
    for (const char* q = s; *q; ++q) {
        const float fx = float(pen - std::floor(pen));
        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBoxSubpixel(&f, *q, sc, sc, fx, 0, &x0, &y0, &x1, &y1);
        const int gw = x1 - x0, gh = y1 - y0;
        if (gw > 0 && gh > 0) {
            std::vector<uint8_t> m(size_t(gw) * gh);
            stbtt_MakeCodepointBitmapSubpixel(&f, m.data(), gw, gh, gw, sc, sc, fx, 0, *q);
            for (int y = 0; y < gh; ++y)
                for (int x = 0; x < gw; ++x)
                    cv.blend(int(std::floor(pen)) + x0 + x, int(base) + y0 + y, c, m[size_t(y) * gw + x]);
        }
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&f, *q, &adv, &lsb);
        pen += std::round(adv * sc);
        if (q[1]) pen += stbtt_GetCodepointKernAdvance(&f, q[0], q[1]) * sc;
    }
}

const stbtt_fontinfo* embedded_font() {
    static const unsigned char kTtf[] = {
#include "roboto_bold.inc"
    };
    static stbtt_fontinfo f;
    static const bool ok = stbtt_InitFont(&f, kTtf, stbtt_GetFontOffsetForIndex(kTtf, 0)) != 0;
    return ok ? &f : nullptr;
}

}  // namespace

AstcSpec xbox_spec() {
    AstcSpec s;
    s.bx = s.by = 4;
    s.quality = 98.f;  // -thorough
    s.perceptual = true;
    return s;
}

bool xbox_icon(const std::string& which, OutImage& out, std::string& err) {
    const stbtt_fontinfo* fp = embedded_font();
    if (!fp) {
        err = "embedded font failed to load";
        return false;
    }
    const stbtt_fontinfo& font = *fp;
    Canvas cv;
    const uint8_t white[4] = {255, 255, 255, 255}, black[4] = {20, 20, 24, 255}, light[4] = {226, 228, 232, 255},
                  ink[4] = {30, 31, 36, 255};
    if (which == "RT") {
        polygon(cv, {{40, 120}, {280, 120}, {300, 280}, {20, 280}}, white);
        rounded_rect(cv, 30, 40, 290, 290, 60, white);
        rounded_rect(cv, 46, 56, 274, 274, 48, black);
        rounded_rect(cv, 60, 70, 260, 260, 38, light);
        text_mm(cv, font, 160, 170, "RT", 130, ink);
    } else if (which == "LB" || which == "RB") {
        rounded_rect(cv, 14, 76, 306, 244, 70, white);
        rounded_rect(cv, 30, 92, 290, 228, 56, black);
        rounded_rect(cv, 44, 106, 276, 214, 44, light);
        text_mm(cv, font, 160, 162, which.c_str(), 120, ink);
    } else {
        err = "unknown Xbox icon " + which;
        return false;
    }
    out.w = out.h = 80;
    out.rgba = pil_resize_rgba(cv.p.data(), N, N, 80, 80, Filter::Lanczos);
    return true;
}

}  // namespace nwii::tex

namespace nwii::tex {
bool draw_label(OutImage& img, double cx, double cy, const char* s, float px, uint8_t r, uint8_t g, uint8_t b,
                std::string& err) {
    const stbtt_fontinfo* f = embedded_font();
    if (!f) { err = "embedded font failed to load"; return false; }
    const float sc = stbtt_ScaleForMappingEmToPixels(f, px);
    // glyph box of the whole string at pen 0 / baseline 0
    double pen = 0, x0 = 1e9, x1 = -1e9, y0 = 1e9, y1 = -1e9;
    for (const char* q = s; *q; ++q) {
        int a, b0, c, d, adv, lsb;
        stbtt_GetCodepointBitmapBoxSubpixel(f, *q, sc, sc, float(pen - std::floor(pen)), 0, &a, &b0, &c, &d);
        x0 = std::fmin(x0, std::floor(pen) + a); x1 = std::fmax(x1, std::floor(pen) + c);
        y0 = std::fmin(y0, b0); y1 = std::fmax(y1, d);
        stbtt_GetCodepointHMetrics(f, *q, &adv, &lsb);
        pen += adv * sc;
    }
    const double ox = cx - (x0 + x1) / 2.0, oy = cy - (y0 + y1) / 2.0;
    pen = ox;
    for (const char* q = s; *q; ++q) {
        const double fx = pen - std::floor(pen), fy = oy - std::floor(oy);
        int a, b0, c, d, adv, lsb;
        stbtt_GetCodepointBitmapBoxSubpixel(f, *q, sc, sc, float(fx), float(fy), &a, &b0, &c, &d);
        const int gw = c - a, gh = d - b0;
        if (gw > 0 && gh > 0) {
            std::vector<uint8_t> m(size_t(gw) * gh);
            stbtt_MakeCodepointBitmapSubpixel(f, m.data(), gw, gh, gw, sc, sc, float(fx), float(fy), *q);
            for (int y = 0; y < gh; ++y)
                for (int x = 0; x < gw; ++x) {
                    const int X = int(std::floor(pen)) + a + x, Y = int(std::floor(oy)) + b0 + y;
                    if (X < 0 || Y < 0 || X >= img.w || Y >= img.h) continue;
                    uint8_t* o = &img.rgba[(size_t(Y) * img.w + X) * 4];
                    const double k = m[size_t(y) * gw + x] / 255.0, ao = o[3] / 255.0;
                    const double an = k + ao * (1 - k);
                    if (an <= 0) continue;
                    const uint8_t src[3] = {r, g, b};
                    for (int ch = 0; ch < 3; ++ch)
                        o[ch] = uint8_t(std::lround((src[ch] * k + o[ch] * ao * (1 - k)) / an));
                    o[3] = uint8_t(std::lround(an * 255.0));
                }
        }
        stbtt_GetCodepointHMetrics(f, *q, &adv, &lsb);
        pen += adv * sc;
    }
    return true;
}
}  // namespace nwii::tex
