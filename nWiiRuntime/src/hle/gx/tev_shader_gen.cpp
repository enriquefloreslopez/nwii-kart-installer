#include "runtime/env.h"
#include "runtime/gx/tev_shader_gen.h"
#include <sstream>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <cctype>

namespace nwii::runtime::gx {

GeneratedShader GenerateTEVShader(const GXState& state, uint8_t prim_type) {
    GeneratedShader shader;

    

    

    
    std::stringstream vs;
#ifdef __ANDROID__
    vs << "#version 300 es\nprecision highp float;\nprecision highp int;\n";
#else
    vs << "#version 330 core\n";
#endif

    
    
    vs << "layout(location = 0) in vec3 vertexPosition;\n";
    vs << "layout(location = 1) in vec4 vertexColor;\n";
    vs << "layout(location = 3) in vec3 vertexNormal;\n";
    for (int i = 0; i < 8; ++i)
        vs << "layout(location = " << (4 + i) << ") in vec3 vertexTex" << i << ";\n";

    vs << "out vec4 vColor0;\n";
    vs << "out vec4 vColor1;\n";
    for (int i = 0; i < 8; ++i)
        vs << "out vec3 vTex" << i << ";\n";

    vs << "uniform mat4 mvp;\n";
    vs << "uniform vec2 uDepth;\n";
    // XF colour-channel state (0x100a-0x1011) and the 8 lights (0x600).
    vs << "uniform vec4 uMatColor[2];\n";
    vs << "uniform vec4 uAmbColor[2];\n";
    vs << "uniform int uChanCtrl[4];\n"; // 0,1 = colour chans; 2,3 = alpha chans
    vs << "uniform vec4 uLightCol[8];\n";
    vs << "uniform vec4 uLightPos[8];\n";
    vs << "uniform vec4 uLightDir[8];\n";
    vs << "uniform vec4 uLightCosAtt[8];\n";
    vs << "uniform vec4 uLightDistAtt[8];\n";

    // GX colour channel: the rasterised colour is NOT the vertex colour —
    // it is material (register or vertex) modulated by ambient + lights,
    // per XF channel control. Games animate the material register (fades,
    // the WARNING "press" blink); ignoring it makes those effects vanish.
    vs << R"(
// Per-vertex GX lighting (Dolphin's LightingShaderGen). Colour and alpha
// have their own enable, light mask and diffuse/attenuation functions; one
// loop shares the light vector and reuses the term when both match. Zero
// normals and degenerate distances give 0 instead of NaN, which lit whole
// models black. NaN-safe form written with Nemotron Super.
// One light's contribution; colour and alpha each use their own diffuse
// (df) and attenuation (af) functions, as on hardware (Mii hair lights its
// alpha differently from its colour).
vec4 light_term(int i, int df, int af, vec3 ldir, float dist, vec3 n) {
    float attn = 1.0;
    if (af == 3) { // spot
        float spot = max(0.0, dot(ldir, uLightDir[i].xyz));
        float denom = dot(uLightDistAtt[i].xyz, vec3(1.0, dist, dist * dist));
        attn = denom > 0.0 ? max(0.0, dot(uLightCosAtt[i].xyz,
                                          vec3(1.0, spot, spot * spot))) / denom : 0.0;
    } else if (af == 1) { // specular
        attn = dot(n, ldir) >= 0.0 ? max(0.0, dot(n, uLightDir[i].xyz)) : 0.0;
        vec3 distAttn = df == 0 ? uLightDistAtt[i].xyz : normalize(uLightDistAtt[i].xyz);
        float denom = dot(distAttn, vec3(1.0, attn, attn * attn));
        attn = denom > 0.0
            ? max(0.0, dot(uLightCosAtt[i].xyz, vec3(1.0, attn, attn * attn))) / denom
            : 0.0;
    }
    float ndl = df == 0 ? 1.0 : (df == 1 ? dot(ldir, n) : max(0.0, dot(ldir, n)));
    return attn * ndl * uLightCol[i];
}
vec4 dolphin_chan(int chan, vec3 pos, vec3 nrm, vec4 vcol) {
    int ctrl = uChanCtrl[chan];
    int actrl = uChanCtrl[chan + 2];
    bool matsrc_vtx  = (ctrl & 1) != 0;
    bool lit         = (ctrl & 2) != 0;
    bool ambsrc_vtx  = (ctrl & 0x40) != 0;
    bool amatsrc_vtx = (actrl & 1) != 0;
    bool alit        = (actrl & 2) != 0;
    bool aambsrc_vtx = (actrl & 0x40) != 0;

    vec4 mat = vec4(matsrc_vtx ? vcol.rgb : uMatColor[chan].rgb,
                    amatsrc_vtx ? vcol.a : uMatColor[chan].a);
    vec4 lacc = vec4(lit  ? (ambsrc_vtx  ? vcol.rgb : uAmbColor[chan].rgb) : vec3(1.0),
                     alit ? (aambsrc_vtx ? vcol.a   : uAmbColor[chan].a)   : 1.0);
    int cmask = lit ? (((ctrl >> 2) & 0xF) | (((ctrl >> 11) & 0xF) << 4)) : 0;
    int amask = alit ? (((actrl >> 2) & 0xF) | (((actrl >> 11) & 0xF) << 4)) : 0;
    if ((cmask | amask) != 0) {
        int cdf = (ctrl >> 7) & 3, caf = (ctrl >> 9) & 3;
        int adf = (actrl >> 7) & 3, aaf = (actrl >> 9) & 3;
        bool same = cdf == adf && caf == aaf;
        vec3 n = dot(nrm, nrm) > 0.0 ? normalize(nrm) : vec3(0.0);
        for (int i = 0; i < 8; ++i) {
            int bit = 1 << i;
            if (((cmask | amask) & bit) == 0) continue;
            vec3 ldir = uLightPos[i].xyz - pos;
            float dist = length(ldir);
            ldir = dist > 0.0 ? ldir / dist : vec3(0.0);
            if ((cmask & bit) != 0) {
                vec4 t = light_term(i, cdf, caf, ldir, dist, n);
                lacc.rgb += t.rgb;
                if (same && (amask & bit) != 0) lacc.a += t.a;
            }
            if ((amask & bit) != 0 && (!same || (cmask & bit) == 0))
                lacc.a += light_term(i, adf, aaf, ldir, dist, n).a;
        }
    }
    return clamp(mat * clamp(lacc, 0.0, 1.0), 0.0, 1.0);
}
)";
    if (NWII_GETENV("NWII_NANDEBUG2")) {
        std::string v = vs.str();
        const std::string key = "    return clamp(mat * clamp(lacc, 0.0, 1.0), 0.0, 1.0);";
        const size_t at = v.rfind(key);
        if (at != std::string::npos)
            v.insert(at, "    if (isnan(lacc.r) || isinf(lacc.r)) return vec4(1.0, 0.0, 1.0, 1.0);\n"
                         "    if (isnan(mat.r)) return vec4(0.0, 1.0, 0.0, 1.0);\n"
                         "    if (lit && lacc.r < 0.01) return vec4(0.0, 1.0, 1.0, 1.0);\n"
                         "    if (matsrc_vtx && vcol.r < 0.01 && vcol.g < 0.01) return vec4(1.0, 1.0, 0.0, 1.0);\n"
                         "    if (!matsrc_vtx && mat.r < 0.01 && mat.g < 0.01) return vec4(1.0, 0.5, 0.0, 1.0);\n");
        vs.str(v);
        vs.seekp(0, std::ios::end);
    }
    // NWII_NANDEBUG: channels whose lighting is not a number show magenta.
    if (NWII_GETENV("NWII_NANDEBUG"))
        vs << R"(
vec4 dbg_chan(int chan, vec3 pos, vec3 nrm, vec4 vcol) {
    vec4 r = dolphin_chan(chan, pos, nrm, vcol);
    if ((uChanCtrl[chan] & 2) != 0 &&
        (isnan(nrm.x) || isnan(r.r) || isnan(r.a) || length(nrm) < 1e-6)) return vec4(1.0, 0.0, 1.0, 1.0);
    if ((uChanCtrl[chan] & 2) != 0 && r.r + r.g + r.b < 0.02) return vec4(0.0, 1.0, 1.0, 1.0);
    return r;
}
#define dolphin_chan dbg_chan
)";

    vs << "void main() {\n";
    vs << "    gl_Position = mvp * vec4(vertexPosition, 1.0);\n";
    // GX clip z/w lies in [-1, 0]; the viewport maps it to depth
    // farZ + zRange * z (uDepth = (farZ, zRange) in [0, 1]). GL's z/w is
    // 2 * depth - 1, written without dividing by w.
    vs << "    gl_Position.z = (2.0 * uDepth.x - 1.0) * gl_Position.w + 2.0 * uDepth.y * gl_Position.z;\n";
    vs << "    vColor0 = dolphin_chan(0, vertexPosition, vertexNormal, vertexColor);\n";
    vs << "    vColor1 = dolphin_chan(1, vertexPosition, vertexNormal, vertexColor);\n";
    for (int i = 0; i < 8; ++i)
        vs << "    vTex" << i << " = vertexTex" << i << ";\n";
    vs << "}\n";
    shader.vertex_source = vs.str();

    std::stringstream fs;
