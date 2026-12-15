// The three generators of the pack: UI (tools/texpack/upscale.py), race 3D
// (local/texwork/upscale3d.py) and the Xbox controller sprites.
#pragma once
#include <string>
#include <vector>

#include "texpack/core.h"

namespace nwii::tex {

// One output image (level 0 or a mip) and its ASTC settings.
struct AstcSpec {
    int bx = 6, by = 6;
    float quality = 60.f;  // astcenc preset: 60 medium, 98 thorough
    bool perceptual = false;
    bool rgb1 = false;  // -esw rgb1
    int a_radius = 0;   // -a N (0: off)
    float cw[4] = {1, 1, 1, 1};
};
struct OutImage {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
};

// ---- race / 3D
struct RaceParams {
    int scale = 2;
    int max_side = 1024;
    float sharpen = 0.35f;
    float mip_sharpen = 0.3f;
    float detail = 0.3f;
};
// Class name ("skip", "opaque", "cutout", "blend", "mono") and, unless
// skipped, level 0 + mips with their ASTC spec.
struct RaceResult {
    std::string cls, why;
    AstcSpec spec;
    std::vector<OutImage> levels;  // [0] = level 0
};
RaceResult race_process(const TexRef& t, bool kart, const RaceParams& p);

// ---- UI
struct UiResult {
    bool skip = true;
    AstcSpec spec;
    OutImage img;
};
// analyze_texture() only: whether the UI pass writes this texture.
bool ui_wanted(const std::vector<uint8_t>& rgba, int w, int h);
UiResult ui_process(const TexRef& t);

// ---- Xbox sprites
// Button icons drawn as tools/texpack/xbox_art.py does (80x80): "RT", "LB", "RB".
bool xbox_icon(const std::string& which, OutImage& out, std::string& err);
// Procedural controller picture (512x512) and its glow mask: a generic
// Xbox Series style gamepad, no logo, no photo.
bool xbox_body(OutImage& body, OutImage& glow, std::string& err);
AstcSpec xbox_spec();

// astcenc (LDR, U8 input) with the same settings as the astcenc CLI flags the
// Python tools used; file = .astc header + blocks. Thread-safe (per-thread
// contexts).
bool astc_encode(const AstcSpec& sp, const OutImage& im, std::vector<uint8_t>& file, std::string& err);

}  // namespace nwii::tex