#ifdef __ANDROID__
    fs << "#version 300 es\nprecision highp float;\nprecision highp int;\n";
#else
    fs << "#version 330 core\n";
#endif
    fs << "in vec4 vColor0;\n";
    fs << "in vec4 vColor1;\n";
    for (int i = 0; i < 8; ++i)
        fs << "in vec3 vTex" << i << ";\n";
    // Projective texgens (STQ) divide per fragment; q == 0 counts as 1.
    fs << "vec2 tcoord(vec3 t) { return t.xy / (abs(t.z) < 1e-7 ? 1.0 : t.z); }\n";
    fs << "out vec4 FragColor;\n";
    
    for (int i = 0; i < 8; ++i) {
        fs << "uniform sampler2D uTex" << i << ";\n";
    }
    fs << "uniform vec4 uTevColor[4];\n";
    fs << "uniform vec2 uDstAlpha;\n";
    if (NWII_GETENV("NWII_SHOWRAS"))
        fs << "uniform int uChanCtrl[4];\n";
    fs << "uniform vec4 uTevKColor[4];\n";
    // GX TexMode0 LOD bias per tex map (0 for non-mipmapped textures); set
    // per draw as a uniform so the shader hash does not depend on it.
    fs << "uniform float uLodBias[8];\n";
    
    fs << "vec4 tevReg[4];\n"; 
    fs << "vec4 texColor;\n";
    fs << "vec4 rasColor;\n";
    
    fs << "void main() {\n";
    fs << "    tevReg[0] = uTevColor[0];\n";
    fs << "    tevReg[1] = uTevColor[1];\n";
    fs << "    tevReg[2] = uTevColor[2];\n";
    fs << "    tevReg[3] = uTevColor[3];\n";
    
    uint8_t numTevs = state.numTevStages;
    if (numTevs == 0) numTevs = 1;

    // Indirect texturing (Dolphin PixelShaderGen): up to 4 indirect stages
    // sample a texture whose texels then offset a TEV stage's coordinates,
    // through a matrix. MKWii's depth of field reads its depth copy this
    // way to look up the blur ramp; without it the ramp spread across the
    // screen left to right and washed the race view out.
    const int numInd = (int)((state.bp[0x00] >> 16) & 7);
    for (int j = 0; j < numInd && j < 4; ++j) {
        const uint32_t iref = state.bp[0x27];
        const int map = (int)((iref >> (6 * j)) & 7);
        const int coord = (int)((iref >> (6 * j + 3)) & 7);
        const uint32_t ssr = state.bp[0x25 + j / 2] >> ((j & 1) * 8);
        const int ss = (int)(ssr & 0xF), ts = (int)((ssr >> 4) & 0xF);
        // Indirect texels are offsets, not colours: read one texel at its
        // centre (written with Nemotron Super). Bilinear filtering (the
        // game's sampler asks for it) mixed the entries inside and outside
        // MKWii's 32x32 sphere lookup map and drew green/purple fringes
        // along every model silhouette. Sampling at the centre keeps the
        // sampler's wrap mode, which texelFetch would not.
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      "    vec2 isz%d = vec2(textureSize(uTex%d, 0));\n"
                      "    vec2 iuv%d = (floor(tcoord(vTex%d) * vec2(%.8f, %.8f) * isz%d) + 0.5) / isz%d;\n"
                      "    ivec3 iind%d = ivec4(round(texture(uTex%d, iuv%d) * 255.0)).abg;\n",
                      j, map, j, coord, 1.0 / (double)(1 << ss), 1.0 / (double)(1 << ts), j, j,
                      j, map, j);
        fs << buf;
    }
    fs << "    ivec2 indPrev = ivec2(0);\n";

    // The indirect matrix m (0-2) as integer rows and its shift.
    auto ind_matrix = [&](int m, int r[6], int& shift) {
        auto sext11 = [](uint32_t v) { v &= 0x7FF; return (int)(v & 0x400 ? v | 0xFFFFF800u : v); };
        const uint32_t A = state.bp[0x06 + 3 * m], B = state.bp[0x07 + 3 * m],
                       C = state.bp[0x08 + 3 * m];
        r[0] = sext11(A); r[3] = sext11(A >> 11);  // ma, mb
        r[1] = sext11(B); r[4] = sext11(B >> 11);  // mc, md
        r[2] = sext11(C); r[5] = sext11(C >> 11);  // me, mf
        const int scale = (int)(((A >> 22) & 3) | (((B >> 22) & 3) << 2) | (((C >> 22) & 3) << 4));
        shift = 17 - scale;
    };

    for (int i = 0; i < numTevs; ++i) {
        const auto& stage = state.tevStages[i];
        fs << "    // TEV Stage " << i << "\n";
        fs << "    {\n"; // own scope: every stage declares cIn/aIn

        // Swap tables (KSEL 0xF6+2k: R, G; 0xF7+2k: B, A) chosen per stage
        // by the alpha env (bits 0-1 rasterised colour, 2-3 texture).
        const uint32_t alpha_env = state.bp[0xC1 + 2 * i];
        auto swizzle = [&](int table) -> std::string {
            static const char comp[4] = {'r', 'g', 'b', 'a'};
            const uint32_t lo = state.bp[0xF6 + 2 * table];
            const uint32_t hi = state.bp[0xF7 + 2 * table];
            std::string s = ".";
            s += comp[lo & 3];
            s += comp[(lo >> 2) & 3];
            s += comp[hi & 3];
            s += comp[(hi >> 2) & 3];
            return s == ".rgba" ? std::string() : s;
        };
        const std::string ras_swap = swizzle(alpha_env & 3);
        const std::string tex_swap = swizzle((alpha_env >> 2) & 3);

        if (stage.colorChan == 0) fs << "    rasColor = vColor0" << ras_swap << ";\n";
        else if (stage.colorChan == 1) fs << "    rasColor = vColor1" << ras_swap << ";\n";
        else fs << "    rasColor = vec4(0.0);\n";

        const uint32_t ind = state.bp[0x10 + i];
        const int ibt = (int)(ind & 3), ifmt = (int)((ind >> 2) & 3), ibias = (int)((ind >> 4) & 7);
        const int imid = (int)((ind >> 9) & 0xF), isw = (int)((ind >> 13) & 7),
                  itw = (int)((ind >> 16) & 7), ifb = (int)((ind >> 20) & 1);
        const bool ind_active = numInd > 0 && (imid != 0 || isw != 0 || itw != 0 || ifb != 0);
        if (ind_active) {
            const int map = stage.texMap != 0xFF ? stage.texMap : 0;
            fs << "    {\n";
            fs << "    vec2 tsz = vec2(textureSize(uTex" << map << ", 0));\n";
            fs << "    ivec2 fuv = ivec2(floor(tcoord(vTex" << (int)stage.texCoord
               << ") * tsz * 128.0));\n";
            if (ibt < numInd)
                fs << "    ivec3 crd = iind" << ibt << ";\n";
            else
                fs << "    ivec3 crd = ivec3(0);\n";
            static const int masks[4] = {0xFF, 0x1F, 0x0F, 0x07};
            if (ifmt != 0)
                fs << "    crd = crd & ivec3(" << masks[ifmt] << ");\n";
            const int bv = ifmt == 0 ? -128 : 1;
            if (ibias & 1) fs << "    crd.x += " << bv << ";\n";
            if (ibias & 2) fs << "    crd.y += " << bv << ";\n";
            if (ibias & 4) fs << "    crd.z += " << bv << ";\n";
            fs << "    ivec2 itr = ivec2(0);\n";
            const int m = imid & 3, mtype = imid >> 2;
            if (m != 0 && mtype <= 2) {
                int r[6], shift = 0;
                ind_matrix(m - 1, r, shift);
                if (mtype == 0)
                    fs << "    itr = ivec2(" << r[0] << " * crd.x + " << r[1] << " * crd.y + " << r[2]
                       << " * crd.z, " << r[3] << " * crd.x + " << r[4] << " * crd.y + " << r[5]
                       << " * crd.z) >> 3;\n";
                else if (mtype == 1)
                    fs << "    itr = (fuv * crd.xx) >> 8;\n";
                else
                    fs << "    itr = (fuv * crd.yy) >> 8;\n";
                if (shift >= 0)
                    fs << "    itr = itr >> " << shift << ";\n";
                else
                    fs << "    itr = itr << " << -shift << ";\n";
            }
            auto wrap = [&](int w, const char* c) {
                if (w == 0) return;
                if (w >= 6) { fs << "    fuv." << c << " = 0;\n"; return; }
                fs << "    fuv." << c << " = fuv." << c << " & " << ((256 >> (w - 1)) * 128 - 1) << ";\n";
            };
            wrap(isw, "x");
            wrap(itw, "y");
            fs << "    ivec2 tcf = fuv + itr" << (ifb ? " + indPrev" : "") << ";\n";
            fs << "    indPrev = tcf;\n";
            if (stage.texMap != 0xFF)
                fs << "    texColor = texture(uTex" << map << ", vec2(tcf) / (tsz * 128.0), uLodBias[" << map << "])"
                   << tex_swap << ";\n";
            else
                fs << "    texColor = vec4(1.0);\n";
            fs << "    }\n";
        } else if (stage.texMap != 0xFF && NWII_GETENV("NWII_NOTEX")) {
            fs << "    texColor = vec4(1.0);\n"; // debugging: textures off
        } else if (stage.texMap != 0xFF) {
            fs << "    texColor = texture(uTex" << (int)stage.texMap << ", tcoord(vTex" << (int)stage.texCoord << "), uLodBias[" << (int)stage.texMap << "])" << tex_swap << ";\n";
        } else {
            fs << "    texColor = vec4(1.0);\n";
        }
        
        uint32_t ksel_reg = state.bp[0xF6 + (i / 2)];
        int kcsel = 0, kasel = 0;
        if ((i % 2) == 0) {
            kcsel = (ksel_reg >> 4) & 0x1F;
            kasel = (ksel_reg >> 9) & 0x1F;
        } else {
            kcsel = (ksel_reg >> 14) & 0x1F;
            kasel = (ksel_reg >> 19) & 0x1F;
        }
        
        auto get_konst_color = [&](int kc) -> std::string {
            if (kc <= 0x07) {
                
                char buf[32];
                std::snprintf(buf, sizeof(buf), "vec3(%.6f)", (8 - kc) / 8.0f);
                return std::string(buf);
            } else if (kc >= 0x0C && kc <= 0x0F) {
                return "uTevKColor[" + std::to_string(kc - 0x0C) + "].rgb";
            } else if (kc >= 0x10 && kc <= 0x1F) {
                int idx = (kc - 0x10) % 4;
                int comp = (kc - 0x10) / 4;
                const char* comps[] = {"r", "g", "b", "a"};
                return "vec3(uTevKColor[" + std::to_string(idx) + "]." + comps[comp] + ")";
            }
            return "vec3(0.0)";
        };

        auto get_konst_alpha = [&](int ka) -> std::string {
            if (ka <= 0x07) {
                
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.6f", (8 - ka) / 8.0f);
                return std::string(buf);
            } else if (ka >= 0x10 && ka <= 0x1F) {
                int idx = (ka - 0x10) % 4;
                int comp = (ka - 0x10) / 4;
                const char* comps[] = {"r", "g", "b", "a"};
                return "uTevKColor[" + std::to_string(idx) + "]." + comps[comp];
            }
            return "0.0";
        };
        std::string kc_str = get_konst_color(kcsel);
        std::string ka_str = get_konst_alpha(kasel);
        
        fs << "    vec3 cIn[4];\n";
        auto map_color_input = [&](int in_idx, int arg) {
            switch(arg) {
                case 0: fs << "    cIn[" << in_idx << "] = tevReg[0].rgb;\n"; break;
                case 1: fs << "    cIn[" << in_idx << "] = vec3(tevReg[0].a);\n"; break;
                case 2: fs << "    cIn[" << in_idx << "] = tevReg[1].rgb;\n"; break;
                case 3: fs << "    cIn[" << in_idx << "] = vec3(tevReg[1].a);\n"; break;
                case 4: fs << "    cIn[" << in_idx << "] = tevReg[2].rgb;\n"; break;
                case 5: fs << "    cIn[" << in_idx << "] = vec3(tevReg[2].a);\n"; break;
                case 6: fs << "    cIn[" << in_idx << "] = tevReg[3].rgb;\n"; break;
                case 7: fs << "    cIn[" << in_idx << "] = vec3(tevReg[3].a);\n"; break;
                case 8: fs << "    cIn[" << in_idx << "] = texColor.rgb;\n"; break;
                case 9: fs << "    cIn[" << in_idx << "] = vec3(texColor.a);\n"; break;
                case 10: fs << "    cIn[" << in_idx << "] = rasColor.rgb;\n"; break;
                case 11: fs << "    cIn[" << in_idx << "] = vec3(rasColor.a);\n"; break;
                case 12: fs << "    cIn[" << in_idx << "] = vec3(1.0);\n"; break;
                case 13: fs << "    cIn[" << in_idx << "] = vec3(0.5);\n"; break;
                case 14: fs << "    cIn[" << in_idx << "] = " << kc_str << ";\n"; break; 
                case 15: fs << "    cIn[" << in_idx << "] = vec3(0.0);\n"; break;
                default: fs << "    cIn[" << in_idx << "] = vec3(0.0);\n"; break;
            }
        };
        map_color_input(0, stage.colorInA);
        map_color_input(1, stage.colorInB);
        map_color_input(2, stage.colorInC);
        map_color_input(3, stage.colorInD);
        
        fs << "    vec3 cOut;\n";
        if (stage.colorBias == 3) {
            // Compare mode: d + (compare(a, b) ? c : 0); the mode is
            // (scale << 1) | op, comparisons on 8-bit values (Dolphin
            // TevCompareMode: R8, GR16, BGR24 as one number, RGB8 per lane).
            fs << "    ivec3 ca = ivec3(round(clamp(cIn[0], 0.0, 1.0) * 255.0));\n";
            fs << "    ivec3 cb = ivec3(round(clamp(cIn[1], 0.0, 1.0) * 255.0));\n";
            const int mode = (stage.colorScale << 1) | stage.colorOp;
            const char *cond = nullptr;
            switch (mode) {
                case 0: cond = "ca.r > cb.r"; break;
                case 1: cond = "ca.r == cb.r"; break;
                case 2: cond = "(ca.g * 256 + ca.r) > (cb.g * 256 + cb.r)"; break;
                case 3: cond = "(ca.g * 256 + ca.r) == (cb.g * 256 + cb.r)"; break;
                case 4: cond = "(ca.b * 65536 + ca.g * 256 + ca.r) > (cb.b * 65536 + cb.g * 256 + cb.r)"; break;
                case 5: cond = "(ca.b * 65536 + ca.g * 256 + ca.r) == (cb.b * 65536 + cb.g * 256 + cb.r)"; break;
                default: break;
            }
            if (cond)
                fs << "    cOut = cIn[3] + ((" << cond << ") ? cIn[2] : vec3(0.0));\n";
            else if (mode == 6)
                fs << "    cOut = cIn[3] + mix(vec3(0.0), cIn[2], vec3(greaterThan(ca, cb)));\n";
            else
                fs << "    cOut = cIn[3] + mix(vec3(0.0), cIn[2], vec3(equal(ca, cb)));\n";
        } else {
            const char *bias = stage.colorBias == 1 ? " + vec3(0.5)"
                             : stage.colorBias == 2 ? " - vec3(0.5)" : "";
            fs << "    cOut = cIn[3] " << (stage.colorOp ? "-" : "+")
               << " mix(cIn[0], cIn[1], cIn[2])" << bias << ";\n";
            if (stage.colorScale == 1) fs << "    cOut *= 2.0;\n";
            else if (stage.colorScale == 2) fs << "    cOut *= 4.0;\n";
            else if (stage.colorScale == 3) fs << "    cOut *= 0.5;\n";
        }

        if (stage.colorClamp == 1) fs << "    cOut = clamp(cOut, 0.0, 1.0);\n";

        fs << "    tevReg[" << (int)stage.colorRegId << "].rgb = cOut;\n";
        
        fs << "    float aIn[4];\n";
        auto map_alpha_input = [&](int in_idx, int arg) {
            switch(arg) {
                case 0: fs << "    aIn[" << in_idx << "] = tevReg[0].a;\n"; break;
                case 1: fs << "    aIn[" << in_idx << "] = tevReg[1].a;\n"; break;
                case 2: fs << "    aIn[" << in_idx << "] = tevReg[2].a;\n"; break;
                case 3: fs << "    aIn[" << in_idx << "] = tevReg[3].a;\n"; break;
                case 4: fs << "    aIn[" << in_idx << "] = texColor.a;\n"; break;
                case 5: fs << "    aIn[" << in_idx << "] = rasColor.a;\n"; break;
                case 6: fs << "    aIn[" << in_idx << "] = " << ka_str << ";\n"; break; 
                case 7: fs << "    aIn[" << in_idx << "] = 0.0;\n"; break;
                default: fs << "    aIn[" << in_idx << "] = 0.0;\n"; break;
            }
        };
        map_alpha_input(0, stage.alphaInA);
        map_alpha_input(1, stage.alphaInB);
        map_alpha_input(2, stage.alphaInC);
        map_alpha_input(3, stage.alphaInD);
        
        fs << "    float aOut;\n";
        if (stage.alphaBias == 3) {
            // Compare mode; modes 0-5 compare the colour inputs a and b
            // (R8, GR16, BGR24), 6-7 compare their alpha.
            fs << "    ivec3 aca = ivec3(round(clamp(cIn[0], 0.0, 1.0) * 255.0));\n";
            fs << "    ivec3 acb = ivec3(round(clamp(cIn[1], 0.0, 1.0) * 255.0));\n";
            fs << "    int aa = int(round(clamp(aIn[0], 0.0, 1.0) * 255.0));\n";
            fs << "    int ab = int(round(clamp(aIn[1], 0.0, 1.0) * 255.0));\n";
            const int mode = (stage.alphaScale << 1) | stage.alphaOp;
            const char *cond = "aa == ab";
            switch (mode) {
                case 0: cond = "aca.r > acb.r"; break;
                case 1: cond = "aca.r == acb.r"; break;
                case 2: cond = "(aca.g * 256 + aca.r) > (acb.g * 256 + acb.r)"; break;
                case 3: cond = "(aca.g * 256 + aca.r) == (acb.g * 256 + acb.r)"; break;
                case 4: cond = "(aca.b * 65536 + aca.g * 256 + aca.r) > (acb.b * 65536 + acb.g * 256 + acb.r)"; break;
                case 5: cond = "(aca.b * 65536 + aca.g * 256 + aca.r) == (acb.b * 65536 + acb.g * 256 + acb.r)"; break;
                case 6: cond = "aa > ab"; break;
                default: break;
            }
            fs << "    aOut = aIn[3] + ((" << cond << ") ? aIn[2] : 0.0);\n";
        } else {
            const char *bias = stage.alphaBias == 1 ? " + 0.5"
                             : stage.alphaBias == 2 ? " - 0.5" : "";
            fs << "    aOut = aIn[3] " << (stage.alphaOp ? "-" : "+")
               << " mix(aIn[0], aIn[1], aIn[2])" << bias << ";\n";
            if (stage.alphaScale == 1) fs << "    aOut *= 2.0;\n";
            else if (stage.alphaScale == 2) fs << "    aOut *= 4.0;\n";
            else if (stage.alphaScale == 3) fs << "    aOut *= 0.5;\n";
        }

        if (stage.alphaClamp == 1) fs << "    aOut = clamp(aOut, 0.0, 1.0);\n";

        fs << "    tevReg[" << (int)stage.alphaRegId << "].a = aOut;\n";
        fs << "    }\n";
    }
    
    // The pixel is the last stage's output, whichever register it targets
    // (Dolphin copies it into PREV the same way).
    {
        const auto& last = state.tevStages[numTevs - 1];
        fs << "    FragColor = vec4(tevReg[" << (int)last.colorRegId << "].rgb, tevReg["
           << (int)last.alphaRegId << "].a);\n";
    }

    // Z textures (BP 0xF4 bias, 0xF5 type/op), as Dolphin does: the last
    // stage's texel becomes a 24-bit depth (U8 from alpha, U16, U24 from
    // RGB) plus the bias, replacing or offsetting the fragment's depth.
    // RFL clears the Mii icon depth this way; without it the quad wrote
    // depth 0 and no Mii head passed the depth test.
    {
        const uint32_t zenv1 = state.bp[0xF5];
        const uint32_t op = (zenv1 >> 2) & 3;
        if (op == 1 || op == 2) {
            const uint32_t type = zenv1 & 3;
            const uint32_t bias = state.bp[0xF4] & 0xFFFFFF;
            fs << "    {\n";
            fs << "        ivec4 zt = ivec4(round(clamp(texColor, 0.0, 1.0) * 255.0));\n";
            if (type == 0)
                fs << "        int z = zt.a;\n";
            else if (type == 1)
                fs << "        int z = zt.r + zt.a * 256;\n";
            else
                fs << "        int z = zt.r * 65536 + zt.g * 256 + zt.b;\n";
            fs << "        z += " << bias << ";\n";
            if (op == 1)
                fs << "        z += int(gl_FragCoord.z * 16777216.0);\n";
            fs << "        gl_FragDepth = float(z & 0xFFFFFF) / 16777216.0;\n";
            fs << "    }\n";
        }
    }

    
    if (NWII_GETENV("NWII_FLATCOLOR"))
        fs << "    FragColor = vec4(1.0, 0.0, 0.0, 1.0);\n";
    // NWII_SHOWRAS: output the lit colour channel 0 (debugging lighting).
    if (NWII_GETENV("NWII_SHOWRAS"))
        fs << "    FragColor = vec4(vColor0.rgb, 1.0);\n";

    

    {
        const auto& at = state.alphaTest;
        auto cmp = [&](uint8_t comp, uint8_t ref) -> std::string {
            char rb[32];
            std::snprintf(rb, sizeof(rb), "%.6f", ref / 255.0f);
            std::string r(rb);
            switch (comp) {
                case 0: return "false";
                case 1: return "FragColor.a < " + r;
                case 2: return "FragColor.a == " + r;
                case 3: return "FragColor.a <= " + r;
                case 4: return "FragColor.a > " + r;
                case 5: return "FragColor.a != " + r;
                case 6: return "FragColor.a >= " + r;
                default: return "true";
            }
        };
        bool disabled = (at.comp0 == 7 && at.comp1 == 7 && at.logic == 0) ||
                        NWII_GETENV("NWII_NOALPHATEST") != nullptr;
        if (!disabled) {
            std::string a = cmp(at.comp0, at.ref0);
            std::string b = cmp(at.comp1, at.ref1);
            std::string test;
            switch (at.logic) {
                case 0: test = "(" + a + ") && (" + b + ")"; break;
                case 1: test = "(" + a + ") || (" + b + ")"; break;
                case 2: test = "((" + a + ") != (" + b + "))"; break;
                default: test = "((" + a + ") == (" + b + "))"; break;
            }
            fs << "    if (!(" << test << ")) discard;\n";
        }
    }

    // Constant destination alpha (BP 0x42): the EFB receives this alpha
    // instead of the TEV's (set per draw by the renderer; x = on, y = value).
    // MKWii draws karts and characters with alpha 0 so a later full-screen
    // pass that darkens by EFB alpha leaves them alone.
    fs << "    if (uDstAlpha.x > 0.5) FragColor.a = uDstAlpha.y;\n";
    fs << "}\n";
    shader.fragment_source = fs.str();

    // Varyings the fragment shader never reads are dropped from both stages:
    // the VS used to write all 8 texcoords and both lit colour channels for
    // every vertex, and on the Mali (IDVS) each varying goes through memory;
    // the race is bound by vertex work. What the FS reads depends only on
    // hashed state (TEV orders, indirect refs), so no new variants appear.
    // NWII_ALLVARYINGS=1: keep them all.
    if (!NWII_GETENV("NWII_ALLVARYINGS")) {
        auto& vsrc = shader.vertex_source;
        auto& fsrc = shader.fragment_source;
        auto drop_line = [](std::string& src, const std::string& line) {
            const size_t at = src.find(line);
            if (at != std::string::npos) src.erase(at, line.size());
        };
        auto prune = [&](const std::string& name, const std::string& type,
                         const std::string& vs_assign_prefix) {
            const std::string decl = "in " + type + " " + name + ";\n";
            const size_t d = fsrc.find(decl);
            // Read anywhere besides its declaration?
            size_t pos = 0, uses = 0;
            while ((pos = fsrc.find(name, pos)) != std::string::npos) {
                const char c = pos + name.size() < fsrc.size() ? fsrc[pos + name.size()] : 0;
                if (!std::isalnum((unsigned char)c) && c != '_' && pos != d + 3 + type.size() + 1) ++uses;
                pos += name.size();
            }
            if (uses) return;
            drop_line(fsrc, decl);
            drop_line(vsrc, "out " + type + " " + name + ";\n");
            const size_t a = vsrc.find(vs_assign_prefix);
            if (a != std::string::npos) vsrc.erase(a, vsrc.find('\n', a) + 1 - a);
        };
        for (int i = 0; i < 8; ++i) {
            const std::string n = "vTex" + std::to_string(i);
            prune(n, "vec3", "    " + n + " = ");
        }
        prune("vColor0", "vec4", "    vColor0 = ");
        prune("vColor1", "vec4", "    vColor1 = ");
    }
    
    return shader;
}

} 
